#pragma once

#include "mail_system/back/server_config.h"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

namespace mail_system {

struct SmtpDbExperiment {
    std::string_view mode;
    bool async_mailbox = false;
    std::size_t batch = 0;
    bool multi_row = false;
    bool local_finalizer = false;
    bool inline_finalizer = false;
};

// Check before bootstrap can initialize a connection, including when someone
// accidentally uses the opt-in environment with a non-fixture config.
inline SmtpDbExperiment read_smtp_db_experiment(const SmtpConfig& cfg) {
    const char* value = std::getenv("PROTORELAY_SMTP_DB_EXPERIMENT");
    if (!value || !*value) return {};
    const std::string_view mode(value);
    const bool async_mailbox = mode == "async-mailbox";
    const bool inline_finalizer = mode == "local-finalizer-inline";
    const bool local_finalizer = inline_finalizer || mode == "local-finalizer-worker";
    const bool multi_row = mode == "batch-4-multi-row";
    const std::size_t batch = mode == "batch-1" ? 1 : (mode == "batch-4" || multi_row) ? 4 : mode == "batch-8" ? 8 : 0;
    if (!async_mailbox && !batch && !local_finalizer) throw std::invalid_argument("Unknown SMTP DB experiment mode");

    const auto& db = cfg.db_pool_config;
    constexpr std::string_view prefix = "mail_agent_";
    const std::string_view schema(db.database);
    const auto suffix = schema.substr(0, prefix.size()) == prefix
        ? schema.substr(prefix.size()) : std::string_view{};
    const bool test_db = !suffix.empty() && suffix.front() != '0' &&
                         std::all_of(suffix.begin(), suffix.end(), [](char c) { return c >= '0' && c <= '9'; });
    const auto& shards = cfg.router_config;
    if (cfg.address != "127.0.0.1" || cfg.io_backend != "asio" || !cfg.perf_mode || !cfg.use_database ||
        !test_db || (db.host != "127.0.0.1" && db.host != "localhost") || !db.nodes.empty() ||
        !db.initialize_script.empty() ||
        (db.achieve != "mysql" && !(async_mailbox && db.achieve == "mariadb")) ||
        cfg.storage.provider != "local" || !cfg.storage.local_segment.root.empty() ||
        cfg.inbound_ack_mode != InboundAckMode::AFTER_PERSIST || cfg.external_delivery_enabled ||
        !cfg.trusted_relay_networks.empty() || shards.shard_count != 1 ||
        (!shards.shards.empty() && (!shards.shards.front().storage_root.empty() ||
                                    !shards.shards.front().db_config_file.empty() ||
                                    shards.shards.front().db_pool_config))) {
        throw std::invalid_argument("SMTP DB experiments require an isolated loopback worktree fixture");
    }
    if (local_finalizer && cfg.storage.local.runtime_config.commit_mode != pr::LocalCommitMode::Offload)
        throw std::invalid_argument("SMTP local finalizer experiment requires local file commit offload");
    return {mode, async_mailbox, batch, multi_row, local_finalizer, inline_finalizer};
}

} // namespace mail_system
