#ifndef MAIL_SYSTEM_APPLICATION_SERVER_CONFIG_H
#define MAIL_SYSTEM_APPLICATION_SERVER_CONFIG_H

#include "framework/server_config_base.h"
#include "framework/log/log_macros.h"
#include "framework/db/db_pool_config.h"
#include "mail_system/back/algorithm/snow.h"
#include "mail_system/back/common/safe_parse.h"
#include "mail_system/back/config_json.h"
#include "mail_system/back/mailServer/outbound/outbound_config.h"
#include "mail_system/back/storage/storage_config.h"

#include <arpa/inet.h>
#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace mail_system {

using pr::ListenerType;
using pr::ListenerConfig;
using pr::listener_type_to_string;
using pr::listener_type_from_string;

enum class InboundAuthPolicy : int { OFF = 0, AUTO = 1, ON = 2 };
enum class InboundAckMode : int {
    AFTER_PERSIST = 0, AFTER_ENQUEUE = 1, AFTER_MEMORY_ENQUEUE = 2, AFTER_DB_PUBLISH = 3,
    AFTER_DURABLE_SPOOL = 4,
};

inline const char* inbound_auth_policy_to_string(InboundAuthPolicy policy) {
    switch (policy) {
    case InboundAuthPolicy::AUTO: return "auto";
    case InboundAuthPolicy::ON: return "on";
    case InboundAuthPolicy::OFF:
    default: return "off";
    }
}

inline const char* inbound_ack_mode_to_string(InboundAckMode mode) {
    switch (mode) {
    case InboundAckMode::AFTER_ENQUEUE: return "after_enqueue";
    case InboundAckMode::AFTER_MEMORY_ENQUEUE: return "after_memory_enqueue";
    case InboundAckMode::AFTER_DB_PUBLISH: return "after_db_publish";
    case InboundAckMode::AFTER_DURABLE_SPOOL: return "after_durable_spool";
    case InboundAckMode::AFTER_PERSIST:
    default: return "after_persist";
    }
}

inline constexpr bool inbound_ack_requires_queue(InboundAckMode mode) {
    return mode == InboundAckMode::AFTER_MEMORY_ENQUEUE || mode == InboundAckMode::AFTER_DB_PUBLISH;
}

inline constexpr bool inbound_ack_waits_for_persistence(InboundAckMode mode) {
    return mode == InboundAckMode::AFTER_PERSIST || mode == InboundAckMode::AFTER_DB_PUBLISH;
}

inline constexpr bool inbound_ack_on_enqueue(InboundAckMode mode) {
    return mode == InboundAckMode::AFTER_ENQUEUE || mode == InboundAckMode::AFTER_MEMORY_ENQUEUE;
}

enum class SmtpSpoolRole { local_inbound, trusted_relay, authenticated_submission };

struct SmtpListenerConfig : pr::ListenerConfig {
    using pr::ListenerConfig::ListenerConfig;
    InboundAuthPolicy auth_policy = InboundAuthPolicy::OFF;
    bool advertise_starttls = true;
    std::optional<InboundAckMode> inbound_ack_override;
    SmtpSpoolRole spool_role = SmtpSpoolRole::local_inbound;

    bool uses_inbound_spool() const { return inbound_ack_override == InboundAckMode::AFTER_DURABLE_SPOOL; }
    InboundAckMode effective_ack(InboundAckMode fallback) const { return inbound_ack_override.value_or(fallback); }
    bool operator==(const SmtpListenerConfig& other) const noexcept {
        return std::tie(type, port, auth_policy, advertise_starttls, inbound_ack_override, spool_role) ==
               std::tie(other.type, other.port, other.auth_policy, other.advertise_starttls,
                        other.inbound_ack_override, other.spool_role);
    }

    void show() const {
        LOG_SERVER_INFO("  [{}:{}] auth={} starttls={}", pr::listener_type_to_string(type), port,
                        inbound_auth_policy_to_string(auth_policy), advertise_starttls);
    }
};

struct InboundSpoolConfig {
    std::string journal_root;
    std::string journal_uuid;
    std::string write_source;
    std::string mariadb_writer_uuid;

    bool operator==(const InboundSpoolConfig& other) const noexcept {
        return std::tie(journal_root, journal_uuid, write_source, mariadb_writer_uuid) ==
               std::tie(other.journal_root, other.journal_uuid, other.write_source, other.mariadb_writer_uuid);
    }
};

