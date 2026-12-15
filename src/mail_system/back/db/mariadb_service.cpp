#include "mail_system/back/db/mariadb_service.h"
#include "framework/db/db_pool_config.h"
#include "mail_system/back/common/logger.h"
#include <chrono>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <exception>
#include <fcntl.h>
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
        case 2014:  // CR_COMMANDS_OUT_OF_SYNC
        case 2026:  // CR_SSL_CONNECTION_ERROR
        case 2027:  // CR_MALFORMED_PACKET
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
    ok &= sym(&mysql_sqlstate,                "mysql_sqlstate");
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
    ok &= sym(&mysql_stmt_errno,              "mysql_stmt_errno");
    ok &= sym(&mysql_stmt_sqlstate,           "mysql_stmt_sqlstate");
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
    LOG_DATABASE_INFO("MariaDbDriver: libmariadb loaded (nonblocking={}, text_nonblocking={})",
                      has_nonblocking(), has_nonblocking_transaction());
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
    : MariaDBConnection(std::move(waiter), 5, 0, 0) {}

MariaDBConnection::MariaDBConnection(std::shared_ptr<pr::net::IReadinessWaiter> waiter,
                                     unsigned int connect_timeout_seconds,
                                     unsigned int read_timeout_seconds,
                                     unsigned int write_timeout_seconds)
    : m_readinessWaiter(waiter ? std::move(waiter) : pr::net::make_poll_readiness_waiter()),
      m_mysql(nullptr), m_port(3306), m_connect_timeout_seconds(connect_timeout_seconds),
      m_read_timeout_seconds(read_timeout_seconds), m_write_timeout_seconds(write_timeout_seconds),
      m_connected(false) {}

MariaDBConnection::~MariaDBConnection() {
    disconnect();
}

void MariaDBConnection::clear_error() {
    m_last_error_snapshot.reset();
    m_last_error_operation = nullptr;
}

void MariaDBConnection::invalidate_session() {
    m_connected = false;
    if (m_transaction != TransactionState::Idle) m_transaction = TransactionState::Lost;
}

void MariaDBConnection::capture_error(const char* operation, unsigned int native_code,
                                      const char* sqlstate) {
    m_last_error_operation = operation;
    // Keep only the native number and a valid SQLSTATE. Server messages can echo
    // SQL text or bound values (for example, a duplicate key value).
    std::string state = sqlstate ? sqlstate : "";
    if (state.size() != 5 || state.find_first_not_of("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ") != std::string::npos)
        state.clear();
    if (is_connection_fatal(native_code) || state.compare(0, 2, "08") == 0) {
        invalidate_session();
    } else if (m_transaction == TransactionState::Active &&
               (native_code == 1205 || native_code == 1213 || state == "40001")) {
        // A deadlock or configured lock timeout may have rolled back the server
        // transaction already. Do not let subsequent statements autocommit.
        m_transaction = TransactionState::NeedsRollback;
    }
    LOG_DB_QUERY_ERROR("MariaDB {} failed: errno={} sqlstate={}", operation, native_code, state);
    if (native_code != 0) {
        m_last_error_snapshot = pr::DBErrorSnapshot{pr::DBErrorBackend::mysql, native_code, std::move(state)};
    }
}

void MariaDBConnection::capture_connection_error(const char* operation) {
    auto& D = MariaDbDriver::instance();
    capture_error(operation, D.mysql_errno(m_mysql), D.mysql_sqlstate(m_mysql));
}

void MariaDBConnection::capture_statement_error(const char* operation, MYSQL_STMT* stmt) {
    auto& D = MariaDbDriver::instance();
    const auto code = D.mysql_stmt_errno(stmt);
    if (code != 0) {
        capture_error(operation, code, D.mysql_stmt_sqlstate(stmt));
        // Some Connector/C failures also report a broken transport on the
        // connection handle. Keep the statement diagnostic for the caller.
        if (is_connection_fatal(D.mysql_errno(m_mysql))) invalidate_session();
    } else {
        capture_connection_error(operation);
    }
}

