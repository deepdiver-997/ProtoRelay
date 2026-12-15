#ifndef MAIL_SYSTEM_MARIADB_SERVICE_H
#define MAIL_SYSTEM_MARIADB_SERVICE_H

#include "mail_system/back/db/db_service.h"
#include "framework/net/readiness_waiter.h"
#include <mariadb/mysql.h>   // libmariadb（MariaDB Connector/C）类型与常量
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace pr { struct DBPoolConfig; }

namespace mail_system {

// ====================================================================
// MariaDbDriver —— 运行时 dlopen 加载 libmariadb + dlsym 绑定层
// ====================================================================
// 为什么 dlopen 而不是直接链接：libmysqlclient 与 libmariadb 都导出 mysql_*
// 符号，同一二进制同时链接会符号互渗（都解析到先链接的库）。dlopen 用
// RTLD_LOCAL 保持 libmariadb 内部符号局部，两个引擎真共存；MariaDBConnection
// 全部经这里 dlsym 出来的函数指针调用，保证同一连接始终用 libmariadb 的实现。
// 函数指针类型与 <mariadb/mysql.h> 声明逐字一致（ABI 必须精确）。
class MariaDbDriver {
public:
    static MariaDbDriver& instance();

    bool ensure_loaded();                       // 首次调用时 dlopen + dlsym
    bool loaded() const { return loaded_; }
    const std::string& error() const { return error_; }

    // ---- 连接生命周期 ----
    MYSQL* (*mysql_init)(MYSQL*) = nullptr;
    int (*mysql_options)(MYSQL*, enum mysql_option, const void*) = nullptr;
    MYSQL* (*mysql_real_connect)(MYSQL*, const char*, const char*, const char*,
                                 const char*, unsigned int, const char*, unsigned long) = nullptr;
    int (*mysql_set_character_set)(MYSQL*, const char*) = nullptr;
    void (*mysql_close)(MYSQL*) = nullptr;
    int (*mysql_ping)(MYSQL*) = nullptr;

    // ---- 文本协议查询 ----
    int (*mysql_query)(MYSQL*, const char*) = nullptr;
    int (*mysql_select_db)(MYSQL*, const char*) = nullptr;
    MYSQL_RES* (*mysql_store_result)(MYSQL*) = nullptr;
    unsigned int (*mysql_field_count)(MYSQL*) = nullptr;

    // ---- 结果读取 ----
    unsigned int (*mysql_num_fields)(MYSQL_RES*) = nullptr;
    MYSQL_FIELD* (*mysql_fetch_fields)(MYSQL_RES*) = nullptr;
    MYSQL_ROW (*mysql_fetch_row)(MYSQL_RES*) = nullptr;
    unsigned long* (*mysql_fetch_lengths)(MYSQL_RES*) = nullptr;
    unsigned long long (*mysql_num_rows)(MYSQL_RES*) = nullptr;
    void (*mysql_free_result)(MYSQL_RES*) = nullptr;

    // ---- 错误 ----
    decltype(&::mysql_errno) mysql_errno = nullptr;
    decltype(&::mysql_sqlstate) mysql_sqlstate = nullptr;

    // ---- prepared statement ----
    MYSQL_STMT* (*mysql_stmt_init)(MYSQL*) = nullptr;
    int (*mysql_stmt_prepare)(MYSQL_STMT*, const char*, unsigned long) = nullptr;
    my_bool (*mysql_stmt_bind_param)(MYSQL_STMT*, MYSQL_BIND*) = nullptr;
    int (*mysql_stmt_execute)(MYSQL_STMT*) = nullptr;
    MYSQL_RES* (*mysql_stmt_result_metadata)(MYSQL_STMT*) = nullptr;
    unsigned int (*mysql_stmt_field_count)(MYSQL_STMT*) = nullptr;
    int (*mysql_stmt_store_result)(MYSQL_STMT*) = nullptr;
    // STMT_ATTR_UPDATE_MAX_LENGTH：store_result 预计算 max_length，
    // 结果缓冲一次到位，杜绝截断重取路径（09-06 UAF 根因）
    decltype(&::mysql_stmt_attr_set) mysql_stmt_attr_set = nullptr;
    my_bool (*mysql_stmt_bind_result)(MYSQL_STMT*, MYSQL_BIND*) = nullptr;
    int (*mysql_stmt_fetch)(MYSQL_STMT*) = nullptr;
    int (*mysql_stmt_fetch_column)(MYSQL_STMT*, MYSQL_BIND*, unsigned int, unsigned long) = nullptr;
    my_bool (*mysql_stmt_close)(MYSQL_STMT*) = nullptr;
    my_bool (*mysql_stmt_free_result)(MYSQL_STMT*) = nullptr;
    decltype(&::mysql_stmt_errno) mysql_stmt_errno = nullptr;
    decltype(&::mysql_stmt_sqlstate) mysql_stmt_sqlstate = nullptr;
    unsigned long long (*mysql_stmt_affected_rows)(MYSQL_STMT*) = nullptr;

