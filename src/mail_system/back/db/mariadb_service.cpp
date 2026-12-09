#include "mail_system/back/db/mariadb_service.h"
#include "mail_system/back/common/logger.h"
#include <chrono>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

namespace mail_system {

// 连接级致命错误码（errmsg.h 的 CR_*，libmysql/libmariadb 同名同值，用字面值避免头文件
// 纠缠）：命中即把 m_connected 置 false，池 checkout 的本地标志检查就能直接换新连接——
// 这是热连接免 ping 校验能安全工作的前提（bench/imap REPORT 2026-09-22 串行点修复配套）。
static bool is_connection_fatal(unsigned int err) {
    switch (err) {
        case 2002:  // CR_CONNECTION_ERROR（unix socket 连不上）
        case 2003:  // CR_CONN_HOST_ERROR（TCP 连不上）
        case 2005:  // CR_UNKNOWN_HOST
        case 2006:  // CR_SERVER_GONE_ERROR
        case 2013:  // CR_SERVER_LOST（查询期间连接丢失）
        case 2055:  // CR_SERVER_LOST_EXTENDED
            return true;
        default:
            return false;
    }
}

// ====================================================================
// MariaDbDriver —— dlopen/dlsym 绑定层
// ====================================================================

MariaDbDriver& MariaDbDriver::instance() {
    static MariaDbDriver s_instance;
    return s_instance;
}

template <typename T>
bool MariaDbDriver::sym(T* out, const char* name) {
    void* p = dlsym(handle_, name);
    if (!p) {
        const char* dlerr = dlerror();
        error_ += std::string(name) + ": " + (dlerr ? dlerr : "unknown") + "; ";
        return false;
    }
    // dlsym 返回 void*，转函数指针在标准 C++ 里是条件支持；POSIX 保证可用。
    // 用 memcpy 规避 strict-aliasing/pedantic 告警。out 是 T*（指向函数指针），
    // memcpy 的 void* 参数能接受。
    std::memcpy(out, &p, sizeof(p));
    return true;
}

template <typename T>
bool MariaDbDriver::sym_optional(T* out, const char* name) {
    void* p = dlsym(handle_, name);
    if (!p) return true;   // 可选符号缺失不视为加载失败
    std::memcpy(out, &p, sizeof(p));
    return true;
}

bool MariaDbDriver::ensure_loaded() {
    if (loaded_) return true;
    if (handle_) return false;   // 已尝试过但失败

    // 加载候选名：macOS 优先（含 keg-only 绝对路径），Linux 兜底。
    // RTLD_LOCAL 是关键——libmariadb 内部的 mysql_* 引用保持局部，不与已链接的
    // libmysqlclient 符号互渗。keg-only 的 brew mariadb-connector-c 不在默认
    // dyld 搜索路径里，必须给绝对路径兜底。
    static const char* kCandidates[] = {
        "/opt/homebrew/opt/mariadb-connector-c/lib/libmariadb.3.dylib",
        "/usr/local/opt/mariadb-connector-c/lib/libmariadb.3.dylib",
        "libmariadb.3.dylib",
        "libmariadb.dylib",
        "libmariadb.so.3",
        "libmariadb.so",
    };
    for (const char* c : kCandidates) {
        void* h = dlopen(c, RTLD_NOW | RTLD_LOCAL);
        if (h) { handle_ = h; break; }
    }
    if (!handle_) {
        const char* dlerr = dlerror();
        error_ = "dlopen libmariadb failed: " + std::string(dlerr ? dlerr : "unknown");
        LOG_DATABASE_ERROR("MariaDbDriver: {}", error_);
        return false;
    }

    error_.clear();
    bool ok = true;
    ok &= sym(&mysql_init,                    "mysql_init");
    ok &= sym(&mysql_options,                 "mysql_options");
    ok &= sym(&mysql_real_connect,            "mysql_real_connect");
    ok &= sym(&mysql_set_character_set,       "mysql_set_character_set");
    ok &= sym(&mysql_close,                   "mysql_close");
    ok &= sym(&mysql_ping,                    "mysql_ping");
    ok &= sym(&mysql_query,                   "mysql_query");
    ok &= sym(&mysql_select_db,               "mysql_select_db");
    ok &= sym(&mysql_store_result,            "mysql_store_result");
    ok &= sym(&mysql_field_count,             "mysql_field_count");
    ok &= sym(&mysql_num_fields,              "mysql_num_fields");
    ok &= sym(&mysql_fetch_fields,            "mysql_fetch_fields");
    ok &= sym(&mysql_fetch_row,               "mysql_fetch_row");
    ok &= sym(&mysql_fetch_lengths,           "mysql_fetch_lengths");
    ok &= sym(&mysql_num_rows,                "mysql_num_rows");
    ok &= sym(&mysql_free_result,             "mysql_free_result");
    ok &= sym(&mysql_errno,                   "mysql_errno");
    ok &= sym(&mysql_error,                   "mysql_error");
    ok &= sym(&mysql_stmt_init,               "mysql_stmt_init");
    ok &= sym(&mysql_stmt_prepare,            "mysql_stmt_prepare");
    ok &= sym(&mysql_stmt_bind_param,         "mysql_stmt_bind_param");
    ok &= sym(&mysql_stmt_execute,            "mysql_stmt_execute");
    ok &= sym(&mysql_stmt_result_metadata,    "mysql_stmt_result_metadata");
    ok &= sym(&mysql_stmt_field_count,        "mysql_stmt_field_count");
    ok &= sym(&mysql_stmt_store_result,       "mysql_stmt_store_result");
    ok &= sym(&mysql_stmt_attr_set,           "mysql_stmt_attr_set");
    ok &= sym(&mysql_stmt_bind_result,        "mysql_stmt_bind_result");
    ok &= sym(&mysql_stmt_fetch,              "mysql_stmt_fetch");
    ok &= sym(&mysql_stmt_fetch_column,       "mysql_stmt_fetch_column");
    ok &= sym(&mysql_stmt_close,              "mysql_stmt_close");
    ok &= sym(&mysql_stmt_free_result,        "mysql_stmt_free_result");
    ok &= sym(&mysql_stmt_error,              "mysql_stmt_error");
    ok &= sym(&mysql_stmt_affected_rows,      "mysql_stmt_affected_rows");
    ok &= sym(&mysql_real_escape_string,      "mysql_real_escape_string");
    if (!ok) {
        LOG_DATABASE_ERROR("MariaDbDriver: dlsym 缺必需符号: {}", error_);
        return false;
    }
    // 阶段 2：非阻塞 API（可选，缺则 has_nonblocking()=false → async_* 回退同步）
    sym_optional(&mysql_stmt_prepare_start,   "mysql_stmt_prepare_start");
    sym_optional(&mysql_stmt_prepare_cont,    "mysql_stmt_prepare_cont");
    sym_optional(&mysql_stmt_execute_start,   "mysql_stmt_execute_start");
    sym_optional(&mysql_stmt_execute_cont,    "mysql_stmt_execute_cont");
    sym_optional(&mysql_stmt_store_result_start, "mysql_stmt_store_result_start");
    sym_optional(&mysql_stmt_store_result_cont,  "mysql_stmt_store_result_cont");
    sym_optional(&mysql_real_query_start,      "mysql_real_query_start");
    sym_optional(&mysql_real_query_cont,       "mysql_real_query_cont");
    sym_optional(&mysql_get_socket,           "mysql_get_socket");
    sym_optional(&mysql_get_timeout_value_ms, "mysql_get_timeout_value_ms");

    loaded_ = true;
    LOG_DATABASE_INFO("MariaDbDriver: libmariadb loaded ({} symbol(s) bound, nonblocking={}, text_nonblocking={})",
                      40, has_nonblocking(), has_nonblocking_transaction());
    return true;
}

// ====================================================================
// MariaDbResult
// ====================================================================

MariaDbResult::MariaDbResult(MYSQL_RES* result)
    : m_result(result), m_rowCount(0), m_columnCount(0) {
    if (m_result) {
        load_result_data();
        MariaDbDriver::instance().mysql_free_result(m_result);
        m_result = nullptr;
    }
}

MariaDbResult::MariaDbResult(std::vector<std::string> colNames,
                             std::vector<std::vector<std::string>> rows,
                             size_t rowCount, size_t colCount)
    : m_result(nullptr)
    , m_columnNames(std::move(colNames))
    , m_rows(std::move(rows))
    , m_rowCount(rowCount)
    , m_columnCount(colCount) {}

MariaDbResult::~MariaDbResult() {
    if (m_result) {
        MariaDbDriver::instance().mysql_free_result(m_result);
        m_result = nullptr;
    }
}

void MariaDbResult::load_result_data() {
    auto& D = MariaDbDriver::instance();
    m_rowCount = static_cast<size_t>(D.mysql_num_rows(m_result));
    m_columnCount = D.mysql_num_fields(m_result);

    MYSQL_FIELD* fields = D.mysql_fetch_fields(m_result);
    for (size_t i = 0; i < m_columnCount; ++i) {
        m_columnNames.push_back(fields[i].name);
    }

    MYSQL_ROW row;
    while ((row = D.mysql_fetch_row(m_result))) {
        std::vector<std::string> rowData;
        unsigned long* lengths = D.mysql_fetch_lengths(m_result);
        for (size_t i = 0; i < m_columnCount; ++i) {
            if (row[i]) {
                rowData.push_back(std::string(row[i], lengths[i]));
            } else {
                rowData.push_back("");
            }
        }
        m_rows.push_back(std::move(rowData));
    }
}

size_t MariaDbResult::get_row_count() const { return m_rowCount; }
size_t MariaDbResult::get_column_count() const { return m_columnCount; }
std::vector<std::string> MariaDbResult::get_column_names() const { return m_columnNames; }

std::map<std::string, std::string> MariaDbResult::get_row(size_t row_index) const {
    std::map<std::string, std::string> rowMap;
    if (row_index < m_rowCount) {
        for (size_t i = 0; i < m_columnCount; ++i) {
            rowMap[m_columnNames[i]] = m_rows[row_index][i];
        }
    }
    return rowMap;
}

std::vector<std::map<std::string, std::string>> MariaDbResult::get_all_rows() const {
    std::vector<std::map<std::string, std::string>> allRows;
    for (size_t i = 0; i < m_rowCount; ++i) {
        allRows.push_back(get_row(i));
    }
    return allRows;
}

std::string MariaDbResult::get_value(size_t row_index, const std::string& column_name) const {
    if (row_index >= m_rowCount) return "";
    for (size_t i = 0; i < m_columnCount; ++i) {
        if (m_columnNames[i] == column_name) {
            return m_rows[row_index][i];
        }
    }
    return "";
}

// ====================================================================
// MariaDBConnection
// ====================================================================

MariaDBConnection::MariaDBConnection(std::shared_ptr<pr::net::IReadinessWaiter> waiter)
    : m_readinessWaiter(waiter ? std::move(waiter) : pr::net::make_poll_readiness_waiter()),
      m_mysql(nullptr), m_port(3306), m_connected(false) {
}

MariaDBConnection::~MariaDBConnection() {
    disconnect();
}

bool MariaDBConnection::ensure_driver() {
    return MariaDbDriver::instance().ensure_loaded();
}

void MariaDBConnection::init_mysql() {
    auto& D = MariaDbDriver::instance();
    m_mysql = D.mysql_init(nullptr);
    if (!m_mysql) {
        throw std::runtime_error("Failed to initialize MariaDB connection");
    }
    int timeout = 5;
    D.mysql_options(m_mysql, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
    // 启用非阻塞模式（必须：非阻塞 *_start/*_cont 依赖此选项，缺了会空指针崩溃）。
    // 阻塞调用与阻塞/非阻塞调用可自由混用，仅要求一条在途 op 必须先跑完。
    D.mysql_options(m_mysql, MYSQL_OPT_NONBLOCK, nullptr);
}

void MariaDBConnection::set_connection_params(
    const std::string& host, const std::string& user, const std::string& password,
    const std::string& database, unsigned int port) {
    m_host = host;
    m_user = user;
    m_password = password;
    m_database = database;
    m_port = port;
}

bool MariaDBConnection::connect() {
    std::unique_lock<std::mutex> lock(m_mutex);

    if (m_connected) {
        LOG_DATABASE_DEBUG("MariaDB already connected to {}:{}", m_host, m_port);
        return true;
    }
    if (!ensure_driver()) {
        LOG_DATABASE_ERROR("MariaDB driver not loaded: {}", MariaDbDriver::instance().error());
        return false;
    }

    auto& D = MariaDbDriver::instance();
    if (!m_mysql) {
        init_mysql();
    }

    LOG_DATABASE_DEBUG("MariaDB connecting: Host={}, Port={}, User={}, Database={}",
                       m_host, m_port, m_user, m_database);

    if (D.mysql_real_connect(m_mysql, m_host.c_str(), m_user.c_str(), m_password.c_str(),
                             m_database.c_str(), m_port, nullptr, 0) != nullptr) {
        m_connected = true;
        D.mysql_set_character_set(m_mysql, "utf8mb4");
        LOG_DATABASE_DEBUG("MariaDB connected successfully");
        return true;
    }

    LOG_DATABASE_ERROR("MariaDB connection error: {} (errno: {})",
                       D.mysql_error(m_mysql), D.mysql_errno(m_mysql));
    return false;
}

void MariaDBConnection::disconnect() {
    std::lock_guard<std::mutex> lock(m_mutex);
    // 先清缓存 stmt：它们绑定连接，连接关了句柄作废，必须关掉防泄漏
    clear_stmt_cache();
    if (m_mysql && MariaDbDriver::instance().mysql_close) {
        MariaDbDriver::instance().mysql_close(m_mysql);
        m_mysql = nullptr;
    }
    m_connected = false;
}

bool MariaDBConnection::is_connected() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_connected && m_mysql;
}

std::shared_ptr<IDBResult> MariaDBConnection::query(const std::string& sql) {
    LOG_DB_QUERY_DEBUG("MariaDBConnection::query() called");
    std::unique_lock<std::mutex> lock(m_mutex);

    if (!m_connected || !m_mysql) {
        lock.unlock();
        if (!connect()) return nullptr;
        lock.lock();
    }

    auto& D = MariaDbDriver::instance();
    if (D.mysql_query(m_mysql, sql.c_str()) != 0) {
        const auto err = D.mysql_errno(m_mysql);
        if (err == 1046 && !m_database.empty()) {
            LOG_DB_QUERY_WARN("No database selected, trying USE {} and retry query", m_database);
            if (D.mysql_select_db(m_mysql, m_database.c_str()) == 0 &&
                D.mysql_query(m_mysql, sql.c_str()) == 0) {
                LOG_DB_QUERY_DEBUG("Retry query succeeded after selecting database {}", m_database);
            } else {
                LOG_DB_QUERY_ERROR("MariaDB query error: {} (errno: {})",
                                   D.mysql_error(m_mysql), D.mysql_errno(m_mysql));
                if (is_connection_fatal(D.mysql_errno(m_mysql))) m_connected = false;
                return nullptr;
            }
        } else {
            LOG_DB_QUERY_ERROR("MariaDB query error: {} (errno: {})",
                               D.mysql_error(m_mysql), D.mysql_errno(m_mysql));
            if (is_connection_fatal(err)) m_connected = false;
            return nullptr;
        }
    }

    MYSQL_RES* result = D.mysql_store_result(m_mysql);
    if (!result) {
        if (D.mysql_field_count(m_mysql) == 0) {
            LOG_DB_QUERY_DEBUG("No result set (INSERT, UPDATE, DELETE, etc.)");
            return nullptr;
        }
        LOG_DB_QUERY_ERROR("MariaDB store result error: {}", D.mysql_error(m_mysql));
        return nullptr;
    }

    return std::make_shared<MariaDbResult>(result);
}

std::shared_ptr<IDBResult> MariaDBConnection::query(
    const std::string& sql, const std::vector<std::string>& params) {
    std::unique_lock<std::mutex> lock(m_mutex);

    if (!m_connected || !m_mysql) {
        lock.unlock();
        if (!connect()) return nullptr;
        lock.lock();
    }

    auto& D = MariaDbDriver::instance();
    MYSQL_STMT* stmt = D.mysql_stmt_init(m_mysql);
    if (!stmt) {
        LOG_DB_QUERY_ERROR("MariaDB stmt init error: {}", D.mysql_error(m_mysql));
        return nullptr;
    }
    struct StmtGuard {
        MariaDbDriver& D; MYSQL_STMT* s;
        ~StmtGuard() { if (s) D.mysql_stmt_close(s); }
    } guard{D, stmt};

    if (D.mysql_stmt_prepare(stmt, sql.c_str(), sql.length()) != 0) {
        LOG_DB_QUERY_ERROR("MariaDB stmt prepare error: {}", D.mysql_stmt_error(stmt));
        return nullptr;
    }

    size_t param_count = params.size();
    std::vector<MYSQL_BIND> binds;
    std::vector<unsigned long> lengths;
    std::vector<char> nulls;
    std::vector<std::string> param_copies;

    if (param_count > 0) {
        binds.resize(param_count);
        lengths.resize(param_count);
        nulls.resize(param_count, 0);
        param_copies = params;

        for (size_t i = 0; i < param_count; ++i) {
            binds[i].buffer_type = MYSQL_TYPE_STRING;
            binds[i].buffer = (void*)param_copies[i].c_str();
            binds[i].buffer_length = param_copies[i].length();
            binds[i].length = &lengths[i];
            lengths[i] = param_copies[i].length();
            binds[i].is_null = &nulls[i];
        }

        if (D.mysql_stmt_bind_param(stmt, binds.data()) != 0) {
            LOG_DB_QUERY_ERROR("MariaDB stmt bind param error: {}", D.mysql_stmt_error(stmt));
            return nullptr;
        }
    }

    {
        // store_result 时预计算 max_length → 缓冲按真实上限一次分配
        const unsigned char update_max_length = 1;   // STMT_ATTR_UPDATE_MAX_LENGTH
        D.mysql_stmt_attr_set(stmt, (enum enum_stmt_attr_type)0,
                              &update_max_length);
    }
    if (D.mysql_stmt_execute(stmt) != 0) {
        LOG_DB_QUERY_ERROR("MariaDB stmt execute error: {}", D.mysql_stmt_error(stmt));
        return nullptr;
    }

    {
        MYSQL_RES* meta = D.mysql_stmt_result_metadata(stmt);
        if (!meta) {
            if (D.mysql_stmt_field_count(stmt) == 0) return nullptr;
            LOG_DB_QUERY_ERROR("MariaDB stmt result metadata error: {}", D.mysql_stmt_error(stmt));
            return nullptr;
        }

        // store_result 必须先于缓冲分配：STMT_ATTR_UPDATE_MAX_LENGTH 让它
        // 计算每列真实 max_length；此前先读 max_length 再 store，读到的永远
        // 是 0 → 缓冲恒 256 字节 → 长列必进截断重取（09-06 NUL 填充假值）
        if (D.mysql_stmt_store_result(stmt) != 0) {
            LOG_DB_QUERY_ERROR("MariaDB stmt store result error: {}", D.mysql_stmt_error(stmt));
            D.mysql_free_result(meta);
            return nullptr;
        }

        size_t num_fields = D.mysql_num_fields(meta);
        std::vector<std::string> colNames;
        MYSQL_FIELD* fields = D.mysql_fetch_fields(meta);
        for (size_t i = 0; i < num_fields; ++i) {
            colNames.push_back(fields[i].name);
        }

        std::vector<std::vector<std::string>> rows;
        std::vector<MYSQL_BIND> result_binds(num_fields);
        std::vector<std::vector<char>> buffers(num_fields);
        std::vector<unsigned long> result_lengths(num_fields);
        std::vector<char> result_nulls(num_fields);

        for (size_t i = 0; i < num_fields; ++i) {
            buffers[i].resize(fields[i].max_length > 0 ? fields[i].max_length : 256);
            memset(&result_binds[i], 0, sizeof(MYSQL_BIND));
            result_binds[i].buffer_type = MYSQL_TYPE_STRING;
            result_binds[i].buffer = buffers[i].data();
            result_binds[i].buffer_length = buffers[i].size();
            result_binds[i].length = &result_lengths[i];
            result_binds[i].is_null = &result_nulls[i];
        }

        if (D.mysql_stmt_bind_result(stmt, result_binds.data()) != 0) {
            LOG_DB_QUERY_ERROR("MariaDB stmt bind result error: {}", D.mysql_stmt_error(stmt));
            D.mysql_free_result(meta);
            return nullptr;
        }

        int fetch_rc;
        // 同 mysql_service：MYSQL_DATA_TRUNCATED = 行可用（部分列超缓冲，循环内重取），
        // 不得当作错误中止整个结果集（2026-09-05 test3 收件箱事故）
        while ((fetch_rc = D.mysql_stmt_fetch(stmt)) == 0 || fetch_rc == MYSQL_DATA_TRUNCATED) {
            std::vector<std::string> row_data(num_fields);
            for (size_t i = 0; i < num_fields; ++i) {
                if (result_nulls[i]) {
                    row_data[i] = "";
                } else {
                    if (result_lengths[i] > buffers[i].size()) {
                        buffers[i].resize(result_lengths[i]);
                        result_binds[i].buffer = buffers[i].data();
                        result_binds[i].buffer_length = buffers[i].size();
                        // 顺序有讲究：先 fetch_column 用【本地】bind 取全量
                        //（fetch_column 只认传入的 bind，与 stmt 内部副本无关），
                        // 再 bind_result 整体重绑同步内部副本供后续行使用。
                        // 若先 rebind：MariaDB 的 bind_result 会重置取数游标，
                        // 随后的 fetch_column 静默不拷贝（返回 0 但内容全 NUL，
                        // 实测 09-06）。反过来 mysql_service（libmysqlclient）
                        // 两种顺序都行。
                        D.mysql_stmt_fetch_column(stmt, &result_binds[i],
                                                  (unsigned int)i, 0);
                        D.mysql_stmt_bind_result(stmt, result_binds.data());
                    }
                    row_data[i] = std::string(buffers[i].data(), result_lengths[i]);
                }
            }
            rows.push_back(std::move(row_data));
        }

        if (fetch_rc != MYSQL_NO_DATA) {
            // mysql_stmt_error 对部分状态返回空串，带上 rc 数值才有诊断价值
            LOG_DB_QUERY_ERROR("MariaDB stmt fetch error: rc={} msg='{}'",
                               fetch_rc, D.mysql_stmt_error(stmt));
            D.mysql_free_result(meta);
            return nullptr;
        }

        D.mysql_free_result(meta);
        return std::make_shared<MariaDbResult>(
            std::move(colNames), std::move(rows), rows.size(), num_fields);
    }
}

bool MariaDBConnection::execute(const std::string& sql) {
    std::unique_lock<std::mutex> lock(m_mutex);

    if (!m_connected || !m_mysql) {
        lock.unlock();
        if (!connect()) return false;
        lock.lock();
    }

    auto& D = MariaDbDriver::instance();
    if (D.mysql_query(m_mysql, sql.c_str()) != 0) {
        const auto err = D.mysql_errno(m_mysql);
        if (err == 1046 && !m_database.empty()) {
            LOG_DB_QUERY_WARN("No database selected, trying USE {} and retry execute", m_database);
            if (D.mysql_select_db(m_mysql, m_database.c_str()) == 0 &&
                D.mysql_query(m_mysql, sql.c_str()) == 0) {
                return true;
            }
        }
        LOG_DB_QUERY_ERROR("MariaDB execute error: {} (errno: {})",
                           D.mysql_error(m_mysql), D.mysql_errno(m_mysql));
        if (is_connection_fatal(D.mysql_errno(m_mysql))) m_connected = false;
        return false;
    }
    return true;
}

bool MariaDBConnection::execute(const std::string& sql, const std::vector<std::string>& params) {
    std::vector<ParamType> types(params.size(), ParamType::String);
    return execute(sql, params, types);
}

bool MariaDBConnection::execute(const std::string& sql, const std::vector<std::string>& params,
                                const std::vector<ParamType>& types) {
    std::unique_lock<std::mutex> lock(m_mutex);

    if (!m_connected || !m_mysql) {
        lock.unlock();
        if (!connect()) return false;
        lock.lock();
    }

    auto& D = MariaDbDriver::instance();
    MYSQL_STMT* stmt = D.mysql_stmt_init(m_mysql);
    if (!stmt) {
        LOG_DB_QUERY_ERROR("MariaDB stmt init error: {}", D.mysql_error(m_mysql));
        return false;
    }
    struct StmtGuard {
        MariaDbDriver& D; MYSQL_STMT* s;
        ~StmtGuard() { if (s) D.mysql_stmt_close(s); }
    } guard{D, stmt};

    if (D.mysql_stmt_prepare(stmt, sql.c_str(), sql.length()) != 0) {
        LOG_DB_QUERY_ERROR("MariaDB stmt prepare error: {}", D.mysql_stmt_error(stmt));
        return false;
    }

    size_t param_count = params.size();
    std::vector<MYSQL_BIND> binds;
    std::vector<unsigned long> lengths;
    std::vector<char> nulls;
    std::vector<int> int_values;
    std::vector<std::string> param_copies;

    if (param_count > 0) {
        binds.resize(param_count);
        lengths.resize(param_count);
        nulls.resize(param_count, 0);
        int_values.resize(param_count, 0);
        param_copies = params;

        for (size_t i = 0; i < param_count; ++i) {
            ParamType type = (i < types.size()) ? types[i] : ParamType::String;
            if (type == ParamType::Int) {
                int_values[i] = std::stoi(params[i]);
                binds[i].buffer_type = MYSQL_TYPE_LONG;
                binds[i].buffer = &int_values[i];
                binds[i].buffer_length = sizeof(int_values[i]);
                binds[i].length = nullptr;
            } else {
                binds[i].buffer_type = MYSQL_TYPE_STRING;
                binds[i].buffer = (void*)param_copies[i].c_str();
                binds[i].buffer_length = param_copies[i].length();
                binds[i].length = &lengths[i];
                lengths[i] = param_copies[i].length();
            }
            binds[i].is_null = &nulls[i];
        }

        if (D.mysql_stmt_bind_param(stmt, binds.data()) != 0) {
            LOG_DB_QUERY_ERROR("MariaDB stmt bind param error: {}", D.mysql_stmt_error(stmt));
            return false;
        }
    }

    {
        // store_result 时预计算 max_length → 缓冲按真实上限一次分配
        const unsigned char update_max_length = 1;   // STMT_ATTR_UPDATE_MAX_LENGTH
        D.mysql_stmt_attr_set(stmt, (enum enum_stmt_attr_type)0, &update_max_length);
    }
    if (D.mysql_stmt_execute(stmt) != 0) {
        LOG_DB_QUERY_ERROR("MariaDB stmt execute error: {}", D.mysql_stmt_error(stmt));
        return false;
    }

    my_ulonglong affected_rows = D.mysql_stmt_affected_rows(stmt);
    LOG_DB_QUERY_DEBUG("MariaDB stmt affected rows: {}", affected_rows);
    return true;
}

bool MariaDBConnection::begin_transaction() { return execute("START TRANSACTION"); }
bool MariaDBConnection::commit() { return execute("COMMIT"); }
bool MariaDBConnection::rollback() { return execute("ROLLBACK"); }

std::string MariaDBConnection::get_last_error() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_mysql && MariaDbDriver::instance().mysql_error) {
        return MariaDbDriver::instance().mysql_error(m_mysql);
    }
    return "MariaDB connection not initialized";
}