bool MariaDBConnection::init_mysql() {
    auto& D = MariaDbDriver::instance();
    m_mysql = D.mysql_init(nullptr);
    if (!m_mysql) {
        capture_error("connection initialization", 0, nullptr);
        return false;
    }
    const auto set_option = [&](enum mysql_option option, const char* name, const void* value) {
        if (D.mysql_options(m_mysql, option, value) == 0) return true;
        capture_connection_error(name);
        return false;
    };
    const auto set_timeout = [&](enum mysql_option option, const char* name, unsigned int seconds) {
        return seconds == 0 || set_option(option, name, &seconds);
    };
    const my_bool reconnect = 0;
    return set_timeout(MYSQL_OPT_CONNECT_TIMEOUT, "MYSQL_OPT_CONNECT_TIMEOUT", m_connect_timeout_seconds) &&
           set_timeout(MYSQL_OPT_READ_TIMEOUT, "MYSQL_OPT_READ_TIMEOUT", m_read_timeout_seconds) &&
           set_timeout(MYSQL_OPT_WRITE_TIMEOUT, "MYSQL_OPT_WRITE_TIMEOUT", m_write_timeout_seconds) &&
           set_option(MYSQL_OPT_RECONNECT, "MYSQL_OPT_RECONNECT", &reconnect) &&
           // The optional *_start/*_cont paths need Connector/C coroutine support.
           (!(D.has_nonblocking() || D.has_nonblocking_transaction()) ||
            set_option(MYSQL_OPT_NONBLOCK, "MYSQL_OPT_NONBLOCK", nullptr));
}

void MariaDBConnection::set_connection_params(
    const std::string& host, const std::string& user, const std::string& password,
    const std::string& database, unsigned int port) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_host = host;
    m_user = user;
    m_password = password;
    m_database = database;
    m_port = port;
}

bool MariaDBConnection::connect() {
    std::lock_guard<std::mutex> lock(m_mutex);
    clear_error();
    return connect_locked();
}

bool MariaDBConnection::connect_locked() {
    if (m_transaction == TransactionState::NeedsRollback || m_transaction == TransactionState::Lost) {
        capture_error("connection blocked by failed transaction", 0, nullptr);
        return false;
    }
    if (m_connected && m_mysql) return true;
    if (m_transaction != TransactionState::Idle) return false;

    auto& D = MariaDbDriver::instance();
    if (!D.ensure_loaded()) {
        capture_error("driver load", 0, nullptr);
        return false;
    }
    // Rebuild the handle and invalidate cached statements after a dead session.
    close_mysql();
    if (!init_mysql()) {
        close_mysql();
        return false;
    }
    if (!D.mysql_real_connect(m_mysql, m_host.c_str(), m_user.c_str(), m_password.c_str(),
                              m_database.c_str(), m_port, nullptr, 0)) {
        capture_connection_error("connect");
    } else if (D.mysql_set_character_set(m_mysql, "utf8mb4") != 0) {
        capture_connection_error("set character set");
    } else {
        m_connected = true;
        LOG_DATABASE_DEBUG("MariaDB connected successfully");
        return true;
    }
    close_mysql();
    return false;
}

void MariaDBConnection::close_mysql() {
    clear_stmt_cache();
    if (m_mysql) MariaDbDriver::instance().mysql_close(m_mysql);
    m_mysql = nullptr;
    m_connected = false;
}

void MariaDBConnection::disconnect() {
    std::lock_guard<std::mutex> lock(m_mutex);
    close_mysql();
    m_transaction = TransactionState::Idle;
    clear_error();
}

bool MariaDBConnection::is_connected() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_connected && m_mysql && m_transaction != TransactionState::Lost;
}

bool MariaDBConnection::ensure_statement_session(bool allow_connect) {
    if (m_transaction == TransactionState::NeedsRollback || m_transaction == TransactionState::Lost) {
        capture_error("statement blocked by failed transaction", 0, nullptr);
        return false;
    }
    if (m_connected && m_mysql) return true;
    if (allow_connect) return connect_locked();
    capture_error("statement requires an open session", 0, nullptr);
    return false;
}

