#undef NDEBUG
#include <cassert>

#include "mail_system/back/db/mysql_pool.h"

#include <memory>
#include <stdexcept>
#include <utility>

namespace {

using namespace mail_system;

enum class RebuildFailure { none, connect_false, connect_throw, factory_null, factory_throw };

// Exercise MySQLPool's public lease API without SQLite or a network server.
class RebuildConnection final : public IDBConnection {
public:
    explicit RebuildConnection(RebuildFailure failure) : failure_(failure) {}

    Dialect dialect() const override { return Dialect::MySQL; }
    bool connect() override {
        if (failure_ == RebuildFailure::connect_throw) throw std::runtime_error("injected connect failure");
        return connected_ = failure_ != RebuildFailure::connect_false;
    }
    void disconnect() override { connected_ = false; }
    bool is_connected() const override { return connected_; }
    std::shared_ptr<IDBResult> query(const std::string&) override { return {}; }
    std::shared_ptr<IDBResult> query(const std::string&, const std::vector<std::string>&) override { return {}; }
    bool execute(const std::string&) override { return false; }
    bool execute(const std::string&, const std::vector<std::string>&) override { return false; }
    bool begin_transaction() override { return false; }
    bool commit() override { return false; }
    bool rollback() override { return false; }
    std::string get_last_error() const override { return "injected connect failure"; }
    std::string escape_string(const std::string& value) const override { return value; }

private:
    const RebuildFailure failure_;
    bool connected_ = false;
};

class RebuildService final : public DBService {
public:
    std::shared_ptr<IDBConnection> create_connection(const std::string&, const std::string&, const std::string&,
                                                     const std::string&, unsigned int) override {
        const auto failure = std::exchange(next, RebuildFailure::none);
        if (failure == RebuildFailure::factory_throw) throw std::runtime_error("injected factory failure");
        if (failure == RebuildFailure::factory_null) return {};
        return std::make_shared<RebuildConnection>(failure);
    }

    std::string get_service_name() const override { return "test-pool-rebuild"; }

    RebuildFailure next = RebuildFailure::none;
};

void test_failed_rebuild_reclaims_slot() {
    DBPoolConfig config;
    config.max_pool_size = config.initial_pool_size = 1;
    config.connection_timeout = 0;
    auto service = std::make_shared<RebuildService>();
    MySQLPool pool(config, service);
    for (const auto failure : {RebuildFailure::connect_false, RebuildFailure::connect_throw,
                               RebuildFailure::factory_null, RebuildFailure::factory_throw}) {
        {
            const auto lease = pool.acquire_connection();
            assert(lease->is_valid());
            assert(pool.get_pool_size() == 1 && pool.get_available_connections() == 0);
            assert(!pool.acquire_connection()->is_valid()); // Cannot expand past max.
            lease->operator->()->disconnect();
        }

        // Fail once when replacing the dead lease and once when expanding
        // into the emptied slot. Neither attempt may strand the capacity.
        for (int attempt = 0; attempt < 2; ++attempt) {
            service->next = failure;
            assert(!pool.acquire_connection()->is_valid());
            assert(pool.get_pool_size() == 0 && pool.get_available_connections() == 0);
        }
        assert(pool.acquire_connection()->is_valid());
        assert(pool.get_pool_size() == 1 && pool.get_available_connections() == 1);
    }
}

} // namespace

int main() {
    test_failed_rebuild_reclaims_slot();
}