namespace config_detail {

inline pr::DBPoolConfig load_db_file(const std::string& file, const std::string& path) {
    // Parse the entire file once, then use the existing field/default/path interpretation.
    const auto json = config_json::read_file(file, path);
    if (!json.is_object()) config_json::fail(path, "expected DB configuration object");
    pr::DBPoolConfig config;
    try {
        if (config.loadFromJson(json, file)) return config;
    } catch (const std::exception&) {
        // Leaf parsers may include user-supplied paths, keys or values in exceptions.
    }
    config_json::fail(path, "could not load DB configuration");
}

inline InboundAuthPolicy auth_policy(const std::string& value, const std::string& path) {
    if (value == "off") return InboundAuthPolicy::OFF;
    if (value == "auto") return InboundAuthPolicy::AUTO;
    if (value == "on") return InboundAuthPolicy::ON;
    config_json::fail(path, "expected off, auto or on");
}

inline bool valid_webmail_auth_origin(std::string_view origin) {
    if (origin.empty()) return true;
    if (origin.substr(0, 8) == "https://") origin.remove_prefix(8);
    else if (origin.substr(0, 7) == "http://") origin.remove_prefix(7);
    else return false;
    if (origin.empty()) return false;

    size_t host_end;
    if (origin.front() == '[') {
        const auto close = origin.find(']');
        if (close == std::string_view::npos) return false;
        const auto address = std::string(origin.substr(1, close - 1));
        in6_addr ipv6{};
        if (address.find('\0') != std::string::npos || inet_pton(AF_INET6, address.c_str(), &ipv6) != 1) return false;
        host_end = close + 1;
    } else {
        host_end = origin.find(':');
        const auto host = origin.substr(0, host_end);
        if (host.empty() || host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") !=
            std::string_view::npos) return false;
    }
    if (host_end == std::string_view::npos || host_end == origin.size()) return true;
    uint64_t port = 0;
    return origin[host_end] == ':' && parse_uint(origin.substr(host_end + 1), port) && port > 0 && port <= 65535;
}

inline ListenerConfig listener_transport(const config_json::Json& json, const std::string& path) {
    using namespace config_json;
    std::string type = "tcp";
    read(json, "type", path, type);
    if (type != "tcp" && type != "ssl") fail(path + ".type", "expected tcp or ssl");
    const auto port = required<uint16_t>(json, "port", path);
    if (!port) fail(path + ".port", "expected nonzero port");
    return {pr::listener_type_from_string(type), port};
}

inline SmtpListenerConfig smtp_listener(const config_json::Json& json, const std::string& path) {
    using namespace config_json;
    fields(json, path, {"type", "port", "auth_policy", "advertise_starttls", "inbound_ack_mode", "spool_role"});
    auto transport = listener_transport(json, path);
    SmtpListenerConfig listener(transport.type, transport.port);
    if (json.contains("auth_policy"))
        listener.auth_policy = auth_policy(required<std::string>(json, "auth_policy", path), path + ".auth_policy");
    read(json, "advertise_starttls", path, listener.advertise_starttls);
    if (json.contains("inbound_ack_mode")) {
        const auto value = required<std::string>(json, "inbound_ack_mode", path);
        if (value == "after_memory_enqueue") listener.inbound_ack_override = InboundAckMode::AFTER_MEMORY_ENQUEUE;
        else if (value == "after_db_publish") listener.inbound_ack_override = InboundAckMode::AFTER_DB_PUBLISH;
        else if (value == "after_durable_spool") listener.inbound_ack_override = InboundAckMode::AFTER_DURABLE_SPOOL;
        else fail(path + ".inbound_ack_mode", "expected after_memory_enqueue, after_db_publish or after_durable_spool");
    }
    if (json.contains("spool_role")) {
        if (!listener.uses_inbound_spool()) fail(path + ".spool_role", "requires after_durable_spool");
        const auto role = required<std::string>(json, "spool_role", path);
        if (role == "trusted_relay") listener.spool_role = SmtpSpoolRole::trusted_relay;
        else if (role == "authenticated_submission") listener.spool_role = SmtpSpoolRole::authenticated_submission;
        else if (role != "local_inbound") fail(path + ".spool_role", "invalid spool role");
    }
    if (listener.uses_inbound_spool()) {
        const auto required = listener.spool_role == SmtpSpoolRole::authenticated_submission
            ? InboundAuthPolicy::ON : InboundAuthPolicy::OFF;
        if (!json.contains("auth_policy") || listener.auth_policy != required)
            fail(path + ".auth_policy", "must be explicit and match the spool role");
    }
    return listener;
}

} // namespace config_detail

struct ShardRouterConfig {
    std::string type = "hash";
    std::string table_name = "user_shards";
    std::string email_column = "email";
    std::string shard_column = "shard_id";
    size_t shard_count = 1;
    size_t cache_capacity = 100000;
    std::vector<std::pair<std::string, int>> static_mappings;
    int default_shard = 0;

    struct ShardEntry {
        std::string db_config_file;
        std::string storage_root;
        std::optional<pr::DBPoolConfig> db_pool_config;

