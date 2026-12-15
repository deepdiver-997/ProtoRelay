#ifndef MAIL_SYSTEM_APPLICATION_SERVER_CONFIG_H
#define MAIL_SYSTEM_APPLICATION_SERVER_CONFIG_H

#include "framework/server_config_base.h"
#include "framework/log/log_macros.h"
#include "framework/db/db_pool_config.h"
// Mail-specific configuration composes framework runtime settings and mail policies.
#include "mail_system/back/algorithm/snow.h"
#include "mail_system/back/mailServer/outbound/outbound_config.h"
#include "mail_system/back/storage/storage_config.h"
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <cstdint>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mail_system {

// 框架类型向后兼容
using pr::ListenerType;
using pr::ListenerConfig;
using pr::listener_type_to_string;
using pr::listener_type_from_string;
using pr::InboundAuthPolicy;

// 邮件特有枚举 (不属于框架通用配置)
enum class InboundAckMode : int {
    AFTER_PERSIST = 0, AFTER_ENQUEUE = 1, AFTER_MEMORY_ENQUEUE = 2, AFTER_DB_PUBLISH = 3,
    AFTER_DURABLE_SPOOL = 4,
};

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

inline InboundAckMode inbound_ack_mode_from_string(const std::string& s) {
    if (s == "after_persist") return InboundAckMode::AFTER_PERSIST;
    if (s == "after_enqueue") return InboundAckMode::AFTER_ENQUEUE;
    if (s == "after_memory_enqueue") return InboundAckMode::AFTER_MEMORY_ENQUEUE;
    if (s == "after_db_publish") return InboundAckMode::AFTER_DB_PUBLISH;
    throw std::invalid_argument("inbound_ack_mode must be after_persist, after_enqueue, after_memory_enqueue or after_db_publish");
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

// InboundAuthPolicy 转换函数
inline const char* inbound_auth_policy_to_string(InboundAuthPolicy p) {
    switch (p) {
    case InboundAuthPolicy::AUTO: return "auto";
    case InboundAuthPolicy::ON:   return "on";
    case InboundAuthPolicy::OFF:
    default: return "off";
    }
}

inline InboundAuthPolicy inbound_auth_policy_from_string(const std::string& s) {
    if (s == "auto") return InboundAuthPolicy::AUTO;
    if (s == "on")   return InboundAuthPolicy::ON;
    return InboundAuthPolicy::OFF;
}

enum class SmtpSpoolRole { local_inbound, trusted_relay, authenticated_submission };

// 扩展的 ListenerConfig —— 在框架基类基础上增加邮件特有字段
struct MailListenerConfig : public pr::ListenerConfig {
    std::string spf_mode   = "off";
    std::string dkim_mode  = "off";
    std::string dmarc_mode = "off";
    std::optional<InboundAckMode> inbound_ack_override;
    SmtpSpoolRole spool_role = SmtpSpoolRole::local_inbound;

    bool uses_inbound_spool() const { return inbound_ack_override == InboundAckMode::AFTER_DURABLE_SPOOL; }
    InboundAckMode effective_ack(InboundAckMode fallback) const { return inbound_ack_override.value_or(fallback); }

    void show() const {
        LOG_SERVER_INFO("  [{}:{}] auth={} spf={} dkim={} dmarc={}",
                        pr::listener_type_to_string(type), port,
                        inbound_auth_policy_to_string(auth_policy),
                        spf_mode, dkim_mode, dmarc_mode);
    }

    static MailListenerConfig from_json(const nlohmann::json& item) {
        MailListenerConfig lc;
        lc.type   = pr::listener_type_from_string(item.value("type", "tcp"));
        lc.port   = static_cast<uint16_t>(item.value("port", 0));
        lc.auth_policy = inbound_auth_policy_from_string(item.value("auth_policy", "off"));
        lc.advertise_starttls = item.value("advertise_starttls", true);
        const bool legacy_spool = item.value("inbound_spool", false);
        if (item.contains("inbound_ack_mode")) {
            const auto mode = item.at("inbound_ack_mode").get<std::string>();
            if (mode == "after_memory_enqueue") lc.inbound_ack_override = InboundAckMode::AFTER_MEMORY_ENQUEUE;
            else if (mode == "after_db_publish") lc.inbound_ack_override = InboundAckMode::AFTER_DB_PUBLISH;
            else if (mode == "after_durable_spool") lc.inbound_ack_override = InboundAckMode::AFTER_DURABLE_SPOOL;
            else throw std::invalid_argument("listener inbound_ack_mode must be after_memory_enqueue, after_db_publish or after_durable_spool");
            if (item.contains("inbound_spool") && legacy_spool != lc.uses_inbound_spool())
                throw std::invalid_argument("listener inbound_ack_mode conflicts with inbound_spool");
        } else if (legacy_spool) {
            lc.inbound_ack_override = InboundAckMode::AFTER_DURABLE_SPOOL;
        }
        if (item.contains("spool_role")) {
            if (!lc.uses_inbound_spool()) throw std::invalid_argument("spool_role requires after_durable_spool");
            const auto role = item.at("spool_role").get<std::string>();
            if (role == "trusted_relay") lc.spool_role = SmtpSpoolRole::trusted_relay;
            else if (role == "authenticated_submission") lc.spool_role = SmtpSpoolRole::authenticated_submission;
            else if (role != "local_inbound") throw std::invalid_argument("unknown listener spool_role");
        }
        if (lc.inbound_ack_override) {
            const auto type = item.value("type", std::string("tcp"));
            if (!item.contains("port") || !item.at("port").is_number_integer() || !lc.port ||
                item.at("port").get<uint64_t>() != lc.port || (type != "tcp" && type != "ssl"))
                throw std::invalid_argument("listener inbound_ack_mode requires a valid TCP/TLS port");
            const auto required = lc.spool_role == SmtpSpoolRole::authenticated_submission ? "on" : "off";
            if (lc.uses_inbound_spool() && item.value("auth_policy", "") != required)
                throw std::invalid_argument("inbound_spool auth_policy does not match spool_role");
        }
        lc.spf_mode   = item.value("spf_mode", "off");
        lc.dkim_mode  = item.value("dkim_mode", "off");
        lc.dmarc_mode = item.value("dmarc_mode", "off");
        return lc;
    }
};

struct InboundSpoolConfig {
    std::string journal_root;
    std::string journal_uuid;
    std::string write_source;
    std::string mariadb_writer_uuid;
};

// ============================================================
// 分片路由配置
// ============================================================
struct ShardRouterConfig {
    std::string type = "hash";           // "hash" / "table" / "static"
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
    };
    std::vector<ShardEntry> shards;

    bool loadFromJson(const std::string& filename) {
        std::ifstream f(filename);
        if (!f.is_open()) return false;
        nlohmann::json j;
        f >> j;

        type            = j.value("type", type);
        table_name      = j.value("table_name", table_name);
        email_column    = j.value("email_column", email_column);
        shard_column    = j.value("shard_column", shard_column);
        shard_count     = j.value("shard_count", shard_count);
        cache_capacity  = j.value("cache_capacity", cache_capacity);
        default_shard   = j.value("default_shard", default_shard);

        if (j.contains("mappings") && j["mappings"].is_array()) {
            static_mappings.clear();
            for (auto& m : j["mappings"]) {
                static_mappings.emplace_back(m.value("domain", ""), m.value("shard", 0));
            }
        }

        if (j.contains("shards") && j["shards"].is_array()) {
            shards.clear();
            for (auto& s : j["shards"]) {
                ShardEntry e;
                e.db_config_file = s.value("db_config_file", "");
                e.storage_root   = s.value("storage_root", "");
                shards.push_back(e);
            }
        }

        return true;
    }
};

// ============================================================
// ServerConfig — 邮件服务器配置 (继承框架 ServerConfig)
// ============================================================
struct ServerConfig : public pr::ServerConfig {
    // 扩展的监听器 (取代基类的 ListenerConfig)
    std::vector<MailListenerConfig> mail_listeners;
    std::optional<InboundSpoolConfig> inbound_spool;

    bool use_database;
    pr::DBPoolConfig db_pool_config;

    bool dnsbl_enabled;
    bool perf_mode;

    // Process-wide Snowflake identity, immutable after startup.
    uint16_t snowflake_worker_id = 0;
    uint16_t snowflake_datacenter_id = 0;
    bool snowflake_identity_explicit = false;

    std::pair<uint16_t, uint16_t> snowflake_identity() const {
        return {snowflake_worker_id, snowflake_datacenter_id};
    }

    void inherit_snowflake_identity(const ServerConfig& other) {
        if (!snowflake_identity_explicit) {
            snowflake_worker_id = other.snowflake_worker_id;
            snowflake_datacenter_id = other.snowflake_datacenter_id;
        }
    }

    std::string router_type;
    std::string router_config_file;
    ShardRouterConfig router_config;

    storage::StorageConfig storage;
    std::string storage_provider;
    std::string mail_storage_path;
    std::string attachment_storage_path;
    std::vector<std::string> distributed_storage_roots;
    size_t distributed_storage_replica_count;
    std::string hdfs_endpoint;
    std::string hdfs_base_path;
    std::string hdfs_user;
    uint32_t hdfs_timeout_ms;
    size_t hdfs_replication;

    std::string s3_endpoint;
    std::string s3_bucket;
    std::string s3_access_key;
    std::string s3_secret_key;
    std::string s3_region;
    uint32_t s3_timeout_ms;
    bool s3_use_path_style;

    std::string system_name;
    std::string system_domain;
    std::string helo_hostname;  // 入站 EHLO 响应首行主机名（RFC 5321：必须为服务器自身域名，非回显客户端）
    std::vector<uint16_t> outbound_ports;
    size_t outbound_max_attempts;
    uint32_t outbound_poll_busy_sleep_ms;
    uint32_t outbound_poll_backoff_base_ms;
    uint32_t outbound_poll_backoff_max_ms;
    uint32_t outbound_poll_backoff_shift_cap;

    InboundAckMode inbound_ack_mode;
    uint32_t inbound_persist_wait_timeout_ms;
    size_t inbound_mime_parse_limit_bytes;  // MIME eager 解析阈值：超过则跳过，交给 IMAP lazy 解析
    size_t persist_max_inflight_mails;
    size_t persist_min_available_memory_mb;
    size_t persist_min_db_available_connections;

    std::string outbound_helo_domain;
    std::string outbound_mail_from_domain;
    bool outbound_rewrite_header_from;
    bool outbound_dkim_enabled;
    std::string outbound_dkim_selector;
    std::string outbound_dkim_domain;
    std::string outbound_dkim_private_key_file;

    // 静态路由：domain → { host, port }，跳过 DNS 直接连
    std::unordered_map<std::string, outbound::OutboundConfig::StaticRoute> outbound_static_routes;

    // catch-all 兜底路由：static_routes 无逐域命中时外投发往该 host（跳过 DNS MX）。
    // 默认空 = 原行为（对域名做 DNS MX）。供边缘中继跳（阿里云 → RackNerd）用。
    outbound::OutboundConfig::StaticRoute outbound_default_route;

    // 外部投递开关：false 时认证客户端（465/587 提交）对外部域收件人 RCPT 直接 550
    // （内部投递不受影响；未认证 25 端口 MTA 入站本来就禁中继）
    bool external_delivery_enabled;

    // 本域发件人边界防伪造：未认证且不在 trusted_relay_networks 的会话（公网 25
    // 直连）出现本域信封发件人（MAIL FROM）或本域 From: 头 → 550 确定性拒绝，
    // 不依赖 DNS。合法本域邮件只走认证提交 / webmail / 信任中继三种入口。
    // 键缺省 = true。
    bool reject_unauthenticated_local_sender;

    // 认证提交的 From: 头地址必须等于认证账号地址（大小写不敏感精确匹配），
    // 否则 550 丢弃。键缺省 = true。
    bool enforce_authenticated_from_match;

    // 信任中继网段：命中来源 IP 的未认证 25 端口会话可中继任意收件人（跳过
    // relay-denied 与本地用户校验）。条目为精确 IP 或 IPv4 CIDR（"120.24.169.213"、"10.0.0.0/8"）。
    // 用于边缘中继拓扑：上游 MTA（阿里云）投递到中继（RackNerd）的信任跳。
    std::vector<std::string> trusted_relay_networks;

    InboundAuthPolicy inbound_auth_policy;
    // 每日发信配额：认证账号（465/587 提交）当日可发送上限，0 = 不限。
    // MAIL FROM 时条件 UPDATE users.sent_today 原子占用，超限 550 拒收。
    int smtp_daily_send_limit;
    std::string inbound_spf_mode;
    std::string inbound_dkim_mode;
    std::string inbound_dmarc_mode;
    uint32_t inbound_auth_timeout_ms;

    ServerConfig()
        : use_database(false)
        , dnsbl_enabled(true)
        , perf_mode(false)
        , router_type("hash")
        , storage_provider("local")
        , distributed_storage_replica_count(1)
        , hdfs_endpoint("http://127.0.0.1:9870")
        , hdfs_base_path("/mail-system")
        , hdfs_user("hdfs")
        , hdfs_timeout_ms(5000)
        , hdfs_replication(1)
        , s3_endpoint("http://127.0.0.1:9000")
        , s3_bucket("protorelay")
        , s3_access_key("minioadmin")
        , s3_secret_key("minioadmin")
        , s3_region("us-east-1")
        , s3_timeout_ms(5000)
        , s3_use_path_style(true)
        , system_name("mail-system")
        , system_domain("example.com")
        , helo_hostname("")
        , outbound_ports({25, 587, 465})
        , outbound_max_attempts(8)
        , outbound_poll_busy_sleep_ms(20)
        , outbound_poll_backoff_base_ms(50)
        , outbound_poll_backoff_max_ms(1200)
        , outbound_poll_backoff_shift_cap(6)
        , inbound_ack_mode(InboundAckMode::AFTER_PERSIST)
        , inbound_persist_wait_timeout_ms(5000)
        , inbound_mime_parse_limit_bytes(1024 * 1024)
        , persist_max_inflight_mails(2048)
        , persist_min_available_memory_mb(256)
        , persist_min_db_available_connections(1)
        , outbound_helo_domain("outbound.local")
        , outbound_rewrite_header_from(true)
        , outbound_dkim_enabled(false)
        , outbound_dkim_selector("default")
        , external_delivery_enabled(true)
        , reject_unauthenticated_local_sender(true)
        , enforce_authenticated_from_match(true)
        , inbound_auth_policy(InboundAuthPolicy::OFF)
        , smtp_daily_send_limit(0)
        , inbound_spf_mode("off")
        , inbound_dkim_mode("off")
        , inbound_dmarc_mode("off")
        , inbound_auth_timeout_ms(30000)
    {}

    void show() const {
        LOG_SERVER_INFO("address={} io_threads={} worker_threads={} maxConn={} use_db={} domain={}",
                        address, io_thread_count, worker_thread_count, maxConnections,
                        use_database, system_domain);
        for (auto& l : mail_listeners) l.show();
        LOG_SERVER_INFO("router: type={} shards={} cert={} key={}",
                        router_type, router_config.shard_count,
                        certFile.empty() ? "(none)" : certFile,
                        keyFile.empty() ? "(none)" : keyFile);
        LOG_SERVER_INFO("inbound: auth={} spf={} dkim={} dmarc={} intrusion={} metrics={}",
                        inbound_auth_policy_to_string(inbound_auth_policy),
                        inbound_spf_mode, inbound_dkim_mode, inbound_dmarc_mode,
                        intrusion_detection_enabled, metrics_enabled);
        LOG_SERVER_INFO("outbound: helo_domain={} dkim={}",
                        outbound_helo_domain, outbound_dkim_enabled);
    }

    bool validate() const override {
        if (!pr::ServerConfig::validate()) return false;
        if (mail_listeners.empty()) { LOG_SERVER_ERROR("Error: at least one listener required"); return false; }
        if (inbound_persist_wait_timeout_ms == 0) {
            LOG_SERVER_ERROR("Error: inbound_persist_wait_timeout_ms 0"); return false;
        }
        if (storage_provider == "distributed" && distributed_storage_roots.empty()) {
            LOG_SERVER_ERROR("Error: distributed needs roots"); return false;
        }
        return true;
    }

    bool has_inbound_ack_overrides() const {
        for (const auto& listener : mail_listeners)
            if (listener.inbound_ack_override) return true;
        return false;
    }

    template<class Predicate>
    bool any_ordinary_inbound_ack(Predicate predicate) const {
        if (mail_listeners.empty()) return predicate(inbound_ack_mode);
        for (const auto& listener : mail_listeners)
            if (!listener.uses_inbound_spool() && predicate(listener.effective_ack(inbound_ack_mode))) return true;
        return false;
    }

    bool all_ordinary_inbound_ack_wait_for_db() const {
        return !any_ordinary_inbound_ack([](auto mode) { return !inbound_ack_waits_for_persistence(mode); });
    }

    bool loadFromFile(const std::string& filename) override {
        std::ifstream config_file(filename);
        if (!config_file.is_open()) {
            LOG_SERVER_ERROR("Failed to open config: {}", filename);
            return false;
        }
        nlohmann::json j;
        config_file >> j;
        std::string base_dir = std::filesystem::path(filename).parent_path().string();

        const bool has_worker = j.contains("snowflake_worker_id");
        const bool has_datacenter = j.contains("snowflake_datacenter_id");
        if (has_worker != has_datacenter)
            throw std::invalid_argument("snowflake_worker_id and snowflake_datacenter_id must be set together");
        const auto parse_snowflake_id = [&](const char* name) -> uint16_t {
            const auto& value = j.at(name);
            // Use the full unsigned width: negative integers convert to values
            // above MAX_ID, and large positive integers must not narrow first.
            if (!value.is_number_integer() || value.get<uint64_t>() > algorithm::SnowflakeGenerator::MAX_ID)
                throw std::invalid_argument(std::string(name) + " must be an integer in 0..31");
            return value.get<uint16_t>();
        };
        const uint16_t worker_id = has_worker ? parse_snowflake_id("snowflake_worker_id") : 0;
        const uint16_t datacenter_id = has_datacenter ? parse_snowflake_id("snowflake_datacenter_id") : 0;

        // 1. 加载 framework 级字段
        pr::ServerConfig::loadFromJson(j, base_dir);

        // 2. 加载邮件特有 listeners (覆盖基类的 listeners)
        if (j.contains("listeners") && j["listeners"].is_array()) {
            mail_listeners.clear();
            listeners.clear();
            for (auto& item : j["listeners"]) {
                auto lc = MailListenerConfig::from_json(item);
                if (lc.port != 0) {
                    mail_listeners.push_back(lc);
                    listeners.push_back(lc);  // MailListenerConfig → pr::ListenerConfig slice
                }
            }
        }

        inbound_spool.reset();
        if (j.contains("inbound_spool")) {
            const auto& spool = j.at("inbound_spool");
            inbound_spool = InboundSpoolConfig{
                resolve_path(filename, spool.at("journal_root").get<std::string>()),
                spool.at("journal_uuid").get<std::string>(),
                spool.at("write_source").get<std::string>(),
                spool.value("mariadb_writer_uuid", std::string{})};
        }

        // 3. 加载邮件特有字段
        use_database = j.value("use_database", use_database);
        if (use_database) {
            std::string db_file = resolve_path(filename, j.value("db_config_file", ""));
            db_pool_config.loadFromJson(db_file);
        }
        dnsbl_enabled     = j.value("dnsbl_enabled", dnsbl_enabled);
        perf_mode         = j.value("perf_mode", perf_mode);
        router_type       = j.value("router_type", router_type);
        router_config_file = resolve_path(filename, j.value("router_config_file", ""));
        if (!router_config_file.empty() && std::filesystem::exists(router_config_file)) {
            router_config.loadFromJson(router_config_file);
        } else {
            router_config.type = router_type;
            router_config.shard_count = 1;
        }

        if (j.contains("storage") && j["storage"].is_object()) {
            storage = storage::StorageConfig::from_json(j["storage"], base_dir);
        }

        system_name           = j.value("system_name", system_name);
        system_domain         = j.value("system_domain", system_domain);
        helo_hostname         = j.value("helo_hostname", helo_hostname);
        outbound_helo_domain  = j.value("outbound_helo_domain", outbound_helo_domain);
        outbound_mail_from_domain = j.value("outbound_mail_from_domain", outbound_mail_from_domain);
        outbound_rewrite_header_from = j.value("outbound_rewrite_header_from", outbound_rewrite_header_from);
        outbound_dkim_enabled = j.value("outbound_dkim_enabled", outbound_dkim_enabled);
        outbound_dkim_selector  = j.value("outbound_dkim_selector", outbound_dkim_selector);
        outbound_dkim_domain    = j.value("outbound_dkim_domain", outbound_dkim_domain);
        outbound_dkim_private_key_file = resolve_path(filename,
            j.value("outbound_dkim_private_key_file", outbound_dkim_private_key_file));
        outbound_max_attempts  = j.value("outbound_max_attempts", outbound_max_attempts);
        external_delivery_enabled = j.value("external_delivery_enabled", external_delivery_enabled);
        reject_unauthenticated_local_sender =
            j.value("reject_unauthenticated_local_sender", reject_unauthenticated_local_sender);
        enforce_authenticated_from_match =
            j.value("enforce_authenticated_from_match", enforce_authenticated_from_match);
        if (j.contains("trusted_relay_networks") && j["trusted_relay_networks"].is_array()) {
            trusted_relay_networks.clear();
            for (auto& n : j["trusted_relay_networks"])
                if (n.is_string() && !n.get<std::string>().empty())
                    trusted_relay_networks.push_back(n.get<std::string>());
        }
        outbound_poll_busy_sleep_ms  = j.value("outbound_poll_busy_sleep_ms", outbound_poll_busy_sleep_ms);
        outbound_poll_backoff_base_ms= j.value("outbound_poll_backoff_base_ms", outbound_poll_backoff_base_ms);
        outbound_poll_backoff_max_ms = j.value("outbound_poll_backoff_max_ms", outbound_poll_backoff_max_ms);
        outbound_poll_backoff_shift_cap= j.value("outbound_poll_backoff_shift_cap", outbound_poll_backoff_shift_cap);

        // 嵌套 outbound { ... } 块（实际配置文件如 config/smtpsConfig.json 用此风格）
        // 这里覆盖上面平铺字段并解析 static_routes（平铺字段没有对应物）。
        if (j.contains("outbound") && j["outbound"].is_object()) {
            auto& ob = j["outbound"];
            outbound_helo_domain = ob.value("helo_domain", outbound_helo_domain);
            outbound_mail_from_domain = ob.value("mail_from_domain", outbound_mail_from_domain);
            outbound_rewrite_header_from = ob.value("rewrite_header_from", outbound_rewrite_header_from);
            outbound_max_attempts = ob.value("max_attempts", outbound_max_attempts);
            if (ob.contains("ports") && ob["ports"].is_array()) {
                outbound_ports.clear();
                for (auto& p : ob["ports"])
                    if (p.is_number_unsigned() && p.get<uint32_t>() <= 65535)
                        outbound_ports.push_back(static_cast<uint16_t>(p.get<uint32_t>()));
            }
            if (ob.contains("dkim") && ob["dkim"].is_object()) {
                auto& d = ob["dkim"];
                outbound_dkim_enabled = d.value("enabled", outbound_dkim_enabled);
                outbound_dkim_selector = d.value("selector", outbound_dkim_selector);
                outbound_dkim_domain   = d.value("domain", outbound_dkim_domain);
                outbound_dkim_private_key_file = resolve_path(filename,
                    d.value("private_key_file", outbound_dkim_private_key_file));
            }
            // static_routes: {"b.local": {"host": "127.0.0.1", "port": 10026}, ...}
            if (ob.contains("static_routes") && ob["static_routes"].is_object()) {
                outbound_static_routes.clear();
                for (auto it = ob["static_routes"].begin();
                     it != ob["static_routes"].end(); ++it) {
                    if (!it.value().is_object()) continue;
                    outbound::OutboundConfig::StaticRoute r;
                    r.host = it.value().value("host", std::string());
                    r.port = static_cast<uint16_t>(it.value().value("port", 25));
                    if (!r.host.empty()) outbound_static_routes[it.key()] = r;
                }
            }
            // default_route: {"host": "...", "port": 25} — catch-all 兜底路由（跳过 DNS MX）
            if (ob.contains("default_route") && ob["default_route"].is_object()) {
                auto& dr = ob["default_route"];
                outbound_default_route.host = dr.value("host", std::string());
                outbound_default_route.port = static_cast<uint16_t>(
                    dr.value("port", outbound_default_route.port));
            }
        }

        inbound_ack_mode = inbound_ack_mode_from_string(
            j.value("inbound_ack_mode", std::string(inbound_ack_mode_to_string(inbound_ack_mode))));
        if (any_ordinary_inbound_ack(inbound_ack_requires_queue) && !use_database)
            throw std::invalid_argument("after_memory_enqueue and after_db_publish require use_database=true");
        inbound_persist_wait_timeout_ms = j.value("inbound_persist_wait_timeout_ms", inbound_persist_wait_timeout_ms);
        inbound_mime_parse_limit_bytes = j.value("inbound_mime_parse_limit_bytes", inbound_mime_parse_limit_bytes);
        persist_max_inflight_mails      = j.value("persist_max_inflight_mails", persist_max_inflight_mails);
        persist_min_available_memory_mb = j.value("persist_min_available_memory_mb", persist_min_available_memory_mb);
        persist_min_db_available_connections = j.value("persist_min_db_available_connections", persist_min_db_available_connections);

        inbound_auth_policy = inbound_auth_policy_from_string(
            j.value("inbound_auth_policy", std::string(inbound_auth_policy_to_string(inbound_auth_policy))));
        smtp_daily_send_limit = j.value("smtp_daily_send_limit", smtp_daily_send_limit);
        inbound_spf_mode   = j.value("inbound_spf_mode", inbound_spf_mode);
        inbound_dkim_mode  = j.value("inbound_dkim_mode", inbound_dkim_mode);
        inbound_dmarc_mode = j.value("inbound_dmarc_mode", inbound_dmarc_mode);
        inbound_auth_timeout_ms = j.value("inbound_auth_timeout_ms", inbound_auth_timeout_ms);


        if (j.contains("outbound_ports") && j["outbound_ports"].is_array()) {
            outbound_ports.clear();
            for (auto& p : j["outbound_ports"])
                if (p.is_number_unsigned() && p.get<uint32_t>() <= 65535)
                    outbound_ports.push_back(static_cast<uint16_t>(p.get<uint32_t>()));
        }

        if (j.contains("distributed_storage_roots") && j["distributed_storage_roots"].is_array()) {
            distributed_storage_roots.clear();
            for (auto& item : j["distributed_storage_roots"]) {
                if (!item.is_string()) continue;
                auto p = resolve_path(filename, item.get<std::string>());
                if (!p.empty()) distributed_storage_roots.push_back(p);
            }
        }
        distributed_storage_replica_count = j.value("distributed_storage_replica_count", distributed_storage_replica_count);
        hdfs_endpoint   = j.value("hdfs_endpoint", hdfs_endpoint);
        hdfs_base_path  = j.value("hdfs_base_path", hdfs_base_path);
        hdfs_user       = j.value("hdfs_user", hdfs_user);
        hdfs_timeout_ms = j.value("hdfs_timeout_ms", hdfs_timeout_ms);
        hdfs_replication= j.value("hdfs_replication", hdfs_replication);

        s3_endpoint       = j.value("s3_endpoint", s3_endpoint);
        s3_bucket         = j.value("s3_bucket", s3_bucket);
        s3_access_key     = j.value("s3_access_key", s3_access_key);
        s3_secret_key     = j.value("s3_secret_key", s3_secret_key);
        s3_region         = j.value("s3_region", s3_region);
        s3_timeout_ms     = j.value("s3_timeout_ms", s3_timeout_ms);
        s3_use_path_style = j.value("s3_use_path_style", s3_use_path_style);

        snowflake_worker_id = worker_id;
        snowflake_datacenter_id = datacenter_id;
        snowflake_identity_explicit = has_worker;
        if (perf_mode) apply_perf_mode();
        return true;
    }

    void apply_perf_mode() {
        maxConnections               = 100000;
        persist_max_inflight_mails   = 1000000;
        persist_min_available_memory_mb = 0;
        persist_min_db_available_connections = 0;
        dnsbl_enabled                = false;
        intrusion_detection_enabled  = false;
    }

    bool saveToFile(const std::string&) const { return true; }
};

} // namespace mail_system
#endif
