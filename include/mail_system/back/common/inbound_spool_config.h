#pragma once

#include "mail_system/back/server_config.h"

#include <algorithm>
#include <unordered_set>

namespace mail_system {

inline bool has_inbound_spool_listener(const ServerConfig& config) {
    return std::any_of(config.mail_listeners.begin(), config.mail_listeners.end(),
        [](const auto& listener) { return listener.inbound_spool; });
}

// The read registry may serve ordinary listeners and IMAP as well. Only the
// explicitly selected SMTP listeners receive the separate routed write facade.
inline void validate_inbound_spool_config(const ServerConfig& config) {
    const bool selected = has_inbound_spool_listener(config);
    if (selected != config.inbound_spool.has_value())
        throw std::invalid_argument("inbound_spool requires both a profile and an explicitly selected SMTP listener");
    if (!selected) return;

    const auto& spool = *config.inbound_spool;
    const auto& router = config.router_config;
    const auto& db = config.db_pool_config;
    const auto& storage = config.storage;
    if (!config.use_database || db.achieve != "mysql" || !db.nodes.empty() || !db.initialize_script.empty() ||
        router.shard_count != 1 || (!router.shards.empty() && (!router.shards.front().db_config_file.empty() ||
                                                            !router.shards.front().storage_root.empty())))
        throw std::invalid_argument("inbound_spool requires one authoritative MySQL database without shard overrides");
    if (!storage.body_routing || !storage.body_routing->smtp_write_source.empty() ||
        storage.local_segment.write_smtp || storage.s3.split_smtp_attachments)
        throw std::invalid_argument("inbound_spool requires a separate routed writer and no other SMTP write override");
    const auto& sources = storage.body_routing->sources;
    if (!std::any_of(sources.begin(), sources.end(), [&](const auto& source) {
            return source.id == spool.write_source && source.kind == mail_system::storage::MailBodySourceKind::local_file;
        }))
        throw std::invalid_argument("inbound_spool write_source must name a routed local_file source");
    if (spool.journal_root.empty() || spool.journal_uuid.size() != 32 ||
        !std::all_of(spool.journal_uuid.begin(), spool.journal_uuid.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }) || spool.journal_uuid.find_first_not_of('0') == std::string::npos)
        throw std::invalid_argument("inbound_spool requires a journal root and a nonzero 32-character lowercase hex UUID");

    std::unordered_set<uint16_t> ports;
    for (const auto& listener : config.mail_listeners) {
        if (!listener.port || !ports.insert(listener.port).second ||
            (listener.inbound_spool && listener.auth_policy != InboundAuthPolicy::OFF))
            throw std::invalid_argument("inbound_spool needs unique SMTP ports and auth_policy=off on its listeners");
    }
}

} // namespace mail_system