        bool operator==(const ShardEntry& other) const {
            return std::tie(db_config_file, storage_root, db_pool_config) ==
                   std::tie(other.db_config_file, other.storage_root, other.db_pool_config);
        }
    };
    std::vector<ShardEntry> shards;

    bool operator==(const ShardRouterConfig& other) const {
        return std::tie(type, table_name, email_column, shard_column, shard_count, cache_capacity,
                        static_mappings, default_shard, shards) ==
               std::tie(other.type, other.table_name, other.email_column, other.shard_column, other.shard_count,
                        other.cache_capacity, other.static_mappings, other.default_shard, other.shards);
    }
    bool operator!=(const ShardRouterConfig& other) const { return !(*this == other); }

    bool loadFromJson(const std::string& filename) {
        // Compatibility boundary: this is the existing router leaf format, not a versioned envelope.
        const auto j = config_json::read_file(filename, "resources.router_config_file");
        type = j.value("type", type);
        table_name = j.value("table_name", table_name);
        email_column = j.value("email_column", email_column);
        shard_column = j.value("shard_column", shard_column);
        shard_count = j.value("shard_count", shard_count);
        cache_capacity = j.value("cache_capacity", cache_capacity);
        default_shard = j.value("default_shard", default_shard);
        if (j.contains("mappings") && j["mappings"].is_array()) {
            static_mappings.clear();
            for (const auto& mapping : j["mappings"])
                static_mappings.emplace_back(mapping.value("domain", ""), mapping.value("shard", 0));
        }
        if (j.contains("shards") && j["shards"].is_array()) {
            shards.clear();
            for (const auto& shard : j["shards"])
                shards.push_back({shard.value("db_config_file", ""), shard.value("storage_root", ""), std::nullopt});
        }
        return true;
    }
};

struct MailConfig : pr::ServerConfig {
    bool use_database = false;
    pr::DBPoolConfig db_pool_config;
    bool perf_mode = false;

    // Process-wide identity. An omitted pair can inherit the explicit pair in a combined process.
    uint16_t snowflake_worker_id = 0;
    uint16_t snowflake_datacenter_id = 0;
    bool snowflake_identity_explicit = false;

    std::pair<uint16_t, uint16_t> snowflake_identity() const {
        return {snowflake_worker_id, snowflake_datacenter_id};
    }
    void inherit_snowflake_identity(const MailConfig& other) {
        if (!snowflake_identity_explicit) {
            snowflake_worker_id = other.snowflake_worker_id;
            snowflake_datacenter_id = other.snowflake_datacenter_id;
        }
    }

    std::string router_type = "hash";
    std::string router_config_file;
    ShardRouterConfig router_config;
    storage::StorageConfig storage;
    std::string system_name = "mail-system";
    std::string system_domain = "example.com";
    // 多域收件：system_domain 之外的本域集合（小写归一在 all_local_domains）。
    // 仅影响"本地域 vs 外部中继"判定；登录补域、HELO、DKIM 签名域仍用 system_domain。
    std::vector<std::string> local_domains;

    // 收件域集合：system_domain 恒在首位，local_domains 去重追加（小写）。
    std::vector<std::string> all_local_domains() const {
        auto norm = [](std::string s) {
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
                s.pop_back();
            std::size_t b = 0;
            while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) ++b;
            s.erase(0, b);
            for (auto& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
            return s;
        };
        std::vector<std::string> out;
        out.reserve(local_domains.size() + 1);
        out.push_back(norm(system_domain));
        for (const auto& d : local_domains) {
            auto key = norm(d);
            if (key.empty() || std::find(out.begin(), out.end(), key) != out.end()) continue;
            out.push_back(std::move(key));
        }
        return out;
    }

    // Load through the concrete C++ protocol type; a common base cannot select a protocol.
    bool loadFromFile(const std::string&) override { return false; }
    bool loadFromJson(const config_json::Json&, const std::string&) override { return false; }

    bool validate() const override {
        if (!pr::ServerConfig::validate()) return false;
        std::unordered_set<uint16_t> ports;
        for (const auto& listener : listeners)
            if (!ports.insert(listener.port).second) return false;
        return storage.provider != "distributed" || !storage.distributed.roots.empty();
    }

    virtual void show() const {
        LOG_SERVER_INFO("address={} io_threads={} worker_threads={} maxConn={} use_db={} domain={}",
                        address, io_thread_count, worker_thread_count, maxConnections, use_database, system_domain);
        LOG_SERVER_INFO("router: type={} shards={} intrusion={} metrics={}",
                        router_config.type, router_config.shard_count, intrusion_detection_enabled, metrics_enabled);
    }