std::string MariaDBConnection::escape_string(const std::string& str) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_mysql) return str;

    char* escaped = new char[str.length() * 2 + 1];
    MariaDbDriver::instance().mysql_real_escape_string(
        m_mysql, escaped, str.c_str(), str.length());
    std::string result(escaped);
    delete[] escaped;
    return result;
}

// ====================================================================
// 保活（Phase 3）：mysql_ping —— COM_PING，不跑查询、不产生结果集、
// 不碰 prepared stmt 状态。池 checkout 校验走它（替代 SELECT 1）。
// ====================================================================
bool MariaDBConnection::ping() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_connected || !m_mysql) return false;
    return MariaDbDriver::instance().mysql_ping(m_mysql) == 0;
}

// ====================================================================
// prepared stmt 缓存（Phase 3）：每连接 SQL→MYSQL_STMT*，省 prepare 往返。
// 访问约定：以下 helper 只在持 m_mutex 时调用（async step / disconnect 都持锁）。
// ====================================================================

// 缓存命中。命中返回的 stmt 归缓存所有（析构不 close）。
MYSQL_STMT* MariaDBConnection::lookup_stmt(const std::string& sql) {
    auto it = m_stmtCache.find(sql);
    return it != m_stmtCache.end() ? it->second : nullptr;
}

