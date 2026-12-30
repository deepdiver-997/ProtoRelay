#include "test_temp_dir.h"
#include "framework/server_config_base.h"
#include "mail_system/back/common/inbound_spool_config.h"
#include "mail_system/back/server_config.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <type_traits>
#include <nlohmann/json.hpp>

namespace {

using nlohmann::json;
using pr::ListenerConfig;
using pr::ListenerType;
using mail_system::ImapConfig;
using mail_system::InboundAckMode;
using mail_system::Pop3Config;
using mail_system::SmtpConfig;
using mail_system::WebmailConfig;

static_assert(std::is_base_of_v<pr::ServerConfig, mail_system::MailConfig>);
static_assert(std::is_base_of_v<mail_system::SubmissionConfig, SmtpConfig>);
static_assert(std::is_base_of_v<mail_system::SubmissionConfig, WebmailConfig>);
static_assert(!std::is_base_of_v<mail_system::SubmissionConfig, ImapConfig>);
static_assert(!std::is_base_of_v<mail_system::SubmissionConfig, Pop3Config>);

int g_pass = 0, g_fail = 0;
void expect_true(bool condition, const char* what) {
    if (condition) ++g_pass;
    else { ++g_fail; std::printf("  FAIL %s\n", what); }
}

struct Fixture {
    std::filesystem::path root = std::filesystem::absolute(test_support::temp_root());
    std::filesystem::path envelope = root / "server.json";
    std::filesystem::path resources = root / "resource-dir" / "resources.json";
    static constexpr const char* secret = "literal-that-must-never-be-logged";

    Fixture() {
        std::filesystem::create_directories(resources.parent_path());
        write(resources, {{"config_version", 2}});
    }

