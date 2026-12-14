#include "mail_system/back/db/mysql_service.h"
#include "mail_system/back/common/logger.h"
#include "framework/db/db_pool_config.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>

namespace mail_system {

namespace {
// Count selected native calls, not packets, driver-internal retries, or pool leases.
// Process-wide so early eviction and reconnects don't lose any counts.
enum class MySqlOp : std::size_t {
    connect_attempts, connected, text_query, text_execute, begin, commit, rollback,
    prepare, prepared_query, prepared_execute, select_db, count
};
constexpr std::array<const char*, static_cast<std::size_t>(MySqlOp::count)> kMySqlOps{
    "connect_attempts", "connected", "text_query", "text_execute", "begin", "commit", "rollback",
    "prepare", "prepared_query", "prepared_execute", "select_db"
};
std::array<std::atomic<std::uint64_t>, kMySqlOps.size()> mysql_ops{};

void report_mysql_ops() {
    std::fputs("MYSQL_NATIVE_OPS_V1", stderr);
    for (std::size_t i = 0; i < kMySqlOps.size(); ++i)
        std::fprintf(stderr, " %s=%llu", kMySqlOps[i],
                     static_cast<unsigned long long>(mysql_ops[i].load(std::memory_order_relaxed)));
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

bool mysql_ops_enabled() {
    static const bool enabled = [] {
        const auto* value = std::getenv("PROTORELAY_MYSQL_NATIVE_OPS");
        return value && std::strcmp(value, "1") == 0 && std::atexit(report_mysql_ops) == 0;
    }();
    return enabled;
}

void count_mysql_op(MySqlOp op) {
    mysql_ops[static_cast<std::size_t>(op)].fetch_add(1, std::memory_order_relaxed);
}

template <class Call, class... Args>
auto mysql_call(MySqlOp op, Call call, Args... args) {
    if (mysql_ops_enabled()) count_mysql_op(op);
    return call(args...);
}

template <class... Args>
MYSQL* observed_connect(Args... args) {
    auto* result = mysql_call(MySqlOp::connect_attempts, mysql_real_connect, args...);
    if (result && mysql_ops_enabled()) count_mysql_op(MySqlOp::connected);
    return result;
}

int observed_text(MYSQL* mysql, const std::string& sql, MySqlOp op) {
    if (mysql_ops_enabled()) {
        if (op == MySqlOp::text_execute) {
            if (sql == "START TRANSACTION") op = MySqlOp::begin;
            else if (sql == "COMMIT") op = MySqlOp::commit;
            else if (sql == "ROLLBACK") op = MySqlOp::rollback;
        }
        count_mysql_op(op);
    }
    return mysql_query(mysql, sql.c_str());
}
} // namespace

// 连接级致命错误码（errmsg.h 的 CR_*，两套客户端库同名同值，用字面值避免头文件纠缠）：
// 命中即把 m_connected 置 false，池 checkout 的本地标志检查就能直接换新连接——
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

// 静态成员初始化
std::unique_ptr<MySQLService> MySQLService::s_instance = nullptr;
std::mutex MySQLService::s_mutex;

// MySQLResult实现

MySQLResult::MySQLResult(MYSQL_RES* result)
    : m_result(result), m_rowCount(0), m_columnCount(0) {
    if (m_result) {
        load_result_data();
        mysql_free_result(m_result);
        m_result = nullptr;
    }
}

MySQLResult::MySQLResult(std::vector<std::string> colNames,
                         std::vector<std::vector<std::string>> rows,
                         size_t rowCount, size_t colCount)
    : m_result(nullptr)
    , m_columnNames(std::move(colNames))
    , m_rows(std::move(rows))
    , m_rowCount(rowCount)
    , m_columnCount(colCount) {}

MySQLResult::~MySQLResult() {
    // m_result is already freed in constructor (if was non-null)
    // keeping this check as safety net, but should be nullptr by now
    if (m_result) {
        mysql_free_result(m_result);
        m_result = nullptr;
    }
}

void MySQLResult::load_result_data() {
    m_rowCount = mysql_num_rows(m_result);
    m_columnCount = mysql_num_fields(m_result);

    // 获取列名
    MYSQL_FIELD* fields = mysql_fetch_fields(m_result);
    for (size_t i = 0; i < m_columnCount; ++i) {
        m_columnNames.push_back(fields[i].name);
    }

    // 获取所有行数据
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(m_result))) {
        std::vector<std::string> rowData;
        unsigned long* lengths = mysql_fetch_lengths(m_result);
        for (size_t i = 0; i < m_columnCount; ++i) {
            if (row[i]) {
                rowData.push_back(std::string(row[i], lengths[i]));
            } else {
                rowData.push_back("");
            }
        }
        m_rows.push_back(rowData);
    }
}