// 入缓存。超限整体清空重建（批量 IN 变长 SQL 会撑大 key 集合，宁可偶尔重 prepare
// 也不让缓存无限涨）。
void MariaDBConnection::store_stmt(const std::string& sql, MYSQL_STMT* stmt) {
    if (m_stmtCache.size() >= kMaxCachedStmts) clear_stmt_cache();
    m_stmtCache[sql] = stmt;
}

// 关掉全部缓存 stmt 并清空。
void MariaDBConnection::clear_stmt_cache() {
    auto& D = MariaDbDriver::instance();
    for (auto& kv : m_stmtCache) {
        if (kv.second && D.mysql_stmt_close) D.mysql_stmt_close(kv.second);
    }
    m_stmtCache.clear();
}

// ====================================================================
// 非阻塞状态机（显式注入的异步等待器或阻塞 poll 适配器）
// ====================================================================
// libmariadb 非阻塞协议是请求-响应：*_start 首次发起，返回 0=已完成（*ret 存阻塞版
// 返回值）或 MYSQL_WAIT_READ/WRITE/EXCEPT/TIMEOUT 位掩码（需等 socket/超时）；
// *_cont(stmt, 上轮掩码) 在事件就绪后续，返回语义同 *_start。一个 stmt 查询的完整
// 阶段：prepare → bind → execute →（有结果集）store_result → bind_result + fetch
// （store 完成后行数据全在客户端内存，fetch 不碰网络）。
//
// 连接被 FSM 链独占（ScopedConnection 持链）→ 每连接单飞行是结构性保证；op 状态只在
// 驱动线程推进。等待策略由构造注入，不能通过调用线程的局部状态猜测。
// 异步适配器交还执行器；默认 poll 适配器用于明确允许阻塞的调用方。
// 一条非阻塞查询/执行的驱动状态机。run() 迭代推进 step()：Wait → 调度续作（io
// async_wait / worker 阻塞 poll）后交还或继续；Done/Fail → 锁外跑 finish（回调可能
// 重入连接，不能在持锁时调）。worker 路径是迭代循环而非递归——大结果集 store_result
// 分多块拉取也不会爆栈。
// 必须是 MariaDBConnection 的嵌套结构体（header 里已前置声明 struct AsyncStmtOp），
// 否则访问不了 private m_mutex/m_mysql；read_stmt_rows 等纯工具函数以 static 留在
// mail_system 命名空间。
struct MariaDBConnection::AsyncStmtOp : std::enable_shared_from_this<AsyncStmtOp> {
    MariaDBConnection* conn;                    // 非拥有（owner 保活）
    std::shared_ptr<MariaDBConnection> owner;   // 保活到 op 结束
    bool want_result = false;                   // true=query false=execute
    bool text_transaction = false;             // fixed transaction commands return only OK/error
    std::string sql;
    std::vector<std::string> params;