    void apply_perf_mode() {
        maxConnections = 100000;
        intrusion_detection_enabled = false;
    }

protected:
    using Json = config_json::Json;
    struct Envelope {
        Json section;
        Json listeners;
        std::string base_dir;
    };

    // Parse into a fresh concrete object and publish only after the whole input is accepted.
    template<class Config, class Parse>
    static bool load_snapshot(Config& target, const std::string& filename, const char* protocol, Parse parse) {
        std::error_code error;
        if (filename.find('\0') != std::string::npos || !std::filesystem::is_regular_file(filename, error))
            return false;
        Config replacement;
        auto envelope = replacement.load_envelope(filename, protocol);
        parse(replacement, envelope);
        if (replacement.perf_mode) replacement.apply_perf_mode();
        target = std::move(replacement);
        return true;
    }

    void load_transport_listeners(const Json& json) {
        using namespace config_json;
        for (size_t i = 0; i < json.size(); ++i) {
            const auto path = index("listeners", i);
            fields(json[i], path, {"type", "port"});
            add_listener(config_detail::listener_transport(json[i], path), path);
        }
    }

    void add_listener(ListenerConfig listener, const std::string& path) {
        if (find_listener(listener.port)) config_json::fail(path + ".port", "duplicate listener port");
        listeners.push_back(listener);
    }

private:
    Envelope load_envelope(const std::string& filename, const char* protocol) {
        using namespace config_json;
        const auto json = read_file(filename, "config");
        if (!json.is_object()) fail("config", "expected object");
        version(json, "config");
        if (required<std::string>(json, "protocol", "config") != protocol)
            fail("config.protocol", "does not match the server protocol");
        fields(json, "config", {"config_version", "protocol", "transport", "listeners", "resources_file",
                                "perf_mode", "snowflake_worker_id", "snowflake_datacenter_id", protocol});
        std::error_code error;
        const auto absolute = std::filesystem::absolute(filename, error);
        if (error) fail("config", "could not resolve configuration path");
        const auto base_dir = absolute.parent_path().string();
        load_transport(require(json, "transport", "config"), base_dir);
        const auto& listeners_json = array(require(json, "listeners", "config"), "listeners");
        if (listeners_json.empty()) fail("listeners", "requires at least one listener");
        read(json, "perf_mode", "config", perf_mode);
        const auto worker = "snowflake_worker_id";
        const auto datacenter = "snowflake_datacenter_id";
        if (json.contains(worker) != json.contains(datacenter))
            fail("config.snowflake_worker_id/config.snowflake_datacenter_id", "must be set together");
        snowflake_identity_explicit = json.contains(worker);
        bounded(json, worker, "config", snowflake_worker_id, 0, algorithm::SnowflakeGenerator::MAX_ID);
        bounded(json, datacenter, "config", snowflake_datacenter_id, 0, algorithm::SnowflakeGenerator::MAX_ID);
        const auto resources = resolve(base_dir, nonempty(json, "resources_file", "config"), "config.resources_file");
        load_resources(resources);
        return {json.contains(protocol) ? json.at(protocol) : Json::object(), listeners_json, base_dir};
    }