size_t MySQLResult::get_row_count() const {
    return m_rowCount;
}

size_t MySQLResult::get_column_count() const {
    return m_columnCount;
}

std::vector<std::string> MySQLResult::get_column_names() const {
    return m_columnNames;
}

std::map<std::string, std::string> MySQLResult::get_row(size_t row_index) const {
    std::map<std::string, std::string> rowMap;
    if (row_index < m_rowCount) {
        for (size_t i = 0; i < m_columnCount; ++i) {
            rowMap[m_columnNames[i]] = m_rows[row_index][i];
        }
    }
    return rowMap;
}

std::vector<std::map<std::string, std::string>> MySQLResult::get_all_rows() const {
    std::vector<std::map<std::string, std::string>> allRows;
    for (size_t i = 0; i < m_rowCount; ++i) {
        allRows.push_back(get_row(i));
    }
    return allRows;
}

std::string MySQLResult::get_value(size_t row_index, const std::string& column_name) const {
    if (row_index >= m_rowCount) {
        return "";
    }

    for (size_t i = 0; i < m_columnCount; ++i) {
        if (m_columnNames[i] == column_name) {
            return m_rows[row_index][i];
        }
    }
    return "";
}

// MySQLConnection实现

MySQLConnection::MySQLConnection() : MySQLConnection(0, 0) {}

MySQLConnection::MySQLConnection(unsigned int read_timeout_seconds, unsigned int write_timeout_seconds)
    : m_mysql(nullptr), m_port(3306), m_read_timeout_seconds(read_timeout_seconds),
      m_write_timeout_seconds(write_timeout_seconds), m_connected(false) {
    LOG_DATABASE_DEBUG("MySQLConnection constructor called");
    init_mysql();
}

MySQLConnection::~MySQLConnection() {
    disconnect();
}

void MySQLConnection::init_mysql() {
    LOG_DATABASE_DEBUG("MySQLConnection::init_mysql() called");
    m_mysql = mysql_init(nullptr);
    if (!m_mysql) {
        throw std::runtime_error("Failed to initialize MySQL connection");
    }

    // 设置自动重连
    // bool reconnect = true;
    // mysql_options(m_mysql, MYSQL_OPT_RECONNECT, &reconnect);

    // 设置连接超时
    int timeout = 5;
    mysql_options(m_mysql, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
}

bool MySQLConnection::apply_io_timeouts() {
    const auto apply = [this](enum mysql_option option, const char* name, unsigned int seconds) {
        if (seconds == 0 || mysql_options(m_mysql, option, &seconds) == 0) return true;
        capture_connection_error();
        LOG_DATABASE_ERROR("Failed to set {}: errno={} sqlstate={}",
                           name, mysql_errno(m_mysql), mysql_sqlstate(m_mysql));
        return false;
    };
    return apply(MYSQL_OPT_READ_TIMEOUT, "MYSQL_OPT_READ_TIMEOUT", m_read_timeout_seconds) &&
           apply(MYSQL_OPT_WRITE_TIMEOUT, "MYSQL_OPT_WRITE_TIMEOUT", m_write_timeout_seconds);
}

void MySQLConnection::set_connection_params(
    const std::string& host,
    const std::string& user,
    const std::string& password,
    const std::string& database,
    unsigned int port
) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_last_error_snapshot.reset();
    m_host = host;
    m_user = user;
    m_password = password;
    m_database = database;
    m_port = port;
}

void MySQLConnection::capture_error(unsigned int native_code, const char* sqlstate) {
    if (native_code != 0) {
        m_last_error_snapshot = pr::DBErrorSnapshot{
            pr::DBErrorBackend::mysql, native_code, sqlstate ? sqlstate : ""};
    }
}

void MySQLConnection::capture_connection_error() {
    capture_error(mysql_errno(m_mysql), mysql_sqlstate(m_mysql));
}

void MySQLConnection::capture_statement_error(MYSQL_STMT* stmt) {
    // Statement diagnostics belong to the stmt and must be copied before its guard closes it.
    capture_error(mysql_stmt_errno(stmt), mysql_stmt_sqlstate(stmt));
}

bool MySQLConnection::connect() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_last_error_snapshot.reset();
    return connect_locked();
}

bool MySQLConnection::connect_locked() {
    if (m_connected) {
        LOG_DATABASE_DEBUG("Already connected to {}:{}", m_host, m_port);
        return true;
    }

    if (!m_mysql) {
        LOG_DATABASE_DEBUG("MySQL not initialized, calling init_mysql()");
        init_mysql();
    }
    if (!apply_io_timeouts()) return false;

    LOG_DATABASE_DEBUG("Attempting to connect to MySQL server: Host={}, Port={}, User={}, Database={}",
                      m_host, m_port, m_user, m_database);

    // 首先尝试连接到指定数据库
    if (observed_connect(
            m_mysql,
            m_host.c_str(),
            m_user.c_str(),
            m_password.c_str(),
            m_database.c_str(),
            m_port,
            nullptr,
            0
        ) != nullptr) {
        m_connected = true;
        mysql_set_character_set(m_mysql, "utf8mb4");
        LOG_DATABASE_DEBUG("Successfully connected to MySQL server and database");
        return true;
    }

    // 如果连接失败，先复制诊断信息（重试会关闭这个句柄）
    capture_connection_error();
    unsigned int mysql_err = mysql_errno(m_mysql);
    const char* mysql_error_str = mysql_error(m_mysql);
    LOG_DATABASE_ERROR("MySQL connection error (with database): {} (errno: {})", mysql_error_str, mysql_err);

    // 如果错误是"Unknown database" (errno 1049)，尝试不指定数据库连接
    if (mysql_err == 1049 || mysql_err == 2002) {
        LOG_DATABASE_WARN("Database does not exist or connection failed, trying without specifying database");

        // 重新初始化 MySQL 连接
        if (m_mysql) {
            mysql_close(m_mysql);
            m_mysql = nullptr;
        }
        init_mysql();
        if (!apply_io_timeouts()) return false;

        // 不指定数据库连接
        if (observed_connect(
                m_mysql,
                m_host.c_str(),
                m_user.c_str(),
                m_password.c_str(),
                nullptr,  // 不指定数据库
                m_port,
                nullptr,
                0
            ) != nullptr) {
            m_connected = true;
            mysql_set_character_set(m_mysql, "utf8mb4");
            m_last_error_snapshot.reset();
            LOG_DATABASE_DEBUG("Successfully connected to MySQL server (without database)");
            return true;
        }
        capture_connection_error();
    }

    LOG_DATABASE_ERROR("MySQL connection error (final attempt): {} (errno: {})",
                      mysql_error(m_mysql), mysql_errno(m_mysql));
    return false;
}

void MySQLConnection::disconnect() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_last_error_snapshot.reset();

    if (m_mysql) {
        mysql_close(m_mysql);
        m_mysql = nullptr;
    }
    m_connected = false;
}

bool MySQLConnection::is_connected() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_connected && m_mysql;
}