    MYSQL_STMT* stmt = nullptr;
    bool stmt_is_cached = false;                // stmt 归连接缓存所有（析构不 close）
    bool prepare_started = false;
    bool prepare_done = false;
    bool bound = false;
    bool execute_started = false;
    bool execute_done = false;
    bool store_started = false;
    bool store_done = false;
    int last_wait = 0;                          // 最近一次 _start/_cont 返回的掩码

    // bind 参数缓冲：prepare 完成后绑定一次，execute 期间保持存活
    std::vector<MYSQL_BIND> binds;
    std::vector<unsigned long> bind_lengths;
    std::vector<char> bind_nulls;
    std::vector<std::string> param_copies;

    std::shared_ptr<IDBResult> result;          // query 完成产出
    bool exec_ok = false;                       // execute 完成产出

    // 完成回调（result, ok）。⚠ 绝不能捕获 op 自身——op 持有 done，done 再捕获 op
    // 就是 shared_ptr 循环，op（连同捕获了 ScopedConnection 的用户 cb）永远不释放，
    // 连接池会被"查完但未归还"的连接打爆。由 run() 在 op 存活时调用，result/ok
    // 以参数传入，不读 op 成员。
    std::function<void(std::shared_ptr<IDBResult>, bool)> done;

    void complete(bool ok);
    void abort_wait();