    void load_transport(const Json& json, const std::string& base_dir) {
        using namespace config_json;
        const std::string path = "transport";
        fields(json, path, {"address", "io_backend", "maxMessageSize", "maxConnections", "io_thread_count",
                            "worker_thread_count", "connection_timeout", "read_timeout", "write_timeout",
                            "max_auth_attempts", "log_level", "log_file", "log_to_console", "log_to_file",
                            "certFile", "keyFile", "dhFile", "enable_tls1_3", "metrics", "intrusion_detection_enabled",
                            "intrusion_persist_interval_sec", "intrusion_persist_dirty_threshold", "intrusion_max_records",
                            "intrusion_ban_threshold", "intrusion_fail_window_sec", "intrusion_ban_duration_sec",
                            "ip_blacklist_file", "intrusion_data_file", "ip_whitelist"});
#define MAIL_READ_TRANSPORT(field) read(json, #field, path, field)
        MAIL_READ_TRANSPORT(address);
        MAIL_READ_TRANSPORT(io_backend);
        if (io_backend != "asio" && io_backend != "native") fail(path + ".io_backend", "expected asio or native");
        MAIL_READ_TRANSPORT(maxMessageSize);
        MAIL_READ_TRANSPORT(maxConnections);
        MAIL_READ_TRANSPORT(io_thread_count);
        MAIL_READ_TRANSPORT(worker_thread_count);
        MAIL_READ_TRANSPORT(connection_timeout);
        MAIL_READ_TRANSPORT(read_timeout);
        MAIL_READ_TRANSPORT(write_timeout);
        MAIL_READ_TRANSPORT(max_auth_attempts);
        MAIL_READ_TRANSPORT(log_level);
        MAIL_READ_TRANSPORT(log_file);
        MAIL_READ_TRANSPORT(log_to_console);
        MAIL_READ_TRANSPORT(log_to_file);
        MAIL_READ_TRANSPORT(certFile);
        MAIL_READ_TRANSPORT(keyFile);
        MAIL_READ_TRANSPORT(dhFile);
        MAIL_READ_TRANSPORT(enable_tls1_3);
        MAIL_READ_TRANSPORT(intrusion_detection_enabled);
        MAIL_READ_TRANSPORT(intrusion_persist_interval_sec);
        MAIL_READ_TRANSPORT(intrusion_persist_dirty_threshold);
        MAIL_READ_TRANSPORT(intrusion_max_records);
        MAIL_READ_TRANSPORT(intrusion_ban_threshold);
        MAIL_READ_TRANSPORT(intrusion_fail_window_sec);
        MAIL_READ_TRANSPORT(intrusion_ban_duration_sec);
        MAIL_READ_TRANSPORT(ip_blacklist_file);
        MAIL_READ_TRANSPORT(intrusion_data_file);
        MAIL_READ_TRANSPORT(ip_whitelist);
#undef MAIL_READ_TRANSPORT
        log_file = resolve(base_dir, log_file, path + ".log_file");
        certFile = resolve(base_dir, certFile, path + ".certFile");
        keyFile = resolve(base_dir, keyFile, path + ".keyFile");
        dhFile = resolve(base_dir, dhFile, path + ".dhFile");
        // Intrusion data/blacklist keep their working-directory path semantics.
        if (ip_blacklist_file.find('\0') != std::string::npos) fail(path + ".ip_blacklist_file", "invalid path");
        if (intrusion_data_file.find('\0') != std::string::npos) fail(path + ".intrusion_data_file", "invalid path");
        if (json.contains("metrics")) {
            const auto& metrics = json.at("metrics");
            const auto p = path + ".metrics";
            fields(metrics, p, {"enabled", "port", "bind_address"});
            read(metrics, "enabled", p, metrics_enabled);
            read(metrics, "port", p, metrics_port);
            read(metrics, "bind_address", p, metrics_bind_address);
        }
    }

    void load_resources(const std::string& filename) {
        using namespace config_json;
        const std::string path = "resources";
        const auto json = read_file(filename, "config.resources_file");
        if (!json.is_object()) fail(path, "expected object");
        version(json, path);
        fields(json, path, {"config_version", "use_database", "db_config_file", "router_type",
                            "router_config_file", "storage", "system_name", "system_domain",
                            "local_domains"});
        const auto base_dir = std::filesystem::path(filename).parent_path().string();
        read(json, "use_database", path, use_database);
        std::string db_file;
        read(json, "db_config_file", path, db_file);
        if (use_database || !db_file.empty()) {
            const auto p = path + ".db_config_file";
            db_pool_config = config_detail::load_db_file(resolve(base_dir, db_file, p), p);
        }
        read(json, "router_type", path, router_type);
        read(json, "router_config_file", path, router_config_file);
        const auto router_path = path + ".router_config_file";
        router_config_file = resolve(base_dir, router_config_file, router_path);
        if (!router_config_file.empty()) {
            try {
                if (!router_config.loadFromJson(router_config_file)) fail(router_path, "unreadable router configuration");
            } catch (const std::exception&) {
                fail(router_path, "could not load router configuration");
            }
            for (size_t i = 0; i < router_config.shards.size(); ++i) {
                auto& shard = router_config.shards[i];
                if (!shard.db_config_file.empty()) {
                    // These leaf paths historically resolve against the working directory.
                    shard.db_pool_config = config_detail::load_db_file(shard.db_config_file,
                        index(router_path + ".shards", i) + ".db_config_file");
                }
            }
            router_type = router_config.type;
        } else {
            router_config.type = router_type;
        }
        if (router_config.type != "hash" && router_config.type != "table" && router_config.type != "static")
            fail(router_config_file.empty() ? path + ".router_type" : router_path + ".type", "invalid router type");
        if (json.contains("storage")) storage = storage::StorageConfig::from_json(json.at("storage"), base_dir);
        read(json, "system_name", path, system_name);
        read(json, "system_domain", path, system_domain);
        read(json, "local_domains", path, local_domains);
    }
};