bool MariaDBConnection::execute_text(const char* sql, const char* operation, bool retry_select_db) {
    auto& D = MariaDbDriver::instance();
    if (D.mysql_query(m_mysql, sql) == 0) return true;
    if (retry_select_db && D.mysql_errno(m_mysql) == 1046 && !m_database.empty()) {
        LOG_DB_QUERY_WARN("MariaDB: no database selected; retrying after selecting the configured database");
        if (D.mysql_select_db(m_mysql, m_database.c_str()) == 0 && D.mysql_query(m_mysql, sql) == 0)
            return true;
    }
    capture_connection_error(operation);
    return false;
}

std::shared_ptr<IDBResult> MariaDBConnection::query(const std::string& sql) {
    std::lock_guard<std::mutex> lock(m_mutex);
    clear_error();
    if (!ensure_statement_session(true) || !execute_text(sql.c_str(), "text query", true)) return nullptr;

    auto& D = MariaDbDriver::instance();
    MYSQL_RES* result = D.mysql_store_result(m_mysql);
    if (!result) {
        if (D.mysql_field_count(m_mysql) != 0 || D.mysql_errno(m_mysql) != 0)
            capture_connection_error("text store result");
        return nullptr;
    }
    return std::make_shared<MariaDbResult>(result);
}

std::shared_ptr<IDBResult> MariaDBConnection::query(
    const std::string& sql, const std::vector<std::string>& params) {
    std::lock_guard<std::mutex> lock(m_mutex);
    clear_error();
    if (!ensure_statement_session(true)) return nullptr;

    auto& D = MariaDbDriver::instance();
    MYSQL_STMT* stmt = D.mysql_stmt_init(m_mysql);
    if (!stmt) {
        capture_connection_error("stmt init");
        return nullptr;
    }
    struct StmtGuard {
        MariaDbDriver& D; MYSQL_STMT* s;
        ~StmtGuard() { if (s) D.mysql_stmt_close(s); }
    } guard{D, stmt};

    if (D.mysql_stmt_prepare(stmt, sql.c_str(), sql.length()) != 0) {
        capture_statement_error("stmt prepare", stmt);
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
            capture_statement_error("stmt bind param", stmt);
            return nullptr;
        }
    }

    const my_bool update_max_length = 1;
    if (D.mysql_stmt_attr_set(stmt, STMT_ATTR_UPDATE_MAX_LENGTH, &update_max_length) != 0) {
        capture_statement_error("stmt set result attribute", stmt);
        return nullptr;
    }
    if (D.mysql_stmt_execute(stmt) != 0) {
        capture_statement_error("stmt execute", stmt);
        return nullptr;
    }
    if (D.mysql_stmt_field_count(stmt) == 0) return nullptr;
    if (D.mysql_stmt_store_result(stmt) != 0) {
        capture_statement_error("stmt store result", stmt);
        return nullptr;
    }
    return read_stmt_rows(stmt);
}

bool MariaDBConnection::execute(const std::string& sql) {
    std::lock_guard<std::mutex> lock(m_mutex);
    clear_error();
    return ensure_statement_session(true) && execute_text(sql.c_str(), "text execute", true);
}

bool MariaDBConnection::execute(const std::string& sql, const std::vector<std::string>& params) {
    std::vector<ParamType> types(params.size(), ParamType::String);
    return execute(sql, params, types);
}