std::shared_ptr<IDBResult> MySQLConnection::query(const std::string& sql) {
    LOG_DB_QUERY_DEBUG("MySQLConnection::query() called");
    LOG_DB_QUERY_DEBUG("SQL: {}", sql);

    std::lock_guard<std::mutex> lock(m_mutex);
    m_last_error_snapshot.reset();

    if (!m_connected || !m_mysql) {
        LOG_DB_QUERY_DEBUG("Not connected, calling connect()...");
        if (!connect_locked()) {
            LOG_DB_QUERY_ERROR("Failed to connect");
            return nullptr;
        }
    } else {
        LOG_DB_QUERY_DEBUG("Already connected");
    }

    LOG_DB_QUERY_DEBUG("Executing mysql_query()...");
    if (observed_text(m_mysql, sql, MySqlOp::text_query) != 0) {
        const auto err = mysql_errno(m_mysql);
        if (err == 1046 && !m_database.empty()) {
            LOG_DB_QUERY_WARN("No database selected, trying USE {} and retry query", m_database);
            if (mysql_call(MySqlOp::select_db, mysql_select_db, m_mysql, m_database.c_str()) == 0 &&
                observed_text(m_mysql, sql, MySqlOp::text_query) == 0) {
                LOG_DB_QUERY_DEBUG("Retry query succeeded after selecting database {}", m_database);
            } else {
                capture_connection_error();
                LOG_DB_QUERY_ERROR("MySQL query error: {} (errno: {})",
                                   mysql_error(m_mysql), mysql_errno(m_mysql));
                if (is_connection_fatal(mysql_errno(m_mysql))) m_connected = false;
                return nullptr;
            }
        } else {
            capture_connection_error();
            LOG_DB_QUERY_ERROR("MySQL query error: {} (errno: {})",
                               mysql_error(m_mysql), mysql_errno(m_mysql));
            if (is_connection_fatal(err)) m_connected = false;
            return nullptr;
        }
    }

    LOG_DB_QUERY_DEBUG("Query executed successfully, storing result...");
    MYSQL_RES* result = mysql_store_result(m_mysql);
    if (!result) {
        if (mysql_field_count(m_mysql) == 0) {
            // 没有结果集的查询（如INSERT, UPDATE, DELETE）
            LOG_DB_QUERY_DEBUG("No result set (INSERT, UPDATE, DELETE, etc.)");
            return nullptr;
        } else {
            // 查询出错
            capture_connection_error();
            LOG_DB_QUERY_ERROR("MySQL store result error: {}", mysql_error(m_mysql));
            return nullptr;
        }
    }

    LOG_DB_QUERY_DEBUG("Returning result");
    return std::make_shared<MySQLResult>(result);
}