// SMTP and webmail submit through the same outbound delivery and persistence paths.
struct SubmissionConfig {
    std::vector<uint16_t> outbound_ports{25, 587, 465};
    size_t outbound_max_attempts = 8;
    std::string outbound_helo_domain = "outbound.local";
    std::string outbound_mail_from_domain;
    bool outbound_rewrite_header_from = true;
    bool outbound_dkim_enabled = false;
    std::string outbound_dkim_selector = "default";
    std::string outbound_dkim_domain;
    std::string outbound_dkim_private_key_file;
    std::unordered_map<std::string, outbound::OutboundConfig::StaticRoute> outbound_static_routes;
    outbound::OutboundConfig::StaticRoute outbound_default_route;

    bool external_delivery_enabled = true;
    int smtp_daily_send_limit = 0;  // Nonpositive means unlimited.
    uint32_t inbound_persist_wait_timeout_ms = 5000;
    size_t persist_max_inflight_mails = 2048;
    size_t persist_min_available_memory_mb = 256;
    size_t persist_min_db_available_connections = 1;

protected:
    void load_submission(const config_json::Json& json, const std::string& path, const std::string& base_dir) {
        using namespace config_json;
        read(json, "external_delivery_enabled", path, external_delivery_enabled);
        read(json, "smtp_daily_send_limit", path, smtp_daily_send_limit);
        read(json, "inbound_persist_wait_timeout_ms", path, inbound_persist_wait_timeout_ms);
        read(json, "persist_max_inflight_mails", path, persist_max_inflight_mails);
        read(json, "persist_min_available_memory_mb", path, persist_min_available_memory_mb);
        read(json, "persist_min_db_available_connections", path, persist_min_db_available_connections);
        if (!json.contains("outbound")) return;
        const auto& outbound = json.at("outbound");
        const auto p = path + ".outbound";
        fields(outbound, p, {"ports", "max_attempts", "helo_domain", "mail_from_domain", "rewrite_header_from",
                             "dkim", "static_routes", "default_route"});
        read(outbound, "max_attempts", p, outbound_max_attempts);
        read(outbound, "helo_domain", p, outbound_helo_domain);
        read(outbound, "mail_from_domain", p, outbound_mail_from_domain);
        read(outbound, "rewrite_header_from", p, outbound_rewrite_header_from);
        if (outbound.contains("ports")) {
            const auto& ports = array(outbound.at("ports"), p + ".ports");
            outbound_ports.clear();
            for (size_t i = 0; i < ports.size(); ++i) {
                const auto port_path = index(p + ".ports", i);
                auto port = get<uint16_t>(ports[i], port_path);
                if (!port) fail(port_path, "expected nonzero port");
                outbound_ports.push_back(port);
            }
        }
        if (outbound.contains("dkim")) {
            const auto& dkim = outbound.at("dkim");
            const auto d = p + ".dkim";
            fields(dkim, d, {"enabled", "selector", "domain", "private_key_file"});
            read(dkim, "enabled", d, outbound_dkim_enabled);
            read(dkim, "selector", d, outbound_dkim_selector);
            read(dkim, "domain", d, outbound_dkim_domain);
            read(dkim, "private_key_file", d, outbound_dkim_private_key_file);
            outbound_dkim_private_key_file = resolve(base_dir, outbound_dkim_private_key_file, d + ".private_key_file");
        }
        if (outbound.contains("static_routes")) {
            const auto& routes = outbound.at("static_routes");
            const auto r = p + ".static_routes";
            if (!routes.is_object()) fail(r, "expected object");
            for (auto it = routes.begin(); it != routes.end(); ++it) {
                if (it.key().empty()) fail(r, "expected nonempty route domain");
                outbound_static_routes.emplace(it.key(), parse_route(it.value(), r + "[]", true));
            }
        }
        if (outbound.contains("default_route"))
            outbound_default_route = parse_route(outbound.at("default_route"), p + ".default_route", false);
    }

    void apply_submission_perf_mode() {
        persist_max_inflight_mails = 1000000;
        persist_min_available_memory_mb = 0;
        persist_min_db_available_connections = 0;
    }

private:
    static outbound::OutboundConfig::StaticRoute parse_route(const config_json::Json& json,
                                                             const std::string& path, bool require_host) {
        using namespace config_json;
        fields(json, path, {"host", "port"});
        outbound::OutboundConfig::StaticRoute route;
        if (require_host) route.host = nonempty(json, "host", path);
        else read(json, "host", path, route.host);
        bounded(json, "port", path, route.port, 1, 65535);
        return route;
    }
};

struct SmtpConfig : MailConfig, SubmissionConfig {
    std::vector<SmtpListenerConfig> smtp_listeners;
    std::optional<InboundSpoolConfig> inbound_spool;
    storage::SmtpStorageWriterConfig storage_writer;

