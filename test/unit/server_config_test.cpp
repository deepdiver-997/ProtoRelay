#include "test_temp_dir.h"
// pr::ServerConfig 基类测试：JSON 加载、校验规则、监听器工具函数。
//
// 这是框架级配置基类，SMTP/IMAP 的 ServerConfig 都继承它。
// 校验规则直接影响启动时是否接受配置，错放一个端口/证书就起不来服务。
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <string>
#include <nlohmann/json.hpp>

#include "framework/server_config_base.h"
#include "framework/server_config.h"   // mail_system::ServerConfig（含 outbound_* 字段）
#include "mail_system/back/common/inbound_spool_config.h"

namespace {

using pr::ListenerConfig;
using pr::ListenerType;
using pr::ServerConfig;

int g_pass = 0, g_fail = 0;
void expect_true(bool c, const char* what) {
    if (c) { g_pass++; }
    else { g_fail++; std::printf("  FAIL %s\n", what); }
}

} // namespace

int main() {
    std::printf("server_config_test\n");

    // 1. 监听器类型字符串互转
    expect_true(pr::listener_type_to_string(ListenerType::SSL) == std::string("ssl"),
                "SSL -> ssl");
    expect_true(pr::listener_type_to_string(ListenerType::TCP) == std::string("tcp"),
                "TCP -> tcp");
    expect_true(pr::listener_type_from_string("ssl") == ListenerType::SSL,
                "ssl -> SSL");
    expect_true(pr::listener_type_from_string("tcp") == ListenerType::TCP,
                "tcp -> TCP");
    expect_true(pr::listener_type_from_string("bogus") == ListenerType::TCP,
                "unknown type defaults to TCP");

    // 2. 默认值
    {
        ServerConfig c;
        expect_true(c.address == "0.0.0.0", "default address");
        expect_true(c.io_backend == "asio", "default Asio backend");
        expect_true(c.maxMessageSize == 1024 * 1024, "default maxMessageSize 1MB");
        expect_true(c.maxConnections == 1000, "default maxConnections");
        expect_true(c.max_auth_attempts == 3, "default max_auth_attempts");
        expect_true(c.enable_tls1_3, "tls1.3 on by default");
        expect_true(c.log_level == "info", "default log_level");
        expect_true(c.listeners.empty(), "default no listeners");
    }

    // 3. loadFromJson：完整字段解析
    {
        ServerConfig c;
        nlohmann::json j = {
            {"address", "127.0.0.1"},
            {"io_backend", "native"},
            {"maxMessageSize", 2048},
            {"maxConnections", 500},
            {"connection_timeout", 120},
            {"read_timeout", 30},
            {"write_timeout", 20},
            {"max_auth_attempts", 5},
            {"log_level", "debug"},
            {"log_to_console", false},
            {"enable_tls1_3", false},
            {"certFile", "certs/cert.pem"},
            {"listeners", {
                {{"type", "tcp"}, {"port", 25}, {"advertise_starttls", false}},
                {{"type", "ssl"}, {"port", 465}},
                {{"type", "ssl"}, {"port", 0}}       // port 0 应被过滤
            }}
        };
        expect_true(c.loadFromJson(j, "/srv/base"), "loadFromJson returns true");
        expect_true(c.address == "127.0.0.1", "address parsed");
        expect_true(c.io_backend == "native", "native backend parsed");
        expect_true(c.maxMessageSize == 2048, "maxMessageSize parsed");
        expect_true(c.max_auth_attempts == 5, "max_auth_attempts parsed");
        expect_true(c.log_level == "debug", "log_level parsed");
        expect_true(!c.enable_tls1_3, "tls1.3 flag parsed");
        expect_true(c.listeners.size() == 2, "port 0 listener filtered out");
        expect_true(c.listeners[0].type == ListenerType::TCP &&
                    c.listeners[0].port == 25, "tcp listener parsed");
        expect_true(c.listeners[1].type == ListenerType::SSL &&
                    c.listeners[1].port == 465, "ssl listener parsed");
        expect_true(!c.listeners[0].advertise_starttls, "advertise_starttls=false parsed");
        expect_true(c.listeners[1].advertise_starttls, "advertise_starttls defaults true");
        // 相对路径解析：resolve_path 把 base_dir 当「文件路径」取其 parent 再拼相对路径
        // （loadFromFile 传进来的其实是目录 → 存在 off-by-one，这里记录实际行为：
        //  base_dir=/srv/base 时解析到 /srv/certs/... 而非 /srv/base/certs/...）
        expect_true(c.certFile == "/srv/certs/cert.pem", "relative path resolved vs base_dir(parent)");
        // resolve_path 的直接契约：第一个参数是文件路径时，相对路径相对其目录解析
        expect_true(ServerConfig::resolve_path("/srv/base/config.json", "certs/cert.pem")
                    == "/srv/base/certs/cert.pem", "resolve_path resolves vs config file dir");
        expect_true(ServerConfig::resolve_path("/x", "").empty(), "empty relative path -> empty");
    }

    // 4. loadFromJson：缺失字段保默认
    {
        ServerConfig c;
        expect_true(c.loadFromJson(nlohmann::json{{"listeners", nlohmann::json::array()}},
                                   ""), "empty listeners json ok");
        expect_true(c.max_auth_attempts == 3, "missing field keeps default");
        expect_true(c.address == "0.0.0.0", "missing address keeps default");
        expect_true(c.io_backend == "asio", "missing backend keeps Asio default");
        expect_true(ListenerConfig().advertise_starttls, "advertise_starttls defaults true");
    }

    // 5. listener_map / find_listener
    {
        ServerConfig c;
        c.listeners = {ListenerConfig(ListenerType::TCP, 25),
                       ListenerConfig(ListenerType::SSL, 465)};
        auto m = c.listener_map();
        expect_true(m.size() == 2, "listener_map size");
        expect_true(m.count(25) == 1 && m[25].type == ListenerType::TCP, "map has port 25");
        expect_true(m.count(465) == 1 && m[465].type == ListenerType::SSL, "map has port 465");
        const ListenerConfig* lc = c.find_listener(465);
        expect_true(lc && lc->port == 465 && lc->type == ListenerType::SSL,
                    "find_listener hits");
        expect_true(c.find_listener(999) == nullptr, "find_listener misses");
    }

    // 6. validate 规则
    {
        ServerConfig c;    // 空 listeners
        expect_true(!c.validate(), "empty listeners rejected");

        ServerConfig c2;
        c2.listeners.push_back(ListenerConfig(ListenerType::TCP, 0));   // port 0
        expect_true(!c2.validate(), "zero port rejected");

        ServerConfig c3;
        c3.listeners.push_back(ListenerConfig(ListenerType::TCP, 25));
        c3.io_thread_count = 0;
        expect_true(!c3.validate(), "zero io_thread_count rejected");

        ServerConfig c4;
        c4.listeners.push_back(ListenerConfig(ListenerType::TCP, 25));
        c4.read_timeout = 0;
        expect_true(!c4.validate(), "zero read_timeout rejected");

        ServerConfig c5;
        c5.listeners.push_back(ListenerConfig(ListenerType::TCP, 25));
        expect_true(c5.validate(), "valid tcp-only config accepted");
    }

#ifdef USE_SSL
    // 7. SSL 监听器缺证书 → 校验失败（仅 USE_SSL 构建下成立）
    {
        ServerConfig c;
        c.listeners.push_back(ListenerConfig(ListenerType::SSL, 465));
        expect_true(!c.validate(), "ssl listener without certs rejected");

        ServerConfig c2;
        c2.listeners.push_back(ListenerConfig(ListenerType::SSL, 465));
        c2.certFile = "/srv/cert.pem";
        c2.keyFile  = "/srv/key.pem";
        expect_true(c2.validate(), "ssl listener with certs accepted");
    }
#endif

    // 8. outbound.default_route (catch-all 兜底路由) + static_routes 解析
    //    派生 mail_system::ServerConfig 的完整解析入口是 loadFromFile（基类 loadFromJson
    //    只解析 framework 层字段）。用临时 JSON 文件走 loadFromFile 验证 outbound 块。
    {
        auto dir = test_support::temp_root() / "pr_cfg_default_route_test";
        std::filesystem::create_directories(dir);
        auto cfg = dir / "ob.json";
        nlohmann::json j = {
            {"outbound", {
                {"helo_domain", "mx2.scut.email"},
                {"static_routes", {{"b.local", {{"host", "127.0.0.1"}, {"port", 10026}}}}},
                {"default_route", {{"host", "107.174.127.252"}, {"port", 25}}}
            }}
        };
        { std::ofstream o(cfg); o << j.dump(); }
        mail_system::ServerConfig c;
        expect_true(c.loadFromFile(cfg.string()), "loadFromFile returns true (outbound config)");
        expect_true(c.outbound_helo_domain == "mx2.scut.email", "helo_domain parsed");
        expect_true(c.outbound_default_route.host == "107.174.127.252" &&
                    c.outbound_default_route.port == 25, "default_route parsed");
        auto it = c.outbound_static_routes.find("b.local");
        expect_true(it != c.outbound_static_routes.end() &&
                    it->second.host == "127.0.0.1" && it->second.port == 10026,
                    "static_routes still parsed alongside default_route");
        std::filesystem::remove_all(dir);
    }

    // 9. storage.local runtime defaults and strict startup-only JSON fields.
    {
        using mail_system::storage::StorageConfig;
        const auto defaults = StorageConfig::from_json(nlohmann::json::object());
        const auto& runtime = defaults.local.runtime_config;
        expect_true(runtime.commit_mode == pr::LocalCommitMode::Offload,
                    "local commits default to offload");
        expect_true(runtime.commit_threads == 2 && runtime.max_pending_commits == 64 &&
                    runtime.max_pending_commit_bytes == 64ull * 1024 * 1024,
                    "bounded local runtime defaults");
        const auto parsed = StorageConfig::from_json({{"local", {
            {"mail_path", "mail"}, {"attachment_path", "attachments"},
            {"commit_mode", "inline"}, {"commit_threads", 3},
            {"max_pending_commits", 7}, {"max_pending_commit_bytes", 4096}}}}, "/base");
        expect_true(parsed.local.mail_path == "/base/mail" &&
                    parsed.local.attachment_path == "/base/attachments",
                    "local paths still resolve with runtime fields");
        expect_true(parsed.local.runtime_config.commit_mode == pr::LocalCommitMode::Inline &&
                    parsed.local.runtime_config.commit_threads == 3 &&
                    parsed.local.runtime_config.max_pending_commits == 7 &&
                    parsed.local.runtime_config.max_pending_commit_bytes == 4096,
                    "explicit local runtime settings parsed");
        const auto offload = StorageConfig::from_json({{"local", {{"commit_mode", "offload"}}}});
        expect_true(offload.local.runtime_config == runtime, "explicit offload equals defaults");

        auto rejected = [&](const char* field, const nlohmann::json& value) {
            try {
                (void)StorageConfig::from_json({{"local", {{field, value}}}});
                return false;
            } catch (const std::exception&) { return true; }
        };
        for (const auto& value : {nlohmann::json("bogus"), nlohmann::json(""),
                                  nlohmann::json("OFFLOAD"), nlohmann::json(0),
                                  nlohmann::json(false), nlohmann::json(nullptr)})
            expect_true(rejected("commit_mode", value), "invalid local commit mode rejected");
        for (const char* field : {"commit_threads", "max_pending_commits", "max_pending_commit_bytes"}) {
            for (const auto& value : {nlohmann::json(0), nlohmann::json(-1),
                                      nlohmann::json(1.5), nlohmann::json(true),
                                      nlohmann::json("2"), nlohmann::json(nullptr),
                                      nlohmann::json::parse("18446744073709551616")})
                expect_true(rejected(field, value), "invalid/overflowing local runtime limit rejected");
            // Inline remains bounded configuration, not an excuse to accept zeros.
            bool inline_zero_rejected = false;
            try {
                (void)StorageConfig::from_json({{"local", {{"commit_mode", "inline"}, {field, 0}}}});
            } catch (const std::exception&) { inline_zero_rejected = true; }
            expect_true(inline_zero_rejected, "inline rejects zero local runtime limits too");
        }

        auto path = test_support::temp_root() / "local-runtime-config.json";
        { std::ofstream output(path); output << nlohmann::json{{"storage", {{"local", {
            {"commit_mode", "inline"}, {"commit_threads", 3},
            {"max_pending_commits", 7}, {"max_pending_commit_bytes", 4096}}}}}}; }
        mail_system::ServerConfig config;
        expect_true(config.loadFromFile(path.string()) &&
                    config.storage.local.runtime_config == parsed.local.runtime_config,
                    "server file loader preserves local runtime configuration");
    }

    // 10. Snowflake identity is optional, but both top-level IDs must be valid.
    {
        using nlohmann::json;
        constexpr const char* worker = "snowflake_worker_id";
        constexpr const char* datacenter = "snowflake_datacenter_id";
        const auto path = test_support::temp_path("snowflake-config.json");
        mail_system::ServerConfig config;
        auto load = [&](const json& value) {
            { std::ofstream output(path); output << value; }
            try {
                return config.loadFromFile(path);
            } catch (const std::invalid_argument&) {
                return false;
            }
        };

        expect_true(config.snowflake_identity() == std::make_pair(uint16_t{0}, uint16_t{0}) &&
                    !config.snowflake_identity_explicit, "Snowflake defaults to implicit (0, 0)");
        expect_true(load({{worker, 0}, {datacenter, 31}}) && config.snowflake_identity_explicit &&
                    config.snowflake_worker_id == 0 && config.snowflake_datacenter_id == 31,
                    "Snowflake fields accept and preserve both boundary values");
        auto inherited = mail_system::ServerConfig{};
        inherited.inherit_snowflake_identity(config);
        expect_true(inherited.snowflake_identity() == config.snowflake_identity() &&
                    !inherited.snowflake_identity_explicit, "omitted identity inherits its peer's values");
        expect_true(!load({{worker, 0}}) && !load({{datacenter, 31}}),
                    "both Snowflake fields are required when either is present");
        for (const auto& value : {json(-1), json(32), json(65536), json(1.0), json(true),
                                  json("1"), json(nullptr), json::array(), json::object(),
                                  json::parse("18446744073709551615"),
                                  json::parse("18446744073709551616")}) {
            expect_true(!load({{worker, value}, {datacenter, 0}}), "invalid Snowflake worker ID rejected");
            expect_true(!load({{worker, 0}, {datacenter, value}}), "invalid Snowflake datacenter ID rejected");
        }
        expect_true(config.snowflake_identity() == inherited.snowflake_identity(),
                    "failed parsing does not partially change identity");
        expect_true(load({{worker, 0}, {datacenter, 0}}) && config.snowflake_identity_explicit,
                    "explicit (0, 0) is distinct from an omitted identity");
        config.inherit_snowflake_identity(inherited);
        expect_true(config.snowflake_datacenter_id == 0, "explicit identity is not overwritten by its peer");
        expect_true(load({{worker, 31}, {datacenter, 0}}) && load(json::object()) &&
                    config.snowflake_identity() == std::make_pair(uint16_t{0}, uint16_t{0}) &&
                    !config.snowflake_identity_explicit, "omitting both fields restores the file's default");
    }

    // Explicit ACK policies round-trip without changing the legacy defaults.
    {
        using mail_system::InboundAckMode;
        using nlohmann::json;
        constexpr const char* ack = "inbound_ack_mode";
        const auto path = test_support::temp_path("smtp-ack-config.json");
        const auto db = test_support::temp_path("smtp-ack-db-config.json");
        std::ofstream(db) << "{}";
        auto load = [&](mail_system::ServerConfig& config, const json& value) {
            { std::ofstream output(path); output << value; }
            try { return config.loadFromFile(path); }
            catch (const std::exception&) { return false; }
        };
        mail_system::ServerConfig config;
        expect_true(load(config, json::object()) && config.inbound_ack_mode == InboundAckMode::AFTER_PERSIST,
                    "omitted ACK mode preserves the legacy default");
        expect_true(load(config, {{ack, "after_enqueue"}}) && config.inbound_ack_mode == InboundAckMode::AFTER_ENQUEUE,
                    "legacy enqueue still parses without a database");
        const std::pair<const char*, InboundAckMode> modes[] = {
            {"after_memory_enqueue", InboundAckMode::AFTER_MEMORY_ENQUEUE},
            {"after_db_publish", InboundAckMode::AFTER_DB_PUBLISH},
        };
        for (auto [name, mode] : modes) {
            expect_true(!load(config, {{ack, name}, {"use_database", false}}), "explicit ACK requires a queue");
            expect_true(load(config, {{ack, name}, {"use_database", true}, {"db_config_file", db}}) &&
                        config.inbound_ack_mode == mode &&
                        std::string(mail_system::inbound_ack_mode_to_string(mode)) == name,
                        "explicit ACK policy round-trips");
            expect_true(load(config, {{"db_config_file", db}}) && config.inbound_ack_mode == mode,
                        "omitting ACK mode on reload retains the explicit policy");
        }
        for (const auto& value : {json("after_body_commit"), json("after_durable_spool"),
                                  json("after_db_publsh"), json(""), json(false), json(nullptr)}) {
            expect_true(!load(config, {{ack, value}, {"use_database", true}, {"db_config_file", db}}),
                        "unavailable or misspelled ACK configuration is rejected");
        }
        const json listeners = json::array({
            {{"port", 20525}, {"auth_policy", "off"}, {"inbound_spool", true}},
            {{"port", 20465}, {"type", "ssl"}, {"auth_policy", "on"}, {ack, "after_memory_enqueue"}},
            {{"port", 20587}, {"auth_policy", "on"}, {ack, "after_db_publish"}},
            {{"port", 20252}},
        });
        json mixed{{ack, "after_enqueue"}, {"use_database", true}, {"db_config_file", db}, {"listeners", listeners}};
        expect_true(load(config, mixed) && config.mail_listeners.at(0).uses_inbound_spool() &&
                        config.mail_listeners.at(1).effective_ack(config.inbound_ack_mode) == InboundAckMode::AFTER_MEMORY_ENQUEUE &&
                        config.mail_listeners.at(2).effective_ack(config.inbound_ack_mode) == InboundAckMode::AFTER_DB_PUBLISH &&
                        config.mail_listeners.at(3).effective_ack(config.inbound_ack_mode) == InboundAckMode::AFTER_ENQUEUE &&
                        !config.all_ordinary_inbound_ack_wait_for_db(), "listener ACK overrides and global fallback stay distinct");
        mixed["listeners"][0][ack] = "after_durable_spool";
        expect_true(load(config, mixed), "equivalent spool alias and explicit selector are accepted");
        mixed["listeners"][0][ack] = "after_db_publish";
        expect_true(!load(config, mixed), "conflicting listener ACK selectors are rejected");
        mixed["listeners"] = listeners;
        mixed["use_database"] = false;
        expect_true(!load(config, mixed), "a listener override requires a queue even with a legacy default");
        mixed["use_database"] = true;
        mixed["listeners"][3]["port"] = 20465;
        bool duplicate_rejected = false;
        if (load(config, mixed)) {
            try { mail_system::validate_inbound_ack_listeners(config); }
            catch (const std::invalid_argument&) { duplicate_rejected = true; }
        }
        expect_true(duplicate_rejected, "listener ACKs cannot share an ambiguous bound port");
        mixed["listeners"][1]["port"] = UINT64_MAX;
        expect_true(!load(config, mixed), "an explicit policy rejects a port that would narrow to a valid port");

        const std::string uuid(32, 'b');
        const json relay_listener{{"port", 22525}, {"auth_policy", "off"}, {ack, "after_durable_spool"},
                                  {"spool_role", "trusted_relay"}};
        const json relay{{ack, "after_enqueue"}, {"use_database", true}, {"db_config_file", db},
                         {"external_delivery_enabled", true}, {"system_domain", "relay.fixture"},
                         {"trusted_relay_networks", json::array({"127.0.0.1"})},
                         {"listeners", json::array({relay_listener})},
                         {"inbound_spool", {{"journal_root", "/test-journal"}, {"journal_uuid", std::string(32, 'a')},
                                            {"write_source", "relay-files"}, {"mariadb_writer_uuid", uuid}}},
                         {"storage", {{"body_routing", {{"sources", json::array({
                             {{"id", "relay-files"}, {"kind", "local_file"}, {"root", "/test-bodies"}},
                         })}}}}}};
        auto spool_valid = [&] {
            try { mail_system::validate_inbound_spool_config(config); return true; }
            catch (const std::invalid_argument&) { return false; }
        };
        expect_true(load(config, relay), "relay spool settings parse without provisioning resources");
        config.db_pool_config.achieve = "mysql";
        expect_true(!spool_valid(), "the trusted relay profile cannot use the UID32 writer by mistake");
        config.db_pool_config.achieve = "mariadb";
        expect_true(spool_valid(), "a MariaDB spool has a single scoped relay profile");
        config.trusted_relay_networks = {"0.0.0.0/0"};
        expect_true(!spool_valid(), "a durable trusted relay cannot whitelist all public IPv4 sources");
        config.trusted_relay_networks = {"127.0.0.1"};
        if (config.inbound_spool) config.inbound_spool->mariadb_writer_uuid.assign(32, '0');
        expect_true(!spool_valid(), "MariaDB replay requires a nonzero provisioned writer generation");
    }

    std::printf("  pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