std::shared_ptr<IDBResult> MySQLConnection::query(const std::string& sql, const std::vector<std::string>& params) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_last_error_snapshot.reset();

    if ((!m_connected || !m_mysql) && !connect_locked()) {
        return nullptr;
    }

    // 准备语句
    MYSQL_STMT* stmt = mysql_stmt_init(m_mysql);
    if (!stmt) {
        capture_connection_error();
        LOG_DB_QUERY_ERROR("MySQL stmt init failed: errno={} sqlstate={}", mysql_errno(m_mysql), mysql_sqlstate(m_mysql));
        return nullptr;
    }

    // 清理资源的RAII包装
    struct StmtGuard {
        MYSQL_STMT* s;
        ~StmtGuard() { if (s) mysql_stmt_close(s); }
    } guard{stmt};

    if (mysql_call(MySqlOp::prepare, mysql_stmt_prepare, stmt, sql.c_str(), sql.length()) != 0) {
        capture_statement_error(stmt);
        LOG_DB_QUERY_ERROR("MySQL stmt prepare failed: errno={} sqlstate={}", mysql_stmt_errno(stmt), mysql_stmt_sqlstate(stmt));
        if (is_connection_fatal(mysql_errno(m_mysql))) m_connected = false;
        return nullptr;
    }

    // libmysql reads one binding per placeholder, not per supplied value.
    const auto param_count = params.size();
    const auto expected_count = mysql_stmt_param_count(stmt);
    if (param_count != expected_count) {
        LOG_DB_QUERY_ERROR("MySQL stmt parameter count mismatch: expected {}, received {}", expected_count, param_count);
        return nullptr;
    }
    std::vector<MYSQL_BIND> binds;
    std::vector<unsigned long> lengths;
    std::vector<char> nulls;
    std::vector<std::string> param_copies;

    if (param_count > 0) {
        binds.resize(param_count);
        lengths.resize(param_count);
        nulls.resize(param_count, 0);
        param_copies = params;  // 复制一份，确保执行期间缓冲区有效

        for (size_t i = 0; i < param_count; ++i) {
            binds[i].buffer_type = MYSQL_TYPE_STRING;
            binds[i].buffer = (void*)param_copies[i].c_str();
            binds[i].buffer_length = param_copies[i].length();
            binds[i].length = &lengths[i];
            lengths[i] = param_copies[i].length();
            binds[i].is_null = (bool*)&nulls[i];
        }

        if (mysql_stmt_bind_param(stmt, binds.data()) != 0) {
            capture_statement_error(stmt);
            LOG_DB_QUERY_ERROR("MySQL stmt bind param failed: errno={} sqlstate={}", mysql_stmt_errno(stmt), mysql_stmt_sqlstate(stmt));
            return nullptr;
        }
    }

    // 执行语句
    {
        // STMT_ATTR_UPDATE_MAX_LENGTH：store_result 预计算 max_length，
        // 缓冲按真实上限一次分配，正常路径不再进截断重取分支
        char update_max_length = 1;
        mysql_stmt_attr_set(stmt, STMT_ATTR_UPDATE_MAX_LENGTH, &update_max_length);
    }
    if (mysql_call(MySqlOp::prepared_query, mysql_stmt_execute, stmt) != 0) {
        capture_statement_error(stmt);
        LOG_DB_QUERY_ERROR("MySQL stmt execute failed: errno={} sqlstate={}", mysql_stmt_errno(stmt), mysql_stmt_sqlstate(stmt));
        if (is_connection_fatal(mysql_errno(m_mysql))) m_connected = false;
        return nullptr;
    }

    // 获取结果元数据（列名/类型）并拉取数据行
    {
        MYSQL_RES* meta = mysql_stmt_result_metadata(stmt);
        if (!meta) {
            if (mysql_stmt_field_count(stmt) == 0) {
                return nullptr;  // 没有结果集
            }
            capture_statement_error(stmt);
            LOG_DB_QUERY_ERROR("MySQL stmt result metadata failed: errno={} sqlstate={}", mysql_stmt_errno(stmt), mysql_stmt_sqlstate(stmt));
            return nullptr;
        }

        // 收集列名
        size_t num_fields = mysql_num_fields(meta);
        std::vector<std::string> colNames;
        MYSQL_FIELD* fields = mysql_fetch_fields(meta);
        for (size_t i = 0; i < num_fields; ++i) {
            colNames.push_back(fields[i].name);
        }

        // 存储结果并获取行数
        if (mysql_stmt_store_result(stmt) != 0) {
            capture_statement_error(stmt);
            LOG_DB_QUERY_ERROR("MySQL stmt store result failed: errno={} sqlstate={}", mysql_stmt_errno(stmt), mysql_stmt_sqlstate(stmt));
            if (is_connection_fatal(mysql_errno(m_mysql))) m_connected = false;
            mysql_free_result(meta);
            return nullptr;
        }

        // 逐行拉取数据
        std::vector<std::vector<std::string>> rows;

        // 为每列绑定缓冲区
        std::vector<MYSQL_BIND> result_binds(num_fields);
        std::vector<std::vector<char>> buffers(num_fields);
        std::vector<unsigned long> result_lengths(num_fields);
        std::vector<char> result_nulls(num_fields);

        for (size_t i = 0; i < num_fields; ++i) {
            buffers[i].resize(fields[i].max_length > 0 ? fields[i].max_length : 256);
            std::memset(&result_binds[i], 0, sizeof(MYSQL_BIND));
            result_binds[i].buffer_type = MYSQL_TYPE_STRING;
            result_binds[i].buffer = buffers[i].data();
            result_binds[i].buffer_length = buffers[i].size();
            result_binds[i].length = &result_lengths[i];
            result_binds[i].is_null = (bool*)&result_nulls[i];
        }

        if (mysql_stmt_bind_result(stmt, result_binds.data()) != 0) {
            capture_statement_error(stmt);
            LOG_DB_QUERY_ERROR("MySQL stmt bind result failed: errno={} sqlstate={}", mysql_stmt_errno(stmt), mysql_stmt_sqlstate(stmt));
            mysql_free_result(meta);
            return nullptr;
        }

        int fetch_rc;
        // MYSQL_DATA_TRUNCATED(101) = 行可用、部分列超出绑定缓冲 → 循环体内按
        // result_lengths 扩缓冲重取该列。若不接受该返回值，任何一列超缓冲
        // （如 >256 字节的 subject）都会中止整个结果集 → 查询整体失败。
        // 事故：2026-09-05 test3 收件箱 285 字节主题行导致 IMAP UID SEARCH
        // 全体失败（NO Server error），客户端表现即"账号连不上"。
        while ((fetch_rc = mysql_stmt_fetch(stmt)) == 0 || fetch_rc == MYSQL_DATA_TRUNCATED) {
            std::vector<std::string> row_data(num_fields);
            for (size_t i = 0; i < num_fields; ++i) {
                if (result_nulls[i]) {
                    row_data[i] = "";
                } else {
                    // 如果数据被截断，扩展缓冲区重试
                    if (result_lengths[i] > buffers[i].size()) {
                        buffers[i].resize(result_lengths[i]);
                        result_binds[i].buffer = buffers[i].data();
                        result_binds[i].buffer_length = buffers[i].size();
                        // 关键：mysql_stmt_bind_result 会把 bind 数组"拷贝"进 stmt
                        // 内部，434 行 resize 释放旧缓冲后，stmt 内部仍指向已释放的
                        // 256 字节旧块 —— 必须整体重绑同步内部副本，否则下一行
                        // mysql_stmt_fetch 照旧把数据 memcpy 进悬垂指针 =
                        // heap-use-after-free（线上 tcache 崩溃根因，ASan 报告
                        // WRITE of size 256；mysql_stmt_fetch_column 只救当前行
                        // 当前列，救不了后续行）。
                        mysql_stmt_bind_result(stmt, result_binds.data());
                        if (mysql_stmt_fetch_column(stmt, &result_binds[i], i, 0) != 0) {
                            capture_statement_error(stmt);
                            // fetch_column 失败若被吞掉，row_data 会拿到
                            // "截断旧数据 + NUL 填充"的假值，必须报错
                            LOG_DB_QUERY_ERROR(
                                "MySQL stmt_fetch_column failed: col={} errno={} sqlstate={}",
                                i, mysql_stmt_errno(stmt), mysql_stmt_sqlstate(stmt));
                            mysql_free_result(meta);
                            return nullptr;
                        }
                    }
                    row_data[i] = std::string(buffers[i].data(), result_lengths[i]);
                }
            }
            rows.push_back(std::move(row_data));
        }

        if (fetch_rc != MYSQL_NO_DATA) {
            capture_statement_error(stmt);
            LOG_DB_QUERY_ERROR("MySQL stmt fetch failed: rc={} errno={} sqlstate={}",
                               fetch_rc, mysql_stmt_errno(stmt), mysql_stmt_sqlstate(stmt));
            mysql_free_result(meta);
            return nullptr;
        }

        mysql_free_result(meta);
        return std::make_shared<MySQLResult>(
            std::move(colNames), std::move(rows), rows.size(), num_fields);
    }
}