bool MariaDBConnection::execute(const std::string& sql, const std::vector<std::string>& params,
                                const std::vector<ParamType>& types) {
    std::lock_guard<std::mutex> lock(m_mutex);
    clear_error();
    if (!ensure_statement_session(true)) return false;

    auto& D = MariaDbDriver::instance();
    MYSQL_STMT* stmt = D.mysql_stmt_init(m_mysql);
    if (!stmt) {
        capture_connection_error("stmt init");
        return false;
    }
    struct StmtGuard {
        MariaDbDriver& D; MYSQL_STMT* s;
        ~StmtGuard() { if (s) D.mysql_stmt_close(s); }
    } guard{D, stmt};

    if (D.mysql_stmt_prepare(stmt, sql.c_str(), sql.length()) != 0) {
        capture_statement_error("stmt prepare", stmt);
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
            capture_statement_error("stmt bind param", stmt);
            return false;
        }
    }

    {
        // store_result 时预计算 max_length → 缓冲按真实上限一次分配
        const my_bool update_max_length = 1;
        if (D.mysql_stmt_attr_set(stmt, STMT_ATTR_UPDATE_MAX_LENGTH, &update_max_length) != 0) {
            capture_statement_error("stmt set result attribute", stmt);
            return false;
        }
    }
    if (D.mysql_stmt_execute(stmt) != 0) {
        capture_statement_error("stmt execute", stmt);
        return false;
    }

    my_ulonglong affected_rows = D.mysql_stmt_affected_rows(stmt);
    LOG_DB_QUERY_DEBUG("MariaDB stmt affected rows: {}", affected_rows);
    return true;
}

const char* MariaDBConnection::transaction_sql(TransactionCommand command) {
    switch (command) {
        case TransactionCommand::Begin: return "START TRANSACTION";
        case TransactionCommand::Commit: return "COMMIT";
        case TransactionCommand::Rollback: return "ROLLBACK";
    }
    return "";
}

bool MariaDBConnection::transaction_allowed(TransactionCommand command, bool allow_connect) {
    if (m_transaction == TransactionState::Lost ||
        (m_transaction == TransactionState::NeedsRollback && command != TransactionCommand::Rollback) ||
        (m_transaction == TransactionState::Active && command == TransactionCommand::Begin)) {
        capture_error("transaction command rejected in current transaction state", 0, nullptr);
        return false;
    }
    if (m_connected && m_mysql) return true;
    // COMMIT/ROLLBACK must never open a connection, even on an idle object.
    if (command == TransactionCommand::Begin && allow_connect) return connect_locked();
    capture_error("transaction command requires an open session", 0, nullptr);
    return false;
}

void MariaDBConnection::transaction_finished(TransactionCommand command, bool ok) {
    // An unacknowledged control command might have been executed by the server.
    // In particular, a new connection cannot resolve an ambiguous COMMIT.
    if (!ok) {
        invalidate_session();
        return;
    }
    m_transaction = command == TransactionCommand::Begin ? TransactionState::Active : TransactionState::Idle;
}

bool MariaDBConnection::run_transaction(TransactionCommand command) {
    std::lock_guard<std::mutex> lock(m_mutex);
    clear_error();
    if (!transaction_allowed(command, true)) return false;
    m_transaction = TransactionState::Lost; // until this physical session acknowledges the command
    const char* sql = transaction_sql(command);
    const bool ok = execute_text(sql, sql, false);
    transaction_finished(command, ok);
    return ok;
}

bool MariaDBConnection::begin_transaction() { return run_transaction(TransactionCommand::Begin); }
bool MariaDBConnection::commit() { return run_transaction(TransactionCommand::Commit); }
bool MariaDBConnection::rollback() { return run_transaction(TransactionCommand::Rollback); }

std::string MariaDBConnection::get_last_error() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_last_error_operation) return m_mysql ? "" : "MariaDB connection not initialized";
    auto message = std::string("MariaDB ") + m_last_error_operation + " failed";
    if (m_last_error_snapshot) {
        message += " (errno=" + std::to_string(m_last_error_snapshot->native_code) +
                   " sqlstate=" + m_last_error_snapshot->sqlstate + ")";
    }
    return message;
}