    // 持锁调用：缓存 stmt 执行/读取出错（连接死或 stmt 状态坏）→ 整体清缓存。
    // 全部缓存 stmt 都依赖同一连接，连接挂了必然一起失效；宁可下次重 prepare。
    // 清完置 stmt=nullptr，析构不再 close（clear_stmt_cache 已统一关）。
    void invalidate_cached() {
        if (stmt_is_cached) {
            conn->clear_stmt_cache();
            stmt = nullptr;
            stmt_is_cached = false;
        }
    }

    ~AsyncStmtOp();

    enum class Step { Wait, Done, Fail };
    struct StepResult { Step s; int mask; };

    StepResult step();
    void run();
    bool wait_request(int mask, pr::net::ReadinessRequest& request);
    void schedule_async_wait(int mask);
    bool blocking_wait(int mask);
};

MariaDBConnection::AsyncStmtOp::~AsyncStmtOp() {
    auto& D = MariaDbDriver::instance();
    // 缓存命中的 stmt 归连接缓存所有（连接 disconnect/clear_stmt_cache 时统一关），
    // 这里只关非缓存的临时 stmt（prepare 失败/未入缓存的）。
    if (stmt && !stmt_is_cached) {
        if (D.mysql_stmt_close) D.mysql_stmt_close(stmt);
    }
    stmt = nullptr;
}

