#pragma once

#include "mail_system/back/persist_storage/smtp_durable_spool.h"
#include "mail_system/back/server_config.h"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace mail_system {

struct SmtpDurableExperiment {
    std::filesystem::path journal;
    std::filesystem::path body_root;
    std::filesystem::path db_datadir;
    std::vector<std::string> recipients;
    std::string_view hold;
    std::size_t batch = 0;
    std::size_t connections = 1;
    persist_storage::SmtpSpoolOptions spool;
    bool routed = false;
};

// Called before DB bootstrap, then again when constructing the SMTP service.
// This is only an isolated experiment, not an inbound_ack_mode for production.
inline std::optional<SmtpDurableExperiment> read_smtp_durable_experiment(const SmtpConfig& cfg) {
    const auto* legacy_root = std::getenv("PROTORELAY_SMTP_DURABLE_ROOT");
    const auto* routed_root = std::getenv("PROTORELAY_SMTP_DURABLE_ROUTED_ROOT");
    const bool legacy = legacy_root && *legacy_root;
    const bool routed = routed_root && *routed_root;
    if (!legacy && !routed) return std::nullopt;
    if (legacy && routed) throw std::invalid_argument("SMTP durable spool fixture profiles are mutually exclusive");
#ifndef ENABLE_LOCAL_SEGMENT_STORAGE
    (void)cfg;
    throw std::invalid_argument("SMTP durable spool requires ENABLE_LOCAL_SEGMENT_STORAGE");
#else
    const auto* requested = routed ? routed_root : legacy_root;
    namespace fs = std::filesystem;
    const auto get = [](const char* key) -> std::string_view {
        const auto* value = std::getenv(key);
        return value ? value : "";
    };
    const auto fail = [] { throw std::invalid_argument("SMTP durable spool requires the isolated loopback fixture"); };
    constexpr std::string_view label = "mail_agent_";
    const auto schema = get("AGENT_DB");
    const auto index = schema.substr(0, label.size()) == label ? schema.substr(label.size()) : std::string_view{};
    const auto port_base = get("AGENT_PORT_BASE");
    if (port_base.empty() || get("AGENT_TMP_ROOT").empty() || get("PROTORELAY_SMTP_DURABLE_DB_DATADIR").empty()) fail();
    unsigned base = 0;
    const auto port_end = port_base.data() + port_base.size();
    const auto parsed = std::from_chars(port_base.data(), port_end, base);
    if (index.empty() || index.front() == '0' || !std::all_of(index.begin(), index.end(), [](char c) {
            return c >= '0' && c <= '9';
        }) || parsed.ec != std::errc{} || parsed.ptr != port_end || base < 20000 || base > 65400) fail();

    const auto& db = cfg.db_pool_config;
    const auto& router = cfg.router_config;
    const auto& segment = cfg.storage.local_segment;
    const auto& writer = cfg.storage_writer;
    if (cfg.address != "127.0.0.1" || cfg.io_backend != "asio" || !cfg.perf_mode || !cfg.use_database ||
        cfg.inbound_ack_mode != InboundAckMode::AFTER_PERSIST || cfg.external_delivery_enabled ||
        !cfg.trusted_relay_networks.empty() || router.shard_count != 1 ||
        (!router.shards.empty() && (!router.shards.front().storage_root.empty() ||
                                    !router.shards.front().db_config_file.empty() ||
                                    router.shards.front().db_pool_config)) ||
        !get("PROTORELAY_SMTP_DB_EXPERIMENT").empty() || db.achieve != "mysql" || db.database != schema ||
        db.host != "127.0.0.1" || db.port != base + 95 || !db.nodes.empty() || !db.initialize_script.empty() ||
        cfg.smtp_listeners.size() != 1 || cfg.smtp_listeners.front().type != ListenerType::TCP ||
        cfg.smtp_listeners.front().auth_policy != InboundAuthPolicy::OFF || cfg.smtp_listeners.front().port != base + 36) fail();
    const auto& routing = cfg.storage.body_routing;
    if (routed) {
        if (!routing || routing->sources.empty() || writer.body_routing.smtp_write_source.empty() ||
            (cfg.storage.provider != "local" && cfg.storage.provider != "null") ||
            !segment.root.empty() || writer.local_segment.write_smtp || writer.s3.split_smtp_attachments) fail();
    } else if (routing || cfg.storage.provider != "local" || !writer.local_segment.write_smtp || segment.root.empty()) {
        fail();
    }

    const auto recipient = get("PROTORELAY_SMTP_DURABLE_RECIPIENT");
    auto list = get("PROTORELAY_SMTP_DURABLE_RECIPIENTS");
    const auto batch_text = get("PROTORELAY_SMTP_DURABLE_BATCH");
    const auto connections_text = get("PROTORELAY_SMTP_DURABLE_CONNECTIONS");
    const auto hold = get("PROTORELAY_SMTP_DURABLE_HOLD");
    if (!hold.empty() && hold != "before-publish" && hold != "after-commit") fail();

    std::size_t batch = 0, connections = 1;
    std::vector<std::string> recipients;
    const auto valid_address = [&](std::string_view address) {
        const auto at = address.find('@');
        return at != 0 && at != std::string_view::npos && address.substr(at + 1) == cfg.system_domain;
    };
    if (batch_text.empty()) {
        if (routed || !list.empty() || !connections_text.empty() || !valid_address(recipient)) fail();
        recipients.emplace_back(recipient);
    } else {
        if (!recipient.empty() || list.empty() || (batch_text != "1" && batch_text != "4" && batch_text != "8") ||
            (connections_text != "1" && connections_text != "2" && connections_text != "4") ||
            cfg.smtp_listeners.front().advertise_starttls) fail();
        batch = static_cast<std::size_t>(batch_text.front() - '0');
        connections = static_cast<std::size_t>(connections_text.front() - '0');
        for (;;) {
            const auto comma = list.find(',');
            const auto address = list.substr(0, comma);
            if (!valid_address(address) || address.size() > 255 || recipients.size() == 64 ||
                address.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_.+@") != std::string_view::npos ||
                std::find(recipients.begin(), recipients.end(), address) != recipients.end()) fail();
            recipients.emplace_back(address);
            if (comma == std::string_view::npos) break;
            list.remove_prefix(comma + 1);
        }
        if (!hold.empty() && recipients.size() != 1) fail();
    }

    const auto scratch = fs::canonical(fs::path(get("AGENT_TMP_ROOT")));
    if (scratch.parent_path() != fs::canonical("/tmp") || scratch.filename() != "protorelay_agent_" + std::string(index)) fail();
    const auto under = [](const fs::path& candidate, const fs::path& root) {
        const auto rel = candidate.lexically_relative(root);
        return !rel.empty() && rel != "." && *rel.begin() != "..";
    };
    const auto disjoint = [&](const fs::path& a, const fs::path& b) {
        return a != b && !under(a, b) && !under(b, a);
    };
    constexpr auto routed_subdir = "routed-batch-v1";
    const auto private_root = fs::canonical(requested);
    const auto datadir = fs::canonical(fs::path(get("PROTORELAY_SMTP_DURABLE_DB_DATADIR")));
    if (!under(private_root, scratch) || !under(datadir, scratch) || !disjoint(private_root, datadir)) fail();
    auto journal = private_root;
    fs::path body_root;
    std::vector<fs::path> routed_body_roots;
    if (routed) {
        journal /= routed_subdir;
        // Pre-provisioning avoids acknowledging data through a newly created
        // journal directory whose own parent entry has not been synced.
        if (!fs::is_directory(fs::symlink_status(journal)) || !fs::is_directory(datadir)) fail();
        bool active = false;
        for (const auto& source : routing->sources) {
            active = active || source.id == writer.body_routing.smtp_write_source;
            if (source.kind == storage::MailBodySourceKind::s3_split) {
#ifndef ENABLE_S3_STORAGE
                fail();
#else
                const auto& s3 = source.s3;
                constexpr std::string_view prefix = "http://127.0.0.1:";
                const std::string_view endpoint = s3.endpoint;
                if (endpoint.substr(0, prefix.size()) != prefix || !s3.use_path_style ||
                    s3.bucket.empty() || s3.bucket == "protorelay" ||
                    s3.bucket.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.") != std::string::npos ||
                    s3.access_key.empty() || s3.secret_key.empty()) fail();
                const auto port_text = endpoint.substr(prefix.size());
                unsigned port = 0;
                const auto end = port_text.data() + port_text.size();
                const auto parsed_port = std::from_chars(port_text.data(), end, port);
                if (port_text.empty() || port_text.front() == '0' || parsed_port.ec != std::errc{} ||
                    parsed_port.ptr != end || port < base || port >= base + 100 || port == db.port ||
                    port == cfg.smtp_listeners.front().port) fail();
                if (!get("http_proxy").empty() || !get("all_proxy").empty() || !get("ALL_PROXY").empty()) {
                    auto bypass = get("no_proxy");
                    if (bypass.empty()) bypass = get("NO_PROXY");
                    bool loopback_bypassed = false;
                    while (!bypass.empty()) {
                        const auto comma = bypass.find(',');
                        const auto token = bypass.substr(0, comma);
                        if (token == "127.0.0.1" || token == "*") loopback_bypassed = true;
                        if (comma == std::string_view::npos) break;
                        bypass.remove_prefix(comma + 1);
                    }
                    if (!loopback_bypassed) fail();
                }
#endif
                continue;
            }
            if (source.kind != storage::MailBodySourceKind::local_file &&
                source.kind != storage::MailBodySourceKind::local_segment) fail();
            if (!fs::path(source.root).is_absolute()) fail();
            const auto root = fs::canonical(source.root);
            if (!under(root, scratch) || !disjoint(root, private_root) || !disjoint(root, datadir) ||
                !fs::is_directory(root) ||
                std::any_of(routed_body_roots.begin(), routed_body_roots.end(), [&](const auto& previous) {
                    return !disjoint(root, previous);
                })) fail();
            routed_body_roots.push_back(root);
        }
        if (!active) fail();
        if (cfg.storage.provider == "local") {
            for (const auto* path : {&cfg.storage.local.mail_path, &cfg.storage.local.attachment_path}) {
                if (!fs::path(*path).is_absolute()) fail();
                const auto root = fs::weakly_canonical(*path);
                if (!under(root, scratch) || !disjoint(root, private_root) || !disjoint(root, datadir) ||
                    std::any_of(routed_body_roots.begin(), routed_body_roots.end(), [&](const auto& source_root) {
                        return !disjoint(root, source_root);
                    })) fail();
            }
        }
    } else {
        body_root = fs::weakly_canonical(segment.root);
        if (journal.filename() == routed_subdir || !under(body_root, scratch) || !disjoint(body_root, journal) ||
            !disjoint(body_root, datadir)) fail();
    }
    const auto limit = [](const char* key, uint64_t fallback, uint64_t min, uint64_t max) {
        const auto* value = std::getenv(key);
        if (!value) return fallback;
        const std::string_view text(value);
        uint64_t result = 0;
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, result);
        if (parsed.ec != std::errc{} || parsed.ptr != end || result < min || result > max)
            throw std::invalid_argument(std::string("Invalid SMTP durable spool option: ") + key);
        return result;
    };
    persist_storage::SmtpSpoolOptions spool;
    auto& caps = spool.journal;
    caps.max_pending_records = limit("PROTORELAY_SMTP_DURABLE_MAX_SPAN", caps.max_pending_records,
                                     1, caps.max_pending_records);
    caps.max_journal_bytes = limit("PROTORELAY_SMTP_DURABLE_MAX_JOURNAL_BYTES", caps.max_journal_bytes,
                                   2 * caps.max_segment_bytes, caps.max_journal_bytes);
    spool.staging_limit = limit("PROTORELAY_SMTP_DURABLE_MAX_STAGED", spool.staging_limit,
                               1, spool.staging_limit);
    spool.high_span = limit("PROTORELAY_SMTP_DURABLE_HIGH_SPAN", std::max<std::size_t>(1, caps.max_pending_records * 3 / 4),
                            1, caps.max_pending_records);
    spool.low_span = limit("PROTORELAY_SMTP_DURABLE_LOW_SPAN", std::min(spool.high_span - 1, caps.max_pending_records / 2),
                           0, spool.high_span - 1);
    spool.min_available_bytes = limit("PROTORELAY_SMTP_DURABLE_MIN_FREE_BYTES", 0, 0, UINT64_MAX);
    spool.body_root = body_root;
    spool.routed_body_roots = std::move(routed_body_roots);
    spool.profile = limit("PROTORELAY_SMTP_DURABLE_PROFILE", 0, 0, 1) != 0;
    return SmtpDurableExperiment{journal, body_root, datadir, std::move(recipients), hold, batch, connections,
                                 std::move(spool), routed};
#endif
}

} // namespace mail_system