bool MySQLConnection::execute(const std::string& sql) {
    LOG_DB_QUERY_DEBUG("MySQLConnection::execute() called");
    LOG_DB_QUERY_DEBUG("SQL length: {}", sql.length());
    LOG_DB_QUERY_DEBUG("Acquiring mutex lock...");

    std::lock_guard<std::mutex> lock(m_mutex);
    m_last_error_snapshot.reset();

    LOG_DB_QUERY_DEBUG("Mutex lock acquired");

    if (!m_connected || !m_mysql) {
        LOG_DB_QUERY_DEBUG("Not connected, calling connect()...");
        if (!connect_locked()) {
            LOG_DB_QUERY_ERROR("Failed to connect");
            return false;
        }
    } else {
        LOG_DB_QUERY_DEBUG("Already connected");
    }

    LOG_DB_QUERY_DEBUG("Executing mysql_query()...");
    if (observed_text(m_mysql, sql, MySqlOp::text_execute) != 0) {
        const auto err = mysql_errno(m_mysql);
        if (err == 1046 && !m_database.empty()) {
            LOG_DB_QUERY_WARN("No database selected, trying USE {} and retry execute", m_database);
            if (mysql_call(MySqlOp::select_db, mysql_select_db, m_mysql, m_database.c_str()) == 0 &&
                observed_text(m_mysql, sql, MySqlOp::text_execute) == 0) {
                LOG_DB_QUERY_DEBUG("Retry execute succeeded after selecting database {}", m_database);
                return true;
            }
        }
        capture_connection_error();
        LOG_DB_QUERY_ERROR("MySQL execute error: {} (errno: {})",
                         mysql_error(m_mysql), mysql_errno(m_mysql));
        if (is_connection_fatal(mysql_errno(m_mysql))) m_connected = false;
        return false;
    }

    LOG_DB_QUERY_DEBUG("Query executed successfully");
    return true;
}

bool MySQLConnection::execute(const std::string& sql, const std::vector<std::string>& params) {
    std::vector<ParamType> types(params.size(), ParamType::String);
    return execute(sql, params, types);
}

bool MySQLConnection::execute(const std::string& sql, const std::vector<std::string>& params, const std::vector<ParamType>& types) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_last_error_snapshot.reset();

    if ((!m_connected || !m_mysql) && !connect_locked()) {
        return false;
    }

    // 准备语句
    MYSQL_STMT* stmt = mysql_stmt_init(m_mysql);
    if (!stmt) {
        capture_connection_error();
        LOG_DB_QUERY_ERROR("MySQL stmt init failed: errno={} sqlstate={}", mysql_errno(m_mysql), mysql_sqlstate(m_mysql));
        return false;
    }

    // 清理资源的RAII包装
    struct StmtGuard {
        MYSQL_STMT* s;
        ~StmtGuard() { if (s) mysql_stmt_close(s); }
    } guard{stmt};

    LOG_DB_QUERY_DEBUG("Preparing statement: SQL length={}", sql.size());
    if (mysql_call(MySqlOp::prepare, mysql_stmt_prepare, stmt, sql.c_str(), sql.length()) != 0) {
        capture_statement_error(stmt);
        LOG_DB_QUERY_ERROR("MySQL stmt prepare failed: errno={} sqlstate={}", mysql_stmt_errno(stmt), mysql_stmt_sqlstate(stmt));
        if (is_connection_fatal(mysql_errno(m_mysql))) m_connected = false;
        return false;
    }
    LOG_DB_QUERY_DEBUG("Statement prepared successfully");

    const auto param_count = params.size();
    const auto expected_count = mysql_stmt_param_count(stmt);
    if (param_count != expected_count) {
        LOG_DB_QUERY_ERROR("MySQL stmt parameter count mismatch: expected {}, received {}", expected_count, param_count);
        return false;
    }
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
        param_copies = params;  // 复制一份，确保执行期间缓冲区有效

        // Prepared values can include credentials, message data and receipt keys.
        LOG_DB_QUERY_DEBUG("Binding {} parameters", param_count);
        for (size_t i = 0; i < param_count; ++i) {
            ParamType type = (i < types.size()) ? types[i] : ParamType::String;
            if (type == ParamType::Int) {
                int_values[i] = std::stoi(params[i]);
                binds[i].buffer_type = MYSQL_TYPE_LONG;
                binds[i].buffer = &int_values[i];
                binds[i].buffer_length = sizeof(int_values[i]);
                binds[i].length = nullptr; // not needed for fixed-size
            } else {
                binds[i].buffer_type = MYSQL_TYPE_STRING;
                binds[i].buffer = (void*)param_copies[i].c_str();
                binds[i].buffer_length = param_copies[i].length();
                binds[i].length = &lengths[i];
                lengths[i] = param_copies[i].length();
            }
            binds[i].is_null = (bool*)&nulls[i];
        }

        if (mysql_stmt_bind_param(stmt, binds.data()) != 0) {
            capture_statement_error(stmt);
            LOG_DB_QUERY_ERROR("MySQL stmt bind param failed: errno={} sqlstate={}", mysql_stmt_errno(stmt), mysql_stmt_sqlstate(stmt));
            return false;
        }
    }

    // 执行语句
    {
        // STMT_ATTR_UPDATE_MAX_LENGTH：store_result 预计算 max_length，
        // 缓冲按真实上限一次分配，正常路径不再进截断重取分支
        char update_max_length = 1;
        mysql_stmt_attr_set(stmt, STMT_ATTR_UPDATE_MAX_LENGTH, &update_max_length);
    }
    if (mysql_call(MySqlOp::prepared_execute, mysql_stmt_execute, stmt) != 0) {
        capture_statement_error(stmt);
        LOG_DB_QUERY_ERROR("MySQL stmt execute failed: errno={} sqlstate={}", mysql_stmt_errno(stmt), mysql_stmt_sqlstate(stmt));
        if (is_connection_fatal(mysql_errno(m_mysql))) m_connected = false;
        return false;
    }

    // 检查受影响的行数
    my_ulonglong affected_rows = mysql_stmt_affected_rows(stmt);
    LOG_DB_QUERY_DEBUG("MySQL stmt affected rows: {}", affected_rows);

    return true;
}