    static void write(const std::filesystem::path& path, const json& value) {
        std::ofstream(path) << value;
    }
    static json server(const std::string& protocol) {
        json value = {{"config_version", 2}, {"protocol", protocol}, {"transport", json::object()},
                      {"resources_file", "resource-dir/resources.json"},
                      {"listeners", json::array({{{"type", "tcp"}, {"port", 20525}}})}};
        if (protocol == "smtp") value[protocol]["inbound_ack_mode"] = "after_persist";
        return value;
    }
    template<class Config>
    bool load(Config& config, const json& value) const {
        write(envelope, value);
        return config.loadFromFile(envelope.string());
    }
    template<class Config>
    bool rejects(Config& config, const json& value, const std::string& path) const {
        write(envelope, value);
        return rejects_file(config, path);
    }
    template<class Config>
    bool rejects_file(Config& config, const std::string& path) const {
        try {
            (void)config.loadFromFile(envelope.string());
        } catch (const std::invalid_argument& error) {
            const std::string message = error.what();
            return message.find(path + ":") == 0 && message.find(secret) == std::string::npos &&
                   message.find(root.string()) == std::string::npos;
        }
        return false;
    }
};

void test_framework() {
    expect_true(std::string(pr::listener_type_to_string(ListenerType::SSL)) == "ssl", "SSL -> ssl");
    expect_true(std::string(pr::listener_type_to_string(ListenerType::TCP)) == "tcp", "TCP -> tcp");
    expect_true(pr::listener_type_from_string("ssl") == ListenerType::SSL, "ssl -> SSL");
    expect_true(pr::listener_type_from_string("bogus") == ListenerType::TCP, "framework unknown type defaults to TCP");

    pr::ServerConfig c;
    expect_true(c.address == "0.0.0.0" && c.io_backend == "asio" && c.enable_tls1_3 && c.listeners.empty() &&
                c.maxMessageSize == 1024 * 1024 && c.maxConnections == 1000 && c.max_auth_attempts == 3 &&
                c.log_level == "info", "framework defaults");
    expect_true(!c.validate(), "framework rejects absent listeners");
    const json input{{"address", "127.0.0.1"}, {"io_backend", "native"}, {"maxMessageSize", 2048},
                     {"max_auth_attempts", 5}, {"enable_tls1_3", false}, {"certFile", "certs/test.pem"},
                     {"listeners", json::array({{{"port", 25}}, {{"type", "ssl"}, {"port", 465}}, {{"port", 0}}})}};
    expect_true(c.loadFromJson(input, "/srv/base") && c.listeners.size() == 2 && c.address == "127.0.0.1" &&
                c.io_backend == "native" && c.maxMessageSize == 2048 && c.max_auth_attempts == 5 &&
                !c.enable_tls1_3, "framework loads transport and filters port 0");
    expect_true(c.certFile == "/srv/certs/test.pem" &&
                pr::ServerConfig::resolve_path("/srv/base/config.json", "certs/test.pem") == "/srv/base/certs/test.pem",
                "framework retains its path API behavior");
    const auto listeners = c.listener_map();
    expect_true(listeners.size() == 2 && listeners.at(25).type == ListenerType::TCP &&
                c.find_listener(465) && c.find_listener(465)->type == ListenerType::SSL && !c.find_listener(123),
                "framework looks up listeners by bound port");
#ifdef USE_SSL
    expect_true(!c.validate(), "framework TLS listeners need a cert and key");
    c.keyFile = "/srv/key.pem";
#endif
    expect_true(c.validate(), "framework parsed listeners pass validation");
    c.io_thread_count = 0;
    expect_true(!c.validate(), "framework rejects zero I/O threads");
    c.io_thread_count = 1;
    c.read_timeout = 0;
    expect_true(!c.validate(), "framework rejects zero read timeout");
}

void test_envelopes(const Fixture& f) {
    ImapConfig imap;
    Pop3Config pop3;
    WebmailConfig webmail;
    mail_system::MailConfig untyped;
    auto baseline = Fixture::server("imap");
    baseline["transport"] = {{"certFile", "certs/test.pem"}, {"keyFile", "certs/test.key"}, {"max_auth_attempts", 5},
                             {"metrics", {{"enabled", true}, {"port", 22091}, {"bind_address", "127.0.0.1"}}}};
    baseline["listeners"][0]["type"] = "ssl";
    baseline["imap"]["idle_poll_interval_ms"] = 350;
    Fixture::write(f.resources, {{"config_version", 2}, {"system_domain", "fixture.test"},
                  {"local_domains", {"fixture.test", " u.fixture.test ", "dup.test", "DUP.TEST"}},
                  {"storage", {{"local", {{"mail_path", "messages"}, {"commit_mode", "inline"},
                                          {"commit_threads", 3}, {"max_pending_commits", 7},
                                          {"max_pending_commit_bytes", 4096}}}}}});
    expect_true(f.load(imap, baseline) && imap.validate() && imap.listeners.size() == 1 &&
                imap.listeners[0].type == ListenerType::SSL && imap.idle_poll_interval_ms == 350 &&
                imap.max_auth_attempts == 5 && imap.metrics_enabled && imap.metrics_port == 22091 &&
                imap.certFile == (f.root / "certs/test.pem").string() && imap.system_domain == "fixture.test" &&
                imap.local_domains.size() == 4 &&
                // 归一化：trim + 小写 + 去重（含与 system_domain 重复项）→ 3
                imap.all_local_domains() == std::vector<std::string>{"fixture.test", "u.fixture.test", "dup.test"} &&
                imap.storage.local.mail_path == (f.resources.parent_path() / "messages").string() &&
                imap.storage.local.runtime_config.commit_mode == pr::LocalCommitMode::Inline &&
                imap.storage.local.runtime_config.max_pending_commit_bytes == 4096,
                "IMAP reads scoped transport, IDLE, shared storage, and APPEND runtime");
    expect_true(!untyped.loadFromFile(f.envelope.string()) && !untyped.loadFromJson(baseline, ""),
                "the mail common base cannot parse a protocol-less snapshot");
    expect_true(f.rejects(pop3, baseline, "config.protocol"), "wrong protocol is diagnosed before checking its section");
    expect_true(f.rejects(pop3, Fixture::server("imap"), "config.protocol"), "protocol must match the concrete type");

    auto wrong = baseline;
    wrong["listeners"][0]["auth_policy"] = "on";
    expect_true(f.rejects(imap, wrong, "listeners[0]"), "retrieval listener rejects SMTP auth policy");
    wrong = baseline;
    wrong["transport"]["listeners"] = baseline["listeners"];
    expect_true(f.rejects(imap, wrong, "transport"), "listeners must be at the envelope root");
    wrong = baseline;
    wrong["transport"]["idle_poll_interval_ms"] = 300;
    expect_true(f.rejects(imap, wrong, "transport"), "IMAP IDLE cannot be configured in transport");
    wrong = baseline;
    wrong["transport"]["metrics"]["port"] = 65536;
    expect_true(f.rejects(imap, wrong, "transport.metrics.port"), "nested metrics port cannot narrow or wrap");
    wrong = baseline;
    wrong["transport"]["metrics_enabled"] = false;
    expect_true(f.rejects(imap, wrong, "transport"), "flat metrics aliases are rejected");
    wrong = baseline;
    wrong["imap"][Fixture::secret] = Fixture::secret;
    expect_true(f.rejects(imap, wrong, "imap"), "unknown secret-bearing keys and values are not echoed");
    wrong = baseline;
    wrong["config_version"] = 1;
    expect_true(f.rejects(imap, wrong, "config.config_version"), "wrong version rejected");
    expect_true(f.rejects(imap, json{{"address", "127.0.0.1"}}, "config.config_version"), "legacy flat config rejected");
    std::ofstream(f.envelope) << "{\"" << Fixture::secret << "\": " << Fixture::secret << "}";
    expect_true(f.rejects_file(imap, "config"), "malformed JSON errors redact the input literal");
    expect_true(imap.idle_poll_interval_ms == 350 && imap.system_domain == "fixture.test",
                "failed loads do not mutate the existing snapshot");
    baseline["imap"]["idle_poll_interval_ms"] = 5;
    expect_true(f.load(imap, baseline) && imap.idle_poll_interval_ms == 200, "IMAP IDLE keeps lower clamp");
    baseline["imap"]["idle_poll_interval_ms"] = 100000;
    expect_true(f.load(imap, baseline) && imap.idle_poll_interval_ms == 60000, "IMAP IDLE keeps upper clamp");
    expect_true(f.load(pop3, Fixture::server("pop3")) && pop3.validate(), "POP3 does not require an empty section");
    wrong = Fixture::server("pop3");
    wrong["pop3"]["idle_poll_interval_ms"] = 350;
    expect_true(f.rejects(pop3, wrong, "pop3"), "POP3 rejects IMAP-only fields");

    const json outbound{{"helo_domain", "mx.fixture.test"}, {"ports", {2525, 465}},
                        {"dkim", {{"enabled", true}, {"private_key_file", "keys/fixture.pem"}}},
                        {"static_routes", {{"b.local", {{"host", "127.0.0.1"}, {"port", 10026}}}}},
                        {"default_route", {{"host", "127.0.0.1"}, {"port", 10025}}}};
    auto web = Fixture::server("webmail");
    web["webmail"] = {{"outbound", outbound}, {"webmail_node_id", 17}, {"external_delivery_enabled", false},
                      {"smtp_daily_send_limit", 4}, {"inbound_persist_wait_timeout_ms", 21}, {"persist_max_inflight_mails", 7}};
    expect_true(f.load(webmail, web) && webmail.validate() && webmail.webmail_node_id == 17 &&
                !webmail.external_delivery_enabled && webmail.smtp_daily_send_limit == 4 &&
                webmail.inbound_persist_wait_timeout_ms == 21 && webmail.persist_max_inflight_mails == 7 &&
                webmail.outbound_static_routes.at("b.local").port == 10026 &&
                webmail.outbound_default_route.port == 10025 && webmail.outbound_ports == std::vector<uint16_t>{2525, 465} &&
                webmail.outbound_dkim_private_key_file == (f.root / "keys/fixture.pem").string(),
                "webmail loads shared submission, route, DKIM, and persistence fields");
    web["webmail"]["inbound_ack_mode"] = "after_enqueue";
    expect_true(f.rejects(webmail, web, "webmail"), "webmail rejects SMTP ACK policy");
    web["webmail"].erase("inbound_ack_mode");
    web["webmail"]["secure_cookie"] = false;
    expect_true(f.load(webmail, web) && !webmail.secure_cookie, "webmail allows explicit local HTTP cookies");
    web["webmail"]["secure_cookie"] = true;
    expect_true(f.load(webmail, web) && webmail.secure_cookie, "webmail enables Secure cookies");
    web["webmail"]["secure_cookie"] = "true";
    expect_true(f.rejects(webmail, web, "webmail.secure_cookie") && webmail.secure_cookie,
                "webmail rejects non-boolean cookie policy without mutating the snapshot");
    web["webmail"].erase("secure_cookie");
    web["webmail"]["webmail_node_id"] = 1024;
    expect_true(f.rejects(webmail, web, "webmail.webmail_node_id"), "webmail node id is bounded");
    expect_true(f.load(webmail, Fixture::server("webmail")) && webmail.webmail_node_id == 1 &&
                !webmail.secure_cookie && webmail.outbound_static_routes.empty(),
                "webmail reload uses defaults, not stale optional values");
}

void test_webmail_auth_origin(const Fixture& f) {
    WebmailConfig config;
    auto input = Fixture::server("webmail");
    auto& origin = input["webmail"]["auth_origin"];
    origin = "";
    expect_true(f.load(config, input) && config.auth_origin.empty(), "webmail accepts an explicit blank auth origin");

    constexpr const char* https_origin = "https://mail.fixture.test";
    constexpr const char* http_origin = "http://127.0.0.1:20606";
    origin = https_origin;
    expect_true(f.load(config, input) && config.auth_origin == https_origin, "webmail accepts an HTTPS auth origin");
    origin = http_origin;
    expect_true(f.load(config, input) && config.auth_origin == http_origin,
                "webmail accepts an HTTP auth origin with a port");

    for (const char* value : {"https://mail.fixture.test/", "https://mail.fixture.test/webmail",
                              "https://mail.fixture.test?auth", "https://mail.fixture.test#auth",
                              "*", "https://*.fixture.test", "ftp://mail.fixture.test", "mail.fixture.test",
                              "https://", "https://mail.fixture.test:invalid"}) {
        origin = value;
        expect_true(f.rejects(config, input, "webmail.auth_origin"), value);
    }
    for (const auto& value : {json(true), json(123), json(nullptr), json::array(), json::object()}) {
        origin = value;
        expect_true(f.rejects(config, input, "webmail.auth_origin"), "webmail rejects non-string auth origins");
    }
    expect_true(config.auth_origin == http_origin, "invalid auth origins leave the existing snapshot unchanged");
    expect_true(f.load(config, Fixture::server("webmail")) && config.auth_origin.empty(),
                "omitting the auth origin on reload restores its blank default");
}

void test_resources(const Fixture& f) {
    ImapConfig config;
    auto server = Fixture::server("imap");
    json resources{{"config_version", 2}, {"use_database", true}, {"db_config_file", "db.json"},
                   {"router_config_file", "router.json"}};
    const auto db = f.resources.parent_path() / "db.json";
    const auto router = f.resources.parent_path() / "router.json";
    const auto shard = f.root / "shard.json";
    Fixture::write(f.resources, resources);
    expect_true(f.rejects(config, server, "resources.db_config_file"), "referenced DB must exist");
    std::ofstream(db) << "{\"password\": " << Fixture::secret << "}";
    expect_true(f.rejects(config, server, "resources.db_config_file"), "malformed DB leaf does not leak parser text");
    std::ofstream(db) << "{} trailing " << Fixture::secret;
    expect_true(f.rejects(config, server, "resources.db_config_file"), "DB leaves reject trailing non-JSON bytes");
    Fixture::write(db, {{"database", "fixture"}, {"initialize_script", "init.sql"}, {"leaf_extension", true}});
    expect_true(f.rejects(config, server, "resources.router_config_file"), "referenced router must exist");
    Fixture::write(router, json::array({Fixture::secret}));
    expect_true(f.rejects(config, server, "resources.router_config_file"), "malformed router leaf fails closed");
    Fixture::write(router, {{"type", "static"}, {"shards", json::array({{{"db_config_file", shard.string()}}})}});
    expect_true(f.rejects(config, server, "resources.router_config_file.shards[0].db_config_file"),
                "referenced shard DB must exist");
    Fixture::write(shard, {{"database", "shard_fixture"}});
    expect_true(f.load(config, server) && config.use_database && config.db_pool_config.database == "fixture" &&
                config.db_pool_config.initialize_script == (db.parent_path() / "init.sql").string() &&
                config.router_config.type == "static" && config.router_config.shards.at(0).db_pool_config &&
                config.router_config.shards.at(0).db_pool_config->database == "shard_fixture",
                "leaf formats still load and each shard DB is ready before bootstrap");
    const auto snapshot = config.router_config;
    Fixture::write(shard, {{"database", "reloaded_fixture"}});
    expect_true(f.load(config, server) && config.router_config != snapshot,
                "router snapshot equality includes DB identity behind unmodified leaf paths");

    resources["config_version"] = 3;
    Fixture::write(f.resources, resources);
    expect_true(f.rejects(config, server, "resources.config_version"), "resource file has an independent version check");
    server["resources_file"] = std::string(Fixture::secret) + ".json";
    expect_true(f.rejects(config, server, "config.resources_file"), "resource reference failures redact target filenames");
}

void test_snowflake(const Fixture& f) {
    Fixture::write(f.resources, {{"config_version", 2}});
    auto baseline = Fixture::server("imap");
    ImapConfig config;
    Pop3Config peer;
    expect_true(!config.snowflake_identity_explicit, "Snowflake defaults to implicit (0, 0)");
    constexpr const char* worker = "snowflake_worker_id";
    constexpr const char* datacenter = "snowflake_datacenter_id";
    baseline[worker] = 0;
    baseline[datacenter] = 31;
    expect_true(f.load(config, baseline) && config.snowflake_identity() == std::make_pair(uint16_t{0}, uint16_t{31}),
                "Snowflake accepts both boundary values");
    peer.inherit_snowflake_identity(config);
    expect_true(!peer.snowflake_identity_explicit && peer.snowflake_identity() == config.snowflake_identity(),
                "omitted Snowflake identity inherits a peer's values");
    auto wrong = baseline;
    wrong.erase(datacenter);
    expect_true(f.rejects(config, wrong, "config.snowflake_worker_id/config.snowflake_datacenter_id"),
                "both Snowflake fields must be set together");
    for (const auto& value : {json(-1), json(32), json(65536), json(1.0), json(true), json("1"),
                              json(nullptr), json::object(), json::parse("18446744073709551615")}) {
        wrong = baseline;
        wrong[worker] = value;
        expect_true(f.rejects(config, wrong, "config.snowflake_worker_id"), "invalid Snowflake values rejected");
    }
    expect_true(config.snowflake_identity_explicit && config.snowflake_identity() == peer.snowflake_identity(),
                "failed parsing does not partially change Snowflake identity");
    baseline[datacenter] = 0;
    expect_true(f.load(config, baseline) && config.snowflake_identity_explicit, "explicit (0,0) remains distinct");
    config.inherit_snowflake_identity(peer);
    expect_true(config.snowflake_datacenter_id == 0, "explicit identity is not overwritten by its peer");
    expect_true(f.load(config, Fixture::server("imap")) && !config.snowflake_identity_explicit,
                "omitting both identity fields on reload restores defaults");
}

void test_smtp(const Fixture& f) {
    SmtpConfig smtp;
    auto input = Fixture::server("smtp");
    constexpr const char* ack = "inbound_ack_mode";
    expect_true(f.load(smtp, input) && smtp.validate() && smtp.inbound_ack_mode == InboundAckMode::AFTER_PERSIST,
                "explicit persistence ACK accepted");
    input["smtp"][ack] = "after_enqueue";
    expect_true(f.load(smtp, input) && smtp.inbound_ack_mode == InboundAckMode::AFTER_ENQUEUE,
                "explicit legacy enqueue keeps working without a database");
    input["smtp"].erase(ack);
    expect_true(f.rejects(smtp, input, "smtp.inbound_ack_mode"), "SMTP must explicitly select an ACK policy");
    input["smtp"][ack] = "after_memory_enqueue";
    expect_true(f.rejects(smtp, input, "smtp.inbound_ack_mode"), "memory enqueue requires the DB queue");
    input["smtp"][ack] = "after_db_publish";
    expect_true(f.rejects(smtp, input, "smtp.inbound_ack_mode"), "DB publish requires the DB queue");
    Fixture::write(f.resources.parent_path() / "smtp-db.json", {{"achieve", "mariadb"}});
    json resources{{"config_version", 2}, {"use_database", true}, {"db_config_file", "smtp-db.json"},
                   {"storage", {{"body_routing", {{"sources", json::array({
                       {{"id", "relay-files"}, {"kind", "local_file"}, {"root", "bodies"}}
                   })}}}}}};
    Fixture::write(f.resources, resources);
    for (const auto mode : {InboundAckMode::AFTER_MEMORY_ENQUEUE, InboundAckMode::AFTER_DB_PUBLISH}) {
        input["smtp"][ack] = mail_system::inbound_ack_mode_to_string(mode);
        expect_true(f.load(smtp, input) && smtp.inbound_ack_mode == mode, "explicit queue ACK round-trips with DB");
    }
    input["smtp"][ack] = "after_durable_spool";
    expect_true(f.rejects(smtp, input, "smtp.inbound_ack_mode"), "durable spool is listener-only");
    input["smtp"][ack] = "after_enqueue";
    input["listeners"] = json::array({{{"port", 20525}, {"auth_policy", "off"}, {"advertise_starttls", false},
                                      {ack, "after_durable_spool"}, {"spool_role", "trusted_relay"}},
                                     {{"port", 20587}, {"auth_policy", "on"}, {ack, "after_db_publish"}},
                                     {{"port", 20252}}});
    input["smtp"]["inbound_spool"] = {{"journal_root", "journal"}, {"journal_uuid", std::string(32, 'a')},
                                      {"write_source", "relay-files"}, {"mariadb_writer_uuid", std::string(32, 'b')}};
    input["smtp"]["trusted_relay_networks"] = {"127.0.0.1"};
    expect_true(f.load(smtp, input) && smtp.validate() && smtp.smtp_listeners.size() == smtp.listeners.size() &&
                smtp.smtp_listeners[0].uses_inbound_spool() && !smtp.smtp_listeners[0].advertise_starttls &&
                smtp.smtp_listeners[1].effective_ack(smtp.inbound_ack_mode) == InboundAckMode::AFTER_DB_PUBLISH &&
                smtp.smtp_listeners[2].effective_ack(smtp.inbound_ack_mode) == InboundAckMode::AFTER_ENQUEUE &&
                smtp.smtp_listeners[1].auth_policy == mail_system::InboundAuthPolicy::ON &&
                !smtp.all_ordinary_inbound_ack_wait_for_db() && smtp.inbound_spool &&
                smtp.inbound_spool->journal_root == (f.root / "journal").string(),
                "SMTP listener ACK overrides, auth, STARTTLS and global fallbacks remain distinct");
    auto spool_valid = [&] {
        try { mail_system::validate_inbound_spool_config(smtp); return true; }
        catch (const std::invalid_argument&) { return false; }
    };
    expect_true(spool_valid(), "a MariaDB spool has a single scoped relay profile");
    smtp.db_pool_config.achieve = "mysql";
    expect_true(!spool_valid(), "the relay profile cannot use the mailbox writer by mistake");
    smtp.db_pool_config.achieve = "mariadb";
    smtp.trusted_relay_networks = {"0.0.0.0/0"};
    expect_true(!spool_valid(), "a durable relay cannot trust all public IPv4 sources");
    smtp.trusted_relay_networks = {"127.0.0.1"};
    if (smtp.inbound_spool) smtp.inbound_spool->mariadb_writer_uuid.assign(32, '0');
    expect_true(smtp.inbound_spool && !spool_valid(), "MariaDB replay requires a nonzero writer generation");

    auto wrong = input;
    wrong["listeners"][0]["inbound_spool"] = true;
    expect_true(f.rejects(smtp, wrong, "listeners[0]"), "legacy boolean spool alias rejected");
    wrong = input;
    wrong["listeners"][0]["spf_mode"] = "off";
    expect_true(f.rejects(smtp, wrong, "listeners[0]"), "no-op per-listener verification key rejected");
    wrong = input;
    wrong["listeners"][0]["auth_policy"] = "on";
    expect_true(f.rejects(smtp, wrong, "listeners[0].auth_policy"), "spool role requires matching explicit auth");
    wrong = input;
    wrong["listeners"][1]["port"] = UINT64_MAX;
    expect_true(f.rejects(smtp, wrong, "listeners[1].port"), "overflowing listener port rejected");
    wrong["listeners"][1]["port"] = 20525;
    expect_true(f.rejects(smtp, wrong, "listeners[1].port"), "duplicate listener port rejected");
    wrong = input;
    wrong["smtp"]["outbound_ports"] = {2525};
    expect_true(f.rejects(smtp, wrong, "smtp"), "flat outbound aliases rejected");

    input = Fixture::server("smtp");
    input["smtp"]["storage_writer"] = {{"body_routing", {{"smtp_write_source", "relay-files"}}},
                                       {"s3", {{"split_upload_concurrency", 16}}}};
    expect_true(f.load(smtp, input) && smtp.storage_writer.body_routing.smtp_write_source == "relay-files" &&
                smtp.storage_writer.s3.split_upload_concurrency == 16 && smtp.storage.body_routing->sources.size() == 1,
                "SMTP writer selects from the shared read registry without owning provider fields");
    wrong = input;
    wrong["smtp"]["storage_writer"]["body_routing"]["smtp_write_source"] = "unknown";
    expect_true(f.rejects(smtp, wrong, "smtp.storage_writer.body_routing.smtp_write_source"), "unknown write source rejected");
    wrong = input;
    wrong["smtp"]["storage_writer"]["s3"]["split_upload_concurrency"] = 33;
    expect_true(f.rejects(smtp, wrong, "smtp.storage_writer.s3.split_upload_concurrency"), "SMTP split concurrency bounded");
    ImapConfig imap;
    expect_true(f.load(imap, Fixture::server("imap")) && imap.storage == smtp.storage,
                "SMTP and retrieval share the same provider and read registry snapshot");
    resources["storage"]["body_routing"]["smtp_write_source"] = "relay-files";
    Fixture::write(f.resources, resources);
    expect_true(f.rejects(imap, Fixture::server("imap"), "storage.body_routing") &&
                f.rejects(smtp, input, "storage.body_routing"), "shared storage rejects embedded SMTP writer options");
}

void test_storage_runtime() {
    using mail_system::storage::StorageConfig;
    const auto defaults = StorageConfig::from_json(json::object()).local.runtime_config;
    expect_true(defaults.commit_mode == pr::LocalCommitMode::Offload && defaults.commit_threads == 2 &&
                defaults.max_pending_commits == 64 && defaults.max_pending_commit_bytes == 64ull * 1024 * 1024,
                "common storage keeps bounded offload defaults");
    auto rejected = [](const char* field, const json& value) {
        try { (void)StorageConfig::from_json({{"local", {{field, value}}}}); }
        catch (const std::invalid_argument&) { return true; }
        return false;
    };
    expect_true(rejected("commit_mode", "bogus") && rejected("commit_mode", false), "invalid commit modes rejected");
    for (const char* field : {"commit_threads", "max_pending_commits", "max_pending_commit_bytes"}) {
        for (const auto& value : {json(0), json(-1), json(1.5), json(true), json("2"), json(nullptr),
                                  json::parse("18446744073709551616")})
            expect_true(rejected(field, value), "invalid or overflowing local storage limits rejected");
    }
}

} // namespace

int main() {
    std::printf("server_config_test\n");
    const Fixture fixture;
    test_framework();
    test_envelopes(fixture);
    test_webmail_auth_origin(fixture);
    test_resources(fixture);
    test_snowflake(fixture);
    test_smtp(fixture);
    test_storage_runtime();
    std::printf("  pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