    // ---- 工具 ----
    unsigned long (*mysql_real_escape_string)(MYSQL*, char*, const char*, unsigned long) = nullptr;

    // ---- 非阻塞 API（非阻塞状态机 + 可注入就绪等待） ----
    // libmariadb 对每个可能阻塞的调用提供 *_start / *_cont 对：
    //   *_start 首次发起；返回 0 = 已完成（*ret 存阻塞版返回值），
    //   非 0 = MYSQL_WAIT_READ/WRITE/EXCEPT/TIMEOUT 位掩码（等待 socket）。
    //   *_cont(stmt, 上次返回的 wait 掩码) 在 socket 就绪后续；返回语义同 *_start。
    // 全部可选符号：缺则 has_nonblocking()=false，async_* 回退同步执行。
    int (*mysql_stmt_prepare_start)(int*, MYSQL_STMT*, const char*, unsigned long) = nullptr;
    int (*mysql_stmt_prepare_cont)(int*, MYSQL_STMT*, int) = nullptr;
    int (*mysql_stmt_execute_start)(int*, MYSQL_STMT*) = nullptr;
    int (*mysql_stmt_execute_cont)(int*, MYSQL_STMT*, int) = nullptr;
    int (*mysql_stmt_store_result_start)(int*, MYSQL_STMT*) = nullptr;
    int (*mysql_stmt_store_result_cont)(int*, MYSQL_STMT*, int) = nullptr;
    int (*mysql_real_query_start)(int*, MYSQL*, const char*, unsigned long) = nullptr;
    int (*mysql_real_query_cont)(int*, MYSQL*, int) = nullptr;
    my_socket (*mysql_get_socket)(MYSQL*) = nullptr;
    unsigned int (*mysql_get_timeout_value_ms)(const MYSQL*) = nullptr;

    // 非阻塞路径是否可用（全部必需符号已绑定）
    bool has_nonblocking() const {
        return mysql_stmt_prepare_start && mysql_stmt_prepare_cont &&
               mysql_stmt_execute_start && mysql_stmt_execute_cont &&
               mysql_stmt_store_result_start && mysql_stmt_store_result_cont &&
               mysql_get_socket;
    }
    bool has_nonblocking_transaction() const {
        return mysql_real_query_start && mysql_real_query_cont && mysql_get_socket;
    }

private:
    MariaDbDriver() = default;
    void* handle_ = nullptr;
    bool loaded_ = false;
    std::string error_;

    template <typename T>
    bool sym(T* out, const char* name);          // 必需符号，失败即加载失败
    template <typename T>
    bool sym_optional(T* out, const char* name); // 可选符号，失败仅告警
};

// ====================================================================
// MariaDbResult —— 查询结果（镜像 MySQLResult，基于 libmariadb 的 MYSQL_RES）
// ====================================================================
class MariaDbResult : public IDBResult {
public:
    explicit MariaDbResult(MYSQL_RES* result);
    MariaDbResult(std::vector<std::string> colNames,
                  std::vector<std::vector<std::string>> rows,
                  size_t rowCount, size_t colCount);
    ~MariaDbResult() override;

