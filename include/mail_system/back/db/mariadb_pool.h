#ifndef MAIL_SYSTEM_MARIADB_POOL_H
#define MAIL_SYSTEM_MARIADB_POOL_H

#include "mail_system/back/db/db_pool.h"
#include "framework/net/readiness_waiter.h"
#include <memory>

namespace mail_system {

// Driver factory without Connector/C SDK types in the composition root.
std::shared_ptr<DBService> make_mariadb_service(pr::net::ReadinessWaiterFactory waiters = {});
std::shared_ptr<DBService> make_mariadb_service(const pr::DBPoolConfig& config,
                                               pr::net::ReadinessWaiterFactory waiters);

// The SQL dialect alone cannot distinguish Connector/C from libmysqlclient.
// As with the factories, call only in builds with HAVE_MARIADB.
bool is_mariadb_connection(const IDBConnection& connection) noexcept;

// MariaDB 连接池工厂：复用引擎无关的 MySQLPool（它只依赖 IDBConnection/DBService），
// 只换 DBService 为 MariaDBService。`achieve=mariadb` 时由 server_base 调用。
class MariaDBPoolFactory : public DBPoolFactory {
public:
    ~MariaDBPoolFactory() override = default;

    std::shared_ptr<DBPool> create_pool(
        const DBPoolConfig& config,
        std::shared_ptr<DBService> db_service
    ) override;

    static MariaDBPoolFactory& get_instance();

private:
    MariaDBPoolFactory() = default;
    static std::unique_ptr<MariaDBPoolFactory> s_instance;
    static std::mutex s_mutex;

    MariaDBPoolFactory(const MariaDBPoolFactory&) = delete;
    MariaDBPoolFactory& operator=(const MariaDBPoolFactory&) = delete;
};

} // namespace mail_system

#endif // MAIL_SYSTEM_MARIADB_POOL_H
