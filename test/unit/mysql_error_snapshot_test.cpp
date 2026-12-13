#include "mail_system/back/db/mysql_service.h"

#undef NDEBUG
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <regex>
#include <string_view>

using mail_system::MySQLConnection;

namespace {

pr::DBErrorSnapshot expect_error(const pr::IDBConnection& connection, unsigned int code,
                                 std::string_view sqlstate) {
    const auto error = connection.last_error_snapshot();
    assert(error && error->backend == pr::DBErrorBackend::mysql);
    assert(error->native_code == code && error->sqlstate == sqlstate);
    return *error;
}

void check_loopback_diagnostics(MySQLConnection& connection) {
    assert(connection.begin_transaction());
    assert(!connection.query("SELECT pr_mysql_snapshot_missing_column"));
    const auto before_rollback = expect_error(connection, 1054, "42S22");
    assert(connection.rollback());
    assert(!connection.last_error_snapshot());
    assert(before_rollback.native_code == 1054 && before_rollback.sqlstate == "42S22");

    assert(!connection.execute("SELLECT 1"));
    expect_error(connection, 1064, "42000");
    assert(connection.query("SELECT 1"));
    assert(!connection.last_error_snapshot());

    assert(!connection.query("SELECT ? + pr_mysql_snapshot_missing_column", {"1"}));
    expect_error(connection, 1054, "42S22");
    // Parameter-count rejection has no MySQL error code; it must not inherit 1054.
    assert(!connection.query("SELECT ?, ?", {"1"}));
    assert(!connection.last_error_snapshot());
    assert(!connection.query("SELECT EXP(?)", {"100000"}));
    expect_error(connection, 1690, "22003");
    // Execute does not fetch result rows. INTO forces evaluation in a no-result statement.
    assert(!connection.execute("SELECT EXP(?) INTO @pr_mysql_snapshot_value", {"100000"}));
    expect_error(connection, 1690, "22003");
    assert(!connection.execute("SELECT ?", {"1", "2"}));
    assert(!connection.last_error_snapshot());
    assert(connection.query("SELECT ?", {"1"}));
    assert(!connection.last_error_snapshot());

    assert(!connection.query("SELECT pr_mysql_snapshot_missing_column"));
    expect_error(connection, 1054, "42S22");
    connection.disconnect();
    assert(!connection.last_error_snapshot());
}

} // namespace

int main(int argc, char** argv) {
    MySQLConnection connection;
    assert(!connection.last_error_snapshot());
    if (argc == 1) return 0; // The normal unit suite never connects to MySQL here.
    if (argc != 2 || std::string_view(argv[1]) != "--loopback-worktree") return 2;

    std::ifstream config("config/db_config.json");
    const char* assigned_db = std::getenv("AGENT_DB");
    if (!config || !assigned_db) return 2;
    const auto json = nlohmann::json::parse(config);
    const auto host = json.at("host").get<std::string>();
    const auto database = json.at("database").get<std::string>();
    if ((host != "127.0.0.1" && host != "localhost") || database != assigned_db ||
        !std::regex_match(database, std::regex("mail_agent_[1-9][0-9]*")) ||
        json.at("achieve") != "mysql") {
        std::cerr << "Expected the worktree's isolated loopback MySQL config\n";
        return 2;
    }
    connection.set_connection_params("127.0.0.1", json.at("user"), json.at("password"),
                                     database, json.at("port"));
    assert(connection.connect());
    check_loopback_diagnostics(connection);
    std::cout << "MySQL text, prepared and cleanup error snapshots verified\n";
}