    bool dnsbl_enabled = true;
    std::string helo_hostname;
    InboundAckMode inbound_ack_mode = InboundAckMode::AFTER_PERSIST;
    size_t inbound_mime_parse_limit_bytes = 1024 * 1024;
    // 超过同步预解析阈值的大邮件，投递确认后由 worker 池异步扫结构回填 sidecar；
    // 再超过本上限的极端邮件放弃回填（IMAP 端 ensure_mime_tree 仍兜底）。
    size_t inbound_mime_backfill_limit_bytes = 64ull * 1024 * 1024;
    bool reject_unauthenticated_local_sender = true;
    bool enforce_authenticated_from_match = true;
    std::vector<std::string> trusted_relay_networks;
    InboundAuthPolicy inbound_auth_policy = InboundAuthPolicy::OFF;
    std::string inbound_spf_mode = "off";
    std::string inbound_dkim_mode = "off";
    std::string inbound_dmarc_mode = "off";

    bool loadFromFile(const std::string& filename) override {
        return load_snapshot(*this, filename, "smtp", [](SmtpConfig& config, const Envelope& env) {
            config.load_smtp(env);
        });
    }

    bool validate() const override {
        if (!MailConfig::validate() || !inbound_persist_wait_timeout_ms ||
            inbound_ack_mode == InboundAckMode::AFTER_DURABLE_SPOOL ||
            (!use_database && any_ordinary_inbound_ack(inbound_ack_requires_queue))) return false;
        try {
            storage_writer.validate(storage);
        } catch (const std::invalid_argument&) {
            return false;
        }
        return true;
    }

    void show() const override {
        MailConfig::show();
        for (const auto& listener : smtp_listeners) listener.show();
        LOG_SERVER_INFO("inbound: auth={} spf={} dkim={} dmarc={}", inbound_auth_policy_to_string(inbound_auth_policy),
                        inbound_spf_mode, inbound_dkim_mode, inbound_dmarc_mode);
        LOG_SERVER_INFO("outbound: helo_domain={} dkim={}", outbound_helo_domain, outbound_dkim_enabled);
    }

    void apply_perf_mode() {
        MailConfig::apply_perf_mode();
        apply_submission_perf_mode();
        dnsbl_enabled = false;
    }

    bool has_inbound_ack_overrides() const {
        return std::any_of(smtp_listeners.begin(), smtp_listeners.end(), [](const auto& listener) {
            return listener.inbound_ack_override.has_value();
        });
    }

    template<class Predicate>
    bool any_ordinary_inbound_ack(Predicate predicate) const {
        if (smtp_listeners.empty()) return predicate(inbound_ack_mode);
        for (const auto& listener : smtp_listeners)
            if (!listener.uses_inbound_spool() && predicate(listener.effective_ack(inbound_ack_mode))) return true;
        return false;
    }