std::optional<pr::DBErrorSnapshot> MariaDBConnection::last_error_snapshot() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_last_error_snapshot;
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
    clear_error();
    if (!m_connected || !m_mysql || m_transaction == TransactionState::Lost) return false;
    if (MariaDbDriver::instance().mysql_ping(m_mysql) == 0) return true;
    capture_connection_error("ping");
    return false;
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
    std::optional<TransactionCommand> transaction; // fixed transaction commands return only OK/error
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

// Both paths buffer the result before reading rows. UPDATE_MAX_LENGTH lets
// the connector size most columns without a truncation/refetch round trip.
std::shared_ptr<IDBResult> MariaDBConnection::read_stmt_rows(MYSQL_STMT* stmt) {
    auto& D = MariaDbDriver::instance();
    std::unique_ptr<MYSQL_RES, decltype(D.mysql_free_result)> meta(D.mysql_stmt_result_metadata(stmt),
                                                                 D.mysql_free_result);
    if (!meta) {
        capture_statement_error("stmt result metadata", stmt);
        return nullptr;
    }
    size_t num_fields = D.mysql_num_fields(meta.get());
    std::vector<std::string> colNames;
    MYSQL_FIELD* fields = D.mysql_fetch_fields(meta.get());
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
        capture_statement_error("stmt bind result", stmt);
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
                    // Fetch using the local bind first: Connector/C can reset
                    // the current-row cursor on rebind. Then refresh its copy
                    // of the bind array before fetching the next row.
                    if (D.mysql_stmt_fetch_column(stmt, &rbinds[i], static_cast<unsigned int>(i), 0) != 0) {
                        capture_statement_error("stmt fetch column", stmt);
                        return nullptr;
                    }
                    if (D.mysql_stmt_bind_result(stmt, rbinds.data()) != 0) {
                        capture_statement_error("stmt rebind result", stmt);
                        return nullptr;
                    }
                }
                row_data[i] = std::string(buffers[i].data(), rlens[i]);
            }
        }
        rows.push_back(std::move(row_data));
    }

    if (fetch_rc != MYSQL_NO_DATA) {
        capture_statement_error("stmt fetch", stmt);
        return nullptr;
    }
    const auto row_count = rows.size();
    return std::make_shared<MariaDbResult>(std::move(colNames), std::move(rows), row_count, num_fields);
}