bool MySQLConnection::begin_transaction() {
    return execute("START TRANSACTION");
}

bool MySQLConnection::commit() {
    return execute("COMMIT");
}

bool MySQLConnection::rollback() {
    return execute("ROLLBACK");
}

std::string MySQLConnection::get_last_error() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    
    if (m_mysql) {
        return mysql_error(m_mysql);
    }
    return "MySQL connection not initialized";
}

std::optional<pr::DBErrorSnapshot> MySQLConnection::last_error_snapshot() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_last_error_snapshot;
}

std::string MySQLConnection::escape_string(const std::string& str) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    
    if (!m_mysql) {
        return str;
    }

    char* escaped = new char[str.length() * 2 + 1];
    mysql_real_escape_string(m_mysql, escaped, str.c_str(), str.length());
    std::string result(escaped);
    delete[] escaped;
    return result;
}

// MySQLService实现

MySQLService::MySQLService() = default;

MySQLService::MySQLService(const pr::DBPoolConfig& config)
    : m_read_timeout_seconds(config.read_timeout_seconds),
      m_write_timeout_seconds(config.write_timeout_seconds) {}

MySQLService::~MySQLService() = default;

std::shared_ptr<IDBConnection> MySQLService::create_connection(
    const std::string& host,
    const std::string& user,
    const std::string& password,
    const std::string& database,
    unsigned int port
) {
    LOG_DATABASE_DEBUG("MySQLService::create_connection() called.");
    auto connection = std::make_shared<MySQLConnection>(m_read_timeout_seconds, m_write_timeout_seconds);
    connection->set_connection_params(host, user, password, database, port);
    return connection;
}

std::string MySQLService::get_service_name() const {
    return "MySQL";
}

bool MySQLService::prepare_worker_thread() noexcept {
    struct ThreadContext {
        const bool ready = mysql_thread_init() == 0;
        ~ThreadContext() { if (ready) mysql_thread_end(); }
    };
    thread_local const ThreadContext context;
    return context.ready;
}

MySQLService& MySQLService::get_instance() {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_instance) {
        s_instance = std::unique_ptr<MySQLService>(new MySQLService());
    }
    return *s_instance;
}

} // namespace mail_system