// store 完成后逐行读进内存（纯内存，不碰网络）；失败返回 nullptr。
// 与同步 query() 的结果读取完全一致（列缓冲 + 截断重拉 + NULL 处理）。
static std::shared_ptr<IDBResult> read_stmt_rows(MYSQL_STMT* stmt, MariaDbDriver& D) {
    MYSQL_RES* meta = D.mysql_stmt_result_metadata(stmt);
    if (!meta) {
        LOG_DB_QUERY_ERROR("MariaDB async: stmt result metadata error: {}",
                           D.mysql_stmt_error(stmt));
        return nullptr;
    }
    size_t num_fields = D.mysql_num_fields(meta);
    std::vector<std::string> colNames;
    MYSQL_FIELD* fields = D.mysql_fetch_fields(meta);
    for (size_t i = 0; i < num_fields; ++i) colNames.push_back(fields[i].name);

    std::vector<std::vector<std::string>> rows;
    std::vector<MYSQL_BIND> rbinds(num_fields);
    std::vector<std::vector<char>> buffers(num_fields);
    std::vector<unsigned long> rlens(num_fields);
    std::vector<char> rnulls(num_fields);

    for (size_t i = 0; i < num_fields; ++i) {
        buffers[i].resize(fields[i].max_length > 0 ? fields[i].max_length : 256);
        memset(&rbinds[i], 0, sizeof(MYSQL_BIND));
        rbinds[i].buffer_type = MYSQL_TYPE_STRING;
        rbinds[i].buffer = buffers[i].data();
        rbinds[i].buffer_length = buffers[i].size();
        rbinds[i].length = &rlens[i];
        rbinds[i].is_null = &rnulls[i];
    }

    if (D.mysql_stmt_bind_result(stmt, rbinds.data()) != 0) {
        LOG_DB_QUERY_ERROR("MariaDB async: stmt bind result error: {}",
                           D.mysql_stmt_error(stmt));
        D.mysql_free_result(meta);
        return nullptr;
    }

    int fetch_rc;
    // 同步路径同理：MYSQL_DATA_TRUNCATED = 行可用（部分列超缓冲，循环内重取）
    while ((fetch_rc = D.mysql_stmt_fetch(stmt)) == 0 || fetch_rc == MYSQL_DATA_TRUNCATED) {
        std::vector<std::string> row_data(num_fields);
        for (size_t i = 0; i < num_fields; ++i) {
            if (rnulls[i]) {
                row_data[i] = "";
            } else {
                if (rlens[i] > buffers[i].size()) {
                    buffers[i].resize(rlens[i]);
                    rbinds[i].buffer = buffers[i].data();
                    rbinds[i].buffer_length = buffers[i].size();
                    // bind 数组在 bind_result 时已拷贝进 stmt 内部，resize 释放
                    // 旧缓冲后必须整体重绑，否则下一行 stmt_fetch 写悬垂指针
                    //（同 mysql_service.cpp 的 heap-use-after-free 修复）
                    D.mysql_stmt_bind_result(stmt, rbinds.data());
                    if (D.mysql_stmt_fetch_column(stmt, &rbinds[i], (unsigned int)i, 0) != 0) {
                        LOG_DB_QUERY_ERROR(
                            "MariaDB async stmt_fetch_column failed: col={} msg='{}'",
                            i, D.mysql_stmt_error(stmt));
                        D.mysql_free_result(meta);
                        return nullptr;
                    }
                }
                row_data[i] = std::string(buffers[i].data(), rlens[i]);
            }
        }
        rows.push_back(std::move(row_data));
    }

    if (fetch_rc != MYSQL_NO_DATA) {
        // mysql_stmt_error 对部分状态返回空串，带上 rc 数值才有诊断价值
        LOG_DB_QUERY_ERROR("MariaDB async: stmt fetch error: rc={} msg='{}'",
                           fetch_rc, D.mysql_stmt_error(stmt));
        D.mysql_free_result(meta);
        return nullptr;
    }
    D.mysql_free_result(meta);
    return std::make_shared<MariaDbResult>(
        std::move(colNames), std::move(rows), rows.size(), num_fields);
}

// 推进一步。调用方保证锁内/锁外语义：本函数自己锁 conn->m_mutex，返回时锁已释放。
MariaDBConnection::AsyncStmtOp::StepResult MariaDBConnection::AsyncStmtOp::step() {
    std::lock_guard<std::mutex> lk(conn->m_mutex);
    auto& D = MariaDbDriver::instance();
    if (!conn->m_mysql) return {Step::Fail, 0};

    // MySQL does not support preparing every transaction command (e.g. START
    // TRANSACTION returns ER_UNSUPPORTED_PS). These fixed commands use COM_QUERY
    // and only need its OK/error response; DML still uses the prepared path below.
    if (text_transaction) {
        if (!conn->m_connected) return {Step::Fail, 0};
        int ret = 0;
        const int mask = execute_started
            ? D.mysql_real_query_cont(&ret, conn->m_mysql, last_wait)
            : D.mysql_real_query_start(&ret, conn->m_mysql, sql.data(), static_cast<unsigned long>(sql.size()));
        execute_started = true;
        if (mask) return {Step::Wait, mask};
        if (ret != 0) {
            const auto err = D.mysql_errno(conn->m_mysql);
            if (is_connection_fatal(err)) conn->m_connected = false;
            LOG_DB_QUERY_ERROR("MariaDB async transaction {} failed: {} (errno: {})", sql,
                               D.mysql_error(conn->m_mysql), err);
            return {Step::Fail, 0};
        }
        exec_ok = true;
        return {Step::Done, 0};
    }

    // ---- stmt 获取：缓存命中直接复用（跳过 prepare 往返）；未命中新建后缓存 ----
    if (!stmt) {
        stmt = conn->lookup_stmt(sql);        // 持锁调用
        if (stmt) {
            stmt_is_cached = true;
            prepare_done = true;              // 复用：省 prepare，直接 bind + execute
        } else {
            stmt = D.mysql_stmt_init(conn->m_mysql);
            if (!stmt) {
                LOG_DB_QUERY_ERROR("MariaDB async: stmt init error: {}",
                                   D.mysql_error(conn->m_mysql));
                return {Step::Fail, 0};
            }
        }
    }

    // ---- prepare（非阻塞，仅缓存未命中时） ----
    int ret = 0;
    if (!prepare_done) {
        int rc;
        if (!prepare_started) {
            rc = D.mysql_stmt_prepare_start(&ret, stmt, sql.data(), (unsigned long)sql.size());
            prepare_started = true;
        } else {
            rc = D.mysql_stmt_prepare_cont(&ret, stmt, last_wait);
        }
        if (rc) { last_wait = rc; return {Step::Wait, rc}; }
        if (ret != 0) {
            LOG_DB_QUERY_ERROR("MariaDB async: prepare error: {} (sql={})",
                               D.mysql_stmt_error(stmt), sql);
            if (is_connection_fatal(D.mysql_errno(conn->m_mysql))) conn->m_connected = false;
            if (stmt && !stmt_is_cached) { D.mysql_stmt_close(stmt); stmt = nullptr; }
            return {Step::Fail, 0};
        }
        // 新 prepare 完成 → 入缓存（缓存所有权，析构不再 close）
        conn->store_stmt(sql, stmt);
        stmt_is_cached = true;
        prepare_done = true;
    }

    // ---- bind 参数（纯内存，prepare 完成后一次） ----
    if (!bound) {
        size_t n = params.size();
        if (n > 0) {
            binds.resize(n);
            bind_lengths.resize(n);
            bind_nulls.assign(n, 0);
            param_copies = params;
            for (size_t i = 0; i < n; ++i) {
                binds[i].buffer_type = MYSQL_TYPE_STRING;
                binds[i].buffer = (void*)param_copies[i].c_str();
                binds[i].buffer_length = param_copies[i].length();
                binds[i].length = &bind_lengths[i];
                bind_lengths[i] = param_copies[i].length();
                binds[i].is_null = &bind_nulls[i];
            }
            if (D.mysql_stmt_bind_param(stmt, binds.data()) != 0) {
                LOG_DB_QUERY_ERROR("MariaDB async: bind param error: {}",
                                   D.mysql_stmt_error(stmt));
                return {Step::Fail, 0};
            }
        }
        bound = true;
    }

    // ---- execute（非阻塞） ----
    if (!execute_done) {
        int rc;
        if (!execute_started) {
            // STMT_ATTR_UPDATE_MAX_LENGTH：store 完成后 max_length 为真实列长，
            // read_stmt_rows 的缓冲一次到位，正常路径不进截断重取分支
            const unsigned char update_max_length = 1;
            D.mysql_stmt_attr_set(stmt, (enum enum_stmt_attr_type)0,
                                  &update_max_length);
            rc = D.mysql_stmt_execute_start(&ret, stmt);
            execute_started = true;
        } else {
            rc = D.mysql_stmt_execute_cont(&ret, stmt, last_wait);
        }
        if (rc) { last_wait = rc; return {Step::Wait, rc}; }
        if (ret != 0) {
            LOG_DB_QUERY_ERROR("MariaDB async: execute error: {}", D.mysql_stmt_error(stmt));
            if (is_connection_fatal(D.mysql_errno(conn->m_mysql))) conn->m_connected = false;
            invalidate_cached();
            return {Step::Fail, 0};
        }
        execute_done = true;
    }

    // ---- 无结果集（INSERT/UPDATE/DELETE 等）→ 完成 ----
    unsigned int fcount = D.mysql_stmt_field_count(stmt);
    if (fcount == 0) {
        exec_ok = true;
        return {Step::Done, 0};
    }

    // ---- store_result（把全部行拉进客户端内存，非阻塞） ----
    if (!store_done) {
        int rc;
        if (!store_started) {
            rc = D.mysql_stmt_store_result_start(&ret, stmt);
            store_started = true;
        } else {
            rc = D.mysql_stmt_store_result_cont(&ret, stmt, last_wait);
        }
        if (rc) { last_wait = rc; return {Step::Wait, rc}; }
        if (ret != 0) {
            LOG_DB_QUERY_ERROR("MariaDB async: store result error: {}",
                               D.mysql_stmt_error(stmt));
            if (is_connection_fatal(D.mysql_errno(conn->m_mysql))) conn->m_connected = false;
            invalidate_cached();
            return {Step::Fail, 0};
        }
        store_done = true;
    }

    // execute() 误用到带结果集的 SQL：拉完即弃，保持连接干净（协议是请求-响应，
    // 不消费结果集会让下一条命令 "commands out of sync"）。
    if (!want_result) {
        D.mysql_stmt_free_result(stmt);
        exec_ok = true;
        return {Step::Done, 0};
    }

    // ---- 读行（store 完成后全在内存） ----
    result = read_stmt_rows(stmt, D);
    if (!result) {
        invalidate_cached();
        return {Step::Fail, 0};
    }
    // 缓存 stmt 复用：结果已全量消费，free_result 为下次 execute 腾干净状态
    // （省掉 mysql_stmt_reset 那趟往返）。
    if (stmt_is_cached) D.mysql_stmt_free_result(stmt);
    return {Step::Done, 0};
}