// 推进一步。调用方保证锁内/锁外语义：本函数自己锁 conn->m_mutex，返回时锁已释放。
MariaDBConnection::AsyncStmtOp::StepResult MariaDBConnection::AsyncStmtOp::step() {
    std::lock_guard<std::mutex> lk(conn->m_mutex);
    auto& D = MariaDbDriver::instance();
    if (!conn->m_mysql || !conn->m_connected) return {Step::Fail, 0};

    // The fixed transaction commands use COM_QUERY and only need its OK/error
    // response. DML still uses the prepared path below.
    if (transaction) {
        if (!execute_started) conn->m_transaction = TransactionState::Lost;
        int ret = 0;
        const int mask = execute_started
            ? D.mysql_real_query_cont(&ret, conn->m_mysql, last_wait)
            : D.mysql_real_query_start(&ret, conn->m_mysql, sql.data(), static_cast<unsigned long>(sql.size()));
        execute_started = true;
        if (mask) return {Step::Wait, mask};
        conn->transaction_finished(*transaction, ret == 0);
        if (ret != 0) {
            conn->capture_connection_error(transaction_sql(*transaction));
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
                conn->capture_connection_error("async stmt init");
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
            conn->capture_statement_error("async stmt prepare", stmt);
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
                conn->capture_statement_error("async stmt bind param", stmt);
                invalidate_cached();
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
            const my_bool update_max_length = 1;
            if (D.mysql_stmt_attr_set(stmt, STMT_ATTR_UPDATE_MAX_LENGTH, &update_max_length) != 0) {
                conn->capture_statement_error("async stmt set result attribute", stmt);
                invalidate_cached();
                return {Step::Fail, 0};
            }
            rc = D.mysql_stmt_execute_start(&ret, stmt);
            execute_started = true;
        } else {
            rc = D.mysql_stmt_execute_cont(&ret, stmt, last_wait);
        }
        if (rc) { last_wait = rc; return {Step::Wait, rc}; }
        if (ret != 0) {
            conn->capture_statement_error("async stmt execute", stmt);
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
            conn->capture_statement_error("async stmt store result", stmt);
            invalidate_cached();
            return {Step::Fail, 0};
        }
        store_done = true;
    }

    // execute() 误用到带结果集的 SQL：拉完即弃，保持连接干净（协议是请求-响应，
    // 不消费结果集会让下一条命令 "commands out of sync"）。
    if (want_result) {
        result = conn->read_stmt_rows(stmt);
        if (!result) {
            invalidate_cached();
            return {Step::Fail, 0};
        }
    }
    // 缓存 stmt 复用：结果已全量消费，free_result 为下次 execute 腾干净状态
    // （省掉 mysql_stmt_reset 那趟往返）。
    if (D.mysql_stmt_free_result(stmt) != 0) {
        conn->capture_statement_error("async stmt free result", stmt);
        invalidate_cached();
        result.reset();
        return {Step::Fail, 0};
    }
    exec_ok = true;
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
    {
        std::lock_guard<std::mutex> lock(conn->m_mutex);
        // Connector/C is suspended mid-command and cannot give an error for
        // the abandoned request. Discard the session, retaining transaction
        // poison if control or DML was interrupted inside a transaction.
        conn->invalidate_session();
        conn->capture_error("async readiness wait", 0, nullptr);
        auto& D = MariaDbDriver::instance();
        if (conn->m_mysql) {
            const auto fd = D.mysql_get_socket(conn->m_mysql);
            if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
            if (stmt && !stmt_is_cached) D.mysql_stmt_close(stmt);
            conn->close_mysql();
        }
        stmt = nullptr;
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
    } catch (const std::exception&) {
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
    bool allowed;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        clear_error();
        allowed = op->transaction ? transaction_allowed(*op->transaction, false) : ensure_statement_session(false);
        if (allowed && !set_socket_nonblocking(true) && op->transaction) {
            capture_error("enable asynchronous transaction socket IO", 0, nullptr);
            allowed = false;
        }
    }
    if (allowed) op->run();
    else op->complete(false);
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

void MariaDBConnection::async_transaction(TransactionCommand command, ExecuteCallback cb) {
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
        try { ok = run_transaction(command); }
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
    op->transaction = command;
    op->sql = transaction_sql(command);
    op->done = [cb = std::move(cb)](std::shared_ptr<IDBResult> /*result*/, bool ok) {
        if (cb) cb(ok);
    };
    start_async_op(op);
}

void MariaDBConnection::async_begin_transaction(ExecuteCallback cb) {
    async_transaction(TransactionCommand::Begin, std::move(cb));
}

void MariaDBConnection::async_commit(ExecuteCallback cb) {
    async_transaction(TransactionCommand::Commit, std::move(cb));
}

void MariaDBConnection::async_rollback(ExecuteCallback cb) {
    async_transaction(TransactionCommand::Rollback, std::move(cb));
}

// ====================================================================
// MariaDBService
// ====================================================================

MariaDBService::MariaDBService(const pr::DBPoolConfig& config, pr::net::ReadinessWaiterFactory waiters)
    : waiters_(std::move(waiters)), m_connect_timeout_seconds(config.connection_timeout),
      m_read_timeout_seconds(config.read_timeout_seconds), m_write_timeout_seconds(config.write_timeout_seconds) {}

std::shared_ptr<IDBConnection> MariaDBService::create_connection(
    const std::string& host, const std::string& user, const std::string& password,
    const std::string& database, unsigned int port) {
    auto conn = std::make_shared<MariaDBConnection>(waiters_ ? waiters_() : nullptr,
        m_connect_timeout_seconds, m_read_timeout_seconds, m_write_timeout_seconds);
    conn->set_connection_params(host, user, password, database, port);
    return conn;
}

} // namespace mail_system
