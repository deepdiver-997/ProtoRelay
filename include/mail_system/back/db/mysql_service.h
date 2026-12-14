#ifndef MAIL_SYSTEM_MYSQL_SERVICE_H
#define MAIL_SYSTEM_MYSQL_SERVICE_H

#include "mail_system/back/db/db_service.h"
#include <mysql/mysql.h>
#include <mutex>
#include <optional>

namespace pr { struct DBPoolConfig; }

namespace mail_system {

// MySQL查询结果实现
class MySQLResult : public IDBResult {
public:
    explicit MySQLResult(MYSQL_RES* result);
    // 预填充数据的构造：用于 prepared statement 结果
    MySQLResult(std::vector<std::string> colNames,
                std::vector<std::vector<std::string>> rows,
                size_t rowCount, size_t colCount);
    ~MySQLResult() override;

    // IDBResult接口实现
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

// MySQL连接实现
class MySQLConnection : public IDBConnection {
public:
    enum class ParamType { String, Int };
    MySQLConnection();
    MySQLConnection(unsigned int read_timeout_seconds, unsigned int write_timeout_seconds);
    ~MySQLConnection() override;

    // 设置连接参数
    void set_connection_params(
        const std::string& host,
        const std::string& user,
        const std::string& password,
        const std::string& database,
        unsigned int port
    );

    // IDBConnection接口实现
    bool connect() override;
    void disconnect() override;
    Dialect dialect() const override { return Dialect::MySQL; }
    bool is_connected() const override;
    std::shared_ptr<IDBResult> query(const std::string& sql) override;
    std::shared_ptr<IDBResult> query(const std::string& sql, const std::vector<std::string>& params) override;
    bool execute(const std::string& sql) override;
    bool execute(const std::string& sql, const std::vector<std::string>& params) override;
    bool execute(const std::string& sql, const std::vector<std::string>& params, const std::vector<ParamType>& types);
    bool begin_transaction() override;
    bool commit() override;
    bool rollback() override;
    std::string get_last_error() const override;
    std::optional<pr::DBErrorSnapshot> last_error_snapshot() const override;
    std::string escape_string(const std::string& str) const override;

private:
    MYSQL* m_mysql;
    std::string m_host;
    std::string m_user;
    std::string m_password;
    std::string m_database;
    unsigned int m_port;
    const unsigned int m_read_timeout_seconds;
    const unsigned int m_write_timeout_seconds;
    bool m_connected;
    mutable std::mutex m_mutex;
    std::optional<pr::DBErrorSnapshot> m_last_error_snapshot;

    void init_mysql();
    bool apply_io_timeouts();
    bool connect_locked();
    void capture_error(unsigned int native_code, const char* sqlstate);
    void capture_connection_error();
    void capture_statement_error(MYSQL_STMT* stmt);
};

// MySQL服务实现
class MySQLService : public DBService {
public:
    MySQLService();
    explicit MySQLService(const pr::DBPoolConfig& config);
    ~MySQLService() override;

    // DBService接口实现
    std::shared_ptr<IDBConnection> create_connection(
        const std::string& host,
        const std::string& user,
        const std::string& password,
        const std::string& database,
        unsigned int port
    ) override;

    std::string get_service_name() const override;

    // Dedicated DB workers must call this before touching a MySQL handle
    // created on another thread. On failure, do not use the pool on that worker.
    // A successful initialization is paired with cleanup on thread exit.
    static bool prepare_worker_thread() noexcept;

    // 获取单例实例
    static MySQLService& get_instance();

private:
    const unsigned int m_read_timeout_seconds = 0;
    const unsigned int m_write_timeout_seconds = 0;
    static std::unique_ptr<MySQLService> s_instance;
    static std::mutex s_mutex;

    // 禁止复制和赋值
    MySQLService(const MySQLService&) = delete;
    MySQLService& operator=(const MySQLService&) = delete;
};

} // namespace mail_system

#endif // MAIL_SYSTEM_MYSQL_SERVICE_H