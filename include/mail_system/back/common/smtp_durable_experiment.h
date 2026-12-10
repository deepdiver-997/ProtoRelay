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
};

// Called before DB bootstrap, then again when constructing the SMTP service.
// This is only an isolated experiment, not an inbound_ack_mode for production.
inline std::optional<SmtpDurableExperiment> read_smtp_durable_experiment(const ServerConfig& cfg) {
    const auto* requested = std::getenv("PROTORELAY_SMTP_DURABLE_ROOT");
    if (!requested || !*requested) return std::nullopt;
#ifndef ENABLE_LOCAL_SEGMENT_STORAGE
    (void)cfg;
    throw std::invalid_argument("SMTP durable spool requires ENABLE_LOCAL_SEGMENT_STORAGE");
#else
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
    if (cfg.address != "127.0.0.1" || cfg.io_backend != "asio" || !cfg.perf_mode || !cfg.use_database ||
        cfg.inbound_ack_mode != InboundAckMode::AFTER_PERSIST || cfg.external_delivery_enabled ||
        !cfg.trusted_relay_networks.empty() || router.shard_count != 1 ||
        (!router.shards.empty() && (!router.shards.front().storage_root.empty() ||
                                    !router.shards.front().db_config_file.empty())) ||
        !get("PROTORELAY_SMTP_DB_EXPERIMENT").empty() || cfg.storage.provider != "local" ||
        !segment.write_smtp || segment.root.empty() || db.achieve != "mysql" || db.database != schema ||
        db.host != "127.0.0.1" || db.port != base + 95 || !db.nodes.empty() || !db.initialize_script.empty() ||
        cfg.listeners.size() != 1 || cfg.listeners.front().type != ListenerType::TCP ||
        cfg.listeners.front().auth_policy != InboundAuthPolicy::OFF || cfg.listeners.front().port != base + 36) fail();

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
        if (!list.empty() || !connections_text.empty() || !valid_address(recipient)) fail();
        recipients.emplace_back(recipient);
    } else {
        if (!recipient.empty() || list.empty() || (batch_text != "1" && batch_text != "4" && batch_text != "8") ||
            (connections_text != "1" && connections_text != "2" && connections_text != "4") ||
            cfg.listeners.front().advertise_starttls) fail();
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
    const auto journal = fs::canonical(requested);
    const auto body_root = fs::weakly_canonical(segment.root);
    const auto datadir = fs::canonical(fs::path(get("PROTORELAY_SMTP_DURABLE_DB_DATADIR")));
    if (!under(journal, scratch) || !under(body_root, scratch) || !under(datadir, scratch) ||
        journal == body_root || journal == datadir || body_root == datadir ||
        under(journal, body_root) || under(body_root, journal) ||
        under(datadir, journal) || under(journal, datadir) || under(body_root, datadir) || under(datadir, body_root)) fail();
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
    spool.profile = limit("PROTORELAY_SMTP_DURABLE_PROFILE", 0, 0, 1) != 0;
    return SmtpDurableExperiment{journal, body_root, datadir, std::move(recipients), hold, batch, connections,
                                 std::move(spool)};
#endif
}

} // namespace mail_system