// Translate Connector/C masks at the driver boundary. The injected waiter owns
// scheduling, deadlines, and handle observation; the connector owns all socket IO.
static unsigned readiness_events(int mask) {
    unsigned events = 0;
    if (mask & MYSQL_WAIT_READ) events |= pr::net::ReadyRead;
    if (mask & MYSQL_WAIT_WRITE) events |= pr::net::ReadyWrite;
    if (mask & MYSQL_WAIT_EXCEPT) events |= pr::net::ReadyExcept;
    if (mask & MYSQL_WAIT_TIMEOUT) events |= pr::net::ReadyTimeout;
    return events;
}
static int connector_events(unsigned events) {
    int mask = 0;
    if (events & pr::net::ReadyRead) mask |= MYSQL_WAIT_READ;
    if (events & pr::net::ReadyWrite) mask |= MYSQL_WAIT_WRITE;
    if (events & pr::net::ReadyExcept) mask |= MYSQL_WAIT_EXCEPT;
    if (events & pr::net::ReadyTimeout) mask |= MYSQL_WAIT_TIMEOUT;
    return mask;
}
bool MariaDBConnection::AsyncStmtOp::wait_request(int mask, pr::net::ReadinessRequest& request) {
    auto& driver = MariaDbDriver::instance();
    std::lock_guard<std::mutex> lock(conn->m_mutex);
    if (!conn->m_mysql) return false;
    request.native_handle = static_cast<int>(driver.mysql_get_socket(conn->m_mysql));
    request.events = readiness_events(mask);
    const unsigned timeout = driver.mysql_get_timeout_value_ms
        ? driver.mysql_get_timeout_value_ms(conn->m_mysql) : 0;
    const bool has_io = request.events & (pr::net::ReadyRead | pr::net::ReadyWrite | pr::net::ReadyExcept);
    request.timeout = std::chrono::milliseconds(timeout ? static_cast<long long>(timeout) : (has_io ? -1 : 1000));
    return true;
}
void MariaDBConnection::AsyncStmtOp::complete(bool ok) {
    {
        std::lock_guard<std::mutex> lock(conn->m_mutex);
        conn->set_socket_nonblocking(false);
        conn->m_asyncInFlight.store(false, std::memory_order_release);
    }
    // The callback can immediately start a new operation on this connection.
    if (done) done(result, ok);
}

void MariaDBConnection::AsyncStmtOp::abort_wait() {
    if (text_transaction) {
        // The connector is still suspended mid-command. Don't reuse the session
        // or let closing cached statements write on the partially consumed stream.
        {
            std::lock_guard<std::mutex> lock(conn->m_mutex);
            auto& D = MariaDbDriver::instance();
            if (conn->m_mysql) {
                const auto fd = D.mysql_get_socket(conn->m_mysql);
                if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
            }
        }
        conn->disconnect();
    }
    complete(false);
}

void MariaDBConnection::AsyncStmtOp::schedule_async_wait(int mask) {
    pr::net::ReadinessRequest request;
    if (!wait_request(mask, request)) { abort_wait(); return; }
    auto self = shared_from_this();
    try {
        conn->m_readinessWaiter->async_wait(request, [self](pr::net::ReadinessResult ready) {
            if (ready.error) { self->abort_wait(); return; }
            self->last_wait = connector_events(ready.events);
            self->run();
        });
    } catch (const std::exception& error) {
        LOG_DB_QUERY_ERROR("MariaDB readiness wait failed: {}", error.what());
        abort_wait();
    }
}
bool MariaDBConnection::AsyncStmtOp::blocking_wait(int mask) {
    pr::net::ReadinessRequest request;
    if (!wait_request(mask, request)) return false;
    auto ready = conn->m_readinessWaiter->wait(request);
    if (ready.error) return false;
    last_wait = connector_events(ready.events);
    return true;
}