    bool all_ordinary_inbound_ack_wait_for_db() const {
        return !any_ordinary_inbound_ack([](auto mode) { return !inbound_ack_waits_for_persistence(mode); });
    }

private:
    void load_smtp(const Envelope& env) {
        using namespace config_json;
        const auto& json = env.section;
        const std::string path = "smtp";
        fields(json, path, {"inbound_ack_mode", "inbound_spool", "storage_writer", "dnsbl_enabled", "helo_hostname",
                            "inbound_mime_parse_limit_bytes", "inbound_mime_backfill_limit_bytes",
                            "reject_unauthenticated_local_sender",
                            "enforce_authenticated_from_match", "trusted_relay_networks", "inbound_auth_policy",
                            "inbound_spf_mode", "inbound_dkim_mode", "inbound_dmarc_mode",
                            "outbound", "external_delivery_enabled", "smtp_daily_send_limit",
                            "inbound_persist_wait_timeout_ms", "persist_max_inflight_mails", "persist_min_available_memory_mb",
                            "persist_min_db_available_connections"});
        const auto mode = required<std::string>(json, "inbound_ack_mode", path);
        if (mode == "after_persist") inbound_ack_mode = InboundAckMode::AFTER_PERSIST;
        else if (mode == "after_enqueue") inbound_ack_mode = InboundAckMode::AFTER_ENQUEUE;
        else if (mode == "after_memory_enqueue") inbound_ack_mode = InboundAckMode::AFTER_MEMORY_ENQUEUE;
        else if (mode == "after_db_publish") inbound_ack_mode = InboundAckMode::AFTER_DB_PUBLISH;
        else fail(path + ".inbound_ack_mode", "expected after_persist, after_enqueue, after_memory_enqueue or after_db_publish");

        load_submission(json, path, env.base_dir);
        if (json.contains("inbound_spool")) {
            const auto& spool = json.at("inbound_spool");
            const auto p = path + ".inbound_spool";
            fields(spool, p, {"journal_root", "journal_uuid", "write_source", "mariadb_writer_uuid"});
            inbound_spool = InboundSpoolConfig{
                resolve(env.base_dir, nonempty(spool, "journal_root", p), p + ".journal_root"),
                nonempty(spool, "journal_uuid", p), nonempty(spool, "write_source", p), {}};
            read(spool, "mariadb_writer_uuid", p, inbound_spool->mariadb_writer_uuid);
        }
        if (json.contains("storage_writer"))
            storage_writer = storage::SmtpStorageWriterConfig::from_json(json.at("storage_writer"));
        storage_writer.validate(storage);
        if (json.contains("inbound_auth_policy"))
            inbound_auth_policy = config_detail::auth_policy(required<std::string>(json, "inbound_auth_policy", path),
                                                              path + ".inbound_auth_policy");
#define MAIL_READ_SMTP(field) read(json, #field, path, field)
        MAIL_READ_SMTP(dnsbl_enabled);
        MAIL_READ_SMTP(helo_hostname);
        MAIL_READ_SMTP(inbound_mime_parse_limit_bytes);
        MAIL_READ_SMTP(inbound_mime_backfill_limit_bytes);
        MAIL_READ_SMTP(reject_unauthenticated_local_sender);
        MAIL_READ_SMTP(enforce_authenticated_from_match);
        MAIL_READ_SMTP(trusted_relay_networks);
        MAIL_READ_SMTP(inbound_spf_mode);
        MAIL_READ_SMTP(inbound_dkim_mode);
        MAIL_READ_SMTP(inbound_dmarc_mode);
#undef MAIL_READ_SMTP
        trusted_relay_networks.erase(std::remove(trusted_relay_networks.begin(), trusted_relay_networks.end(), ""),
                                     trusted_relay_networks.end());
        for (size_t i = 0; i < env.listeners.size(); ++i) {
            const auto listener_path = index("listeners", i);
            auto listener = config_detail::smtp_listener(env.listeners[i], listener_path);
            add_listener(listener, listener_path);
            if (!use_database && inbound_ack_requires_queue(listener.effective_ack(inbound_ack_mode)))
                fail(listener.inbound_ack_override ? listener_path + ".inbound_ack_mode" : path + ".inbound_ack_mode",
                     "requires resources.use_database=true");
            smtp_listeners.push_back(std::move(listener));
        }
    }
};

struct ImapConfig : MailConfig {
    uint32_t idle_poll_interval_ms = 1000;

    bool loadFromFile(const std::string& filename) override {
        return load_snapshot(*this, filename, "imap", [](ImapConfig& config, const Envelope& env) {
            config_json::fields(env.section, "imap", {"idle_poll_interval_ms"});
            config_json::read(env.section, "idle_poll_interval_ms", "imap", config.idle_poll_interval_ms);
            config.idle_poll_interval_ms = std::clamp(config.idle_poll_interval_ms, 200u, 60000u);
            config.load_transport_listeners(env.listeners);
        });
    }
};

struct Pop3Config : MailConfig {
    bool loadFromFile(const std::string& filename) override {
        return load_snapshot(*this, filename, "pop3", [](Pop3Config& config, const Envelope& env) {
            config_json::fields(env.section, "pop3", {});
            config.load_transport_listeners(env.listeners);
        });
    }
};

struct WebmailConfig : MailConfig, SubmissionConfig {
    uint16_t webmail_node_id = 1;
    bool secure_cookie = false;
    std::string auth_origin;

    bool loadFromFile(const std::string& filename) override {
        return load_snapshot(*this, filename, "webmail", [](WebmailConfig& config, const Envelope& env) {
            using namespace config_json;
            fields(env.section, "webmail", {"webmail_node_id", "secure_cookie", "auth_origin", "outbound",
                                            "external_delivery_enabled", "smtp_daily_send_limit",
                                            "inbound_persist_wait_timeout_ms", "persist_max_inflight_mails",
                                            "persist_min_available_memory_mb", "persist_min_db_available_connections"});
            bounded(env.section, "webmail_node_id", "webmail", config.webmail_node_id, 0, 1023);
            read(env.section, "secure_cookie", "webmail", config.secure_cookie);
            read(env.section, "auth_origin", "webmail", config.auth_origin);
            if (!config_detail::valid_webmail_auth_origin(config.auth_origin))
                fail("webmail.auth_origin", "expected a single HTTP(S) origin without a path");
            config.load_submission(env.section, "webmail", env.base_dir);
            config.load_transport_listeners(env.listeners);
        });
    }

    bool validate() const override {
        return MailConfig::validate() && inbound_persist_wait_timeout_ms != 0 && webmail_node_id <= 1023 &&
               config_detail::valid_webmail_auth_origin(auth_origin);
    }

    void apply_perf_mode() {
        MailConfig::apply_perf_mode();
        apply_submission_perf_mode();
    }
};

} // namespace mail_system
#endif