    size_t get_row_count() const override;
    size_t get_column_count() const override;
    std::vector<std::string> get_column_names() const override;
    std::map<std::string, std::string> get_row(size_t row_index) const override;
    std::vector<std::map<std::string, std::string>> get_all_rows() const override;
    std::string get_value(size_t row_index, const std::string& column_name) const override;

private:
    MYSQL_RES* m_result;
    std::vector<std::string> m_columnNames;
    std::vector<std::vector<std::string>> m_rows;
    size_t m_rowCount;
    size_t m_columnCount;

    void load_result_data();
};

// ====================================================================
// MariaDBConnection —— IDBConnection 实现（同步 + 非阻塞 async 双路径）
// ====================================================================
// enable_shared_from_this：非阻塞 async 在注入的就绪等待器挂起期间持有
// shared_ptr 保活连接（池里释放/销毁也不会悬垂，续作回调安全）。连接始终由池的
// shared_ptr 拥有（MariaDBService::create_connection 用 make_shared）。
class MariaDBConnection : public IDBConnection,
                          public std::enable_shared_from_this<MariaDBConnection> {
public:
    enum class ParamType { String, Int };
    explicit MariaDBConnection(std::shared_ptr<pr::net::IReadinessWaiter> waiter = {});
    MariaDBConnection(std::shared_ptr<pr::net::IReadinessWaiter> waiter,
                      unsigned int connect_timeout_seconds, unsigned int read_timeout_seconds,
                      unsigned int write_timeout_seconds);
    ~MariaDBConnection() override;

    void set_connection_params(const std::string& host, const std::string& user,
                               const std::string& password, const std::string& database,
                               unsigned int port);

    bool connect() override;
    void disconnect() override;
    Dialect dialect() const override { return Dialect::MySQL; }
    bool is_connected() const override;
    std::shared_ptr<IDBResult> query(const std::string& sql) override;
    std::shared_ptr<IDBResult> query(const std::string& sql,
                                     const std::vector<std::string>& params) override;
    bool execute(const std::string& sql) override;
    bool execute(const std::string& sql, const std::vector<std::string>& params) override;
    bool execute(const std::string& sql, const std::vector<std::string>& params,
                 const std::vector<ParamType>& types);
    bool begin_transaction() override;
    bool commit() override;
    bool rollback() override;
    std::string get_last_error() const override;
    std::optional<pr::DBErrorSnapshot> last_error_snapshot() const override;
    std::string escape_string(const std::string& str) const override;

    // ---- 非阻塞 async（阶段 2 override） ----
    // The injected waiter selects asynchronous runtime IO or explicit blocking poll.
    // Missing Connector/C symbols still fall back to sync + inline completion.
    void async_query(const std::string& sql, QueryCallback cb) override;
    void async_query(const std::string& sql, const std::vector<std::string>& params,
                     QueryCallback cb) override;
    void async_execute(const std::string& sql, ExecuteCallback cb) override;
    void async_execute(const std::string& sql, const std::vector<std::string>& params,
                       ExecuteCallback cb) override;
    void async_begin_transaction(ExecuteCallback cb) override;
    void async_commit(ExecuteCallback cb) override;
    void async_rollback(ExecuteCallback cb) override;

    // 保活：mysql_ping（COM_PING），不跑查询、不碰 prepared stmt 状态。
    // 池 checkout 校验走它（替代 SELECT 1）——缓存 stmt 后 SELECT 1 不再干净。
    bool ping() override;

    // 异步 op 在飞标志（池归还 tripwire 用，见 db_pool.h）。
    bool async_in_flight() const override { return m_asyncInFlight.load(std::memory_order_acquire); }

private:
    std::shared_ptr<pr::net::IReadinessWaiter> m_readinessWaiter;
    MYSQL* m_mysql;
    std::string m_host;
    std::string m_user;
    std::string m_password;
    std::string m_database;
    unsigned int m_port;
    const unsigned int m_connect_timeout_seconds;
    const unsigned int m_read_timeout_seconds;
    const unsigned int m_write_timeout_seconds;
    bool m_connected;
    mutable std::mutex m_mutex;
    std::optional<pr::DBErrorSnapshot> m_last_error_snapshot;
    const char* m_last_error_operation = nullptr; // static label, not SQL or server message

    // Transaction API calls are tied to the physical session. Never resume a
    // lost or uncertain transaction on a fresh session; discard it first.
    enum class TransactionState { Idle, Active, NeedsRollback, Lost };
    enum class TransactionCommand { Begin, Commit, Rollback };
    TransactionState m_transaction = TransactionState::Idle;

    // 非阻塞 in-flight 守卫：连接被 FSM 链独占（ScopedConnection 持链），单飞行是
    // 结构性保证；此标志只做防御性检测（误用即记错）。
    std::atomic<bool> m_asyncInFlight{false};

    // ---- prepared stmt 缓存（Phase 3：省 prepare 往返，一趟变一趟） ----
    // 每连接 SQL→MYSQL_STMT*。首次 prepare 一次，后续 bind + execute 复用。
    // 复用靠每次用后 mysql_stmt_free_result（结果已全量消费，无需 mysql_stmt_reset
    // 那趟往返）。stmts 绑定连接，断连/失效时整体清空重建。
    // 访问约定：以下三个 helper 只在持 m_mutex 时调用（async step / disconnect 都持锁）。
    std::unordered_map<std::string, MYSQL_STMT*> m_stmtCache;
    static constexpr size_t kMaxCachedStmts = 128;   // 批量 IN 变长 SQL 会撑大缓存，超限整体清空

    MYSQL_STMT* lookup_stmt(const std::string& sql);     // 缓存命中（持锁调用）
    void store_stmt(const std::string& sql, MYSQL_STMT* stmt);  // 入缓存（持锁调用，超限清空）
    void clear_stmt_cache();                             // 关掉全部缓存 stmt（持锁调用）

    // Connection, diagnostics and transaction helpers require m_mutex.
    bool connect_locked();
    bool init_mysql();
    void close_mysql();
    bool ensure_statement_session(bool allow_connect);
    void clear_error();
    void capture_error(const char* operation, unsigned int native_code, const char* sqlstate);
    void capture_connection_error(const char* operation);
    void capture_statement_error(const char* operation, MYSQL_STMT* stmt);
    void invalidate_session();
    bool execute_text(const char* sql, const char* operation, bool retry_select_db);
    std::shared_ptr<IDBResult> read_stmt_rows(MYSQL_STMT* stmt);
    static const char* transaction_sql(TransactionCommand command);
    bool transaction_allowed(TransactionCommand command, bool allow_connect);
    void transaction_finished(TransactionCommand command, bool ok);
    bool run_transaction(TransactionCommand command);

    // 非阻塞状态机：op 结构体 + 驱动逻辑定义在 .cpp（不暴露到头文件）。
    struct AsyncStmtOp;
    bool claim_async_op();
    void start_async_op(const std::shared_ptr<AsyncStmtOp>& op);
    void async_transaction(TransactionCommand command, ExecuteCallback cb);

    // 异步窗口的 fd 模式开关（仅在异步 op 期间 O_NONBLOCK，结束恢复阻塞）：
    // TLS + 阻塞 fd 会让 *_start/*_cont 内部 SSL_read 直接阻塞（async 退化同步），
    // 而 TLS + 常驻非阻塞 fd 又会让同步 API 报 "TLS/SSL error"——两头都要顾。
    bool set_socket_nonblocking(bool on);
};

// ====================================================================
// MariaDBService —— DBService 工厂
// ====================================================================
class MariaDBService : public DBService {
public:
    explicit MariaDBService(pr::net::ReadinessWaiterFactory waiters = {})
        : waiters_(std::move(waiters)) {}
    // Opt in to Connector/C timeouts without changing existing service callers.
    explicit MariaDBService(const pr::DBPoolConfig& config,
                            pr::net::ReadinessWaiterFactory waiters = {});
    ~MariaDBService() override = default;

    std::shared_ptr<IDBConnection> create_connection(
        const std::string& host, const std::string& user, const std::string& password,
        const std::string& database, unsigned int port) override;

    std::string get_service_name() const override { return "mariadb"; }
private:
    pr::net::ReadinessWaiterFactory waiters_;
    const unsigned int m_connect_timeout_seconds = 5;
    const unsigned int m_read_timeout_seconds = 0;
    const unsigned int m_write_timeout_seconds = 0;
};

} // namespace mail_system

#endif // MAIL_SYSTEM_MARIADB_SERVICE_H