void MariaDBConnection::AsyncStmtOp::run() {
    for (;;) {
        StepResult r = step();
        if (r.s == Step::Done || r.s == Step::Fail) {
            complete(r.s == Step::Done && exec_ok);
            return;
        }
        if (conn->m_readinessWaiter->asynchronous()) {
            schedule_async_wait(r.mask);   // io 线程：交还事件循环
            return;
        }
        if (!blocking_wait(r.mask)) {      // worker：阻塞 poll 后继续迭代
            abort_wait();
            return;
        }
    }
}

// ====================================================================
// MariaDBConnection —— 非阻塞 async override（阶段 2）
// ====================================================================
// 统一入口：构造 op（捕获 conn + sql + params + 完成回调），设 m_asyncInFlight
// 守卫，然后 op->run() 驱动。finish 回调先清 in-flight 再跑用户回调——用户回调会
// 继续 FSM 链，可能立刻在同一条连接上发起下一条查询（链式 CPS）。
//
// ⚠ 异步窗口必须持有 O_NONBLOCK：libmariadb 对支持 TLS 的服务端默认握手 TLS，
// 连接随后落回阻塞模式，SSL_read 会在 *_start/*_cont 内部直接阻塞在 read() 上——
// my_context 协程等不到 EAGAIN 无法挂起返回 WAIT_READ，async 整条链退化成同步
// 执行且跑在调用线程上（慢 DB 下吞吐 = io 线程数 / 单查询 RTT，io 线程全被 DB
// 等待钉死；bench/imap REPORT 2026-09-24 采样实锤）。 Conversely 同步 API
// （pool 初始化脚本 / ping / 同步 query）在本构建 + TLS 下要求阻塞 fd，直接置
// O_NONBLOCK 会报 "TLS/SSL error"——所以只在异步 op 期间开，done 里恢复。
bool MariaDBConnection::claim_async_op() {
    bool expected = false;
    if (m_asyncInFlight.compare_exchange_strong(expected, true)) return true;
    LOG_DB_QUERY_ERROR("MariaDB async: connection {} already has an in-flight operation", (void*)this);
    return false;
}

void MariaDBConnection::start_async_op(const std::shared_ptr<AsyncStmtOp>& op) {
    if (!claim_async_op()) {
        // Rejection doesn't own the socket mode or the in-flight flag.
        if (op->done) op->done(nullptr, false);
        return;
    }
    bool socket_ready;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        socket_ready = set_socket_nonblocking(true);
    }
    if (op->text_transaction && !socket_ready) {
        LOG_DB_QUERY_ERROR("MariaDB async transaction {} could not enable nonblocking socket IO", op->sql);
        op->complete(false);
        return;
    }
    op->run();
}

// 只在标志变化时发 fcntl，避免每次查询两笔无谓系统调用。
bool MariaDBConnection::set_socket_nonblocking(bool on) {
    auto& D = MariaDbDriver::instance();
    if (!m_mysql || !D.mysql_get_socket) return false;
    int fd = static_cast<int>(D.mysql_get_socket(m_mysql));
    if (fd < 0) return false;
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    bool is_on = (flags & O_NONBLOCK) != 0;
    if (is_on == on) return true;
    int want = on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    if (::fcntl(fd, F_SETFL, want) != 0) {
        LOG_DATABASE_WARN("MariaDB: fcntl O_NONBLOCK={} failed (fd={}): {}",
                          on, fd, strerror(errno));
        return false;
    }
    return true;
}

void MariaDBConnection::async_query(const std::string& sql, QueryCallback cb) {
    async_query(sql, std::vector<std::string>{}, std::move(cb));
}

void MariaDBConnection::async_query(const std::string& sql,
                                    const std::vector<std::string>& params,
                                    QueryCallback cb) {
    if (!MariaDbDriver::instance().has_nonblocking()) {
        // 缺非阻塞符号（老 libmariadb）：回退同步执行（旧行为）
        if (cb) cb(query(sql, params));
        return;
    }
    auto op = std::make_shared<AsyncStmtOp>();
    op->conn = this;
    op->owner = shared_from_this();
    op->want_result = true;
    op->sql = sql;
    op->params = params;
    op->done = [cb = std::move(cb)](std::shared_ptr<IDBResult> result, bool /*ok*/) {
        if (cb) cb(std::move(result));
    };
    start_async_op(op);
}

void MariaDBConnection::async_execute(const std::string& sql, ExecuteCallback cb) {
    async_execute(sql, std::vector<std::string>{}, std::move(cb));
}

void MariaDBConnection::async_execute(const std::string& sql,
                                      const std::vector<std::string>& params,
                                      ExecuteCallback cb) {
    if (!MariaDbDriver::instance().has_nonblocking()) {
        if (cb) cb(execute(sql, params));
        return;
    }
    auto op = std::make_shared<AsyncStmtOp>();
    op->conn = this;
    op->owner = shared_from_this();
    op->want_result = false;
    op->sql = sql;
    op->params = params;
    op->done = [cb = std::move(cb)](std::shared_ptr<IDBResult> /*result*/, bool ok) {
        if (cb) cb(ok);
    };
    start_async_op(op);
}

void MariaDBConnection::async_transaction(const char* sql, bool (MariaDBConnection::*sync)(), ExecuteCallback cb) {
    if (!MariaDbDriver::instance().has_nonblocking_transaction()) {
        static std::once_flag warned;
        std::call_once(warned, [] {
            LOG_DATABASE_WARN("MariaDB: async transaction text API unavailable "
                              "(mysql_real_query_start/cont or mysql_get_socket missing); "
                              "START TRANSACTION, COMMIT and ROLLBACK use synchronous text protocol");
        });
        if (!cb) return;
        if (!claim_async_op()) { cb(false); return; }
        bool ok;
        try { ok = (this->*sync)(); }
        catch (...) {
            m_asyncInFlight.store(false, std::memory_order_release);
            throw;
        }
        m_asyncInFlight.store(false, std::memory_order_release);
        cb(ok);
        return;
    }

    auto op = std::make_shared<AsyncStmtOp>();
    op->conn = this;
    op->owner = shared_from_this();
    op->text_transaction = true;
    op->sql = sql;
    op->done = [cb = std::move(cb)](std::shared_ptr<IDBResult> /*result*/, bool ok) {
        if (cb) cb(ok);
    };
    start_async_op(op);
}

void MariaDBConnection::async_begin_transaction(ExecuteCallback cb) {
    async_transaction("START TRANSACTION", &MariaDBConnection::begin_transaction, std::move(cb));
}

void MariaDBConnection::async_commit(ExecuteCallback cb) {
    async_transaction("COMMIT", &MariaDBConnection::commit, std::move(cb));
}

void MariaDBConnection::async_rollback(ExecuteCallback cb) {
    async_transaction("ROLLBACK", &MariaDBConnection::rollback, std::move(cb));
}

// ====================================================================
// MariaDBService
// ====================================================================

std::shared_ptr<IDBConnection> MariaDBService::create_connection(
    const std::string& host, const std::string& user, const std::string& password,
    const std::string& database, unsigned int port) {
    auto conn = std::make_shared<MariaDBConnection>(waiters_ ? waiters_() : nullptr);
    conn->set_connection_params(host, user, password, database, port);
    return conn;
}

} // namespace mail_system
