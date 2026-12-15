#pragma once

#include "mail_system/back/server_config.h"
#include "mail_system/back/common/safe_parse.h"

#include <algorithm>
#include <arpa/inet.h>
#include <unordered_set>

namespace mail_system {

inline bool has_inbound_spool_listener(const SmtpConfig& config) {
    return std::any_of(config.smtp_listeners.begin(), config.smtp_listeners.end(),
        [](const auto& listener) { return listener.uses_inbound_spool(); });
}

inline void validate_inbound_ack_listeners(const SmtpConfig& config) {
    if (config.inbound_ack_mode == InboundAckMode::AFTER_DURABLE_SPOOL)
        throw std::invalid_argument("after_durable_spool must be selected on an explicit SMTP listener");
    if (!config.has_inbound_ack_overrides()) return;
    std::unordered_set<uint16_t> ports;
    for (const auto& listener : config.smtp_listeners)
        if (!listener.port || !ports.insert(listener.port).second)
            throw std::invalid_argument("listener inbound_ack_mode requires unique SMTP ports");
}

inline bool has_inbound_spool_role(const SmtpConfig& config, SmtpSpoolRole role) {
    return std::any_of(config.smtp_listeners.begin(), config.smtp_listeners.end(), [&](const auto& listener) {
        return listener.uses_inbound_spool() && listener.spool_role == role;
    });
}

inline bool same_inbound_ack_overrides(const SmtpConfig& a, const SmtpConfig& b) {
    if (!a.has_inbound_ack_overrides() && !b.has_inbound_ack_overrides()) return true;
    if (a.smtp_listeners.size() != b.smtp_listeners.size()) return false;
    for (size_t i = 0; i < a.smtp_listeners.size(); ++i)
        if (a.smtp_listeners[i].inbound_ack_override != b.smtp_listeners[i].inbound_ack_override) return false;
    return true;
}

// The read registry may serve ordinary listeners and IMAP as well. Only the
// explicitly selected SMTP listeners receive the separate routed write facade.
inline void validate_inbound_spool_config(const SmtpConfig& config) {
    validate_inbound_ack_listeners(config);
    const bool selected = has_inbound_spool_listener(config);
    if (selected != config.inbound_spool.has_value())
        throw std::invalid_argument("inbound_spool requires both a profile and an explicitly selected SMTP listener");
    if (!selected) return;

    const auto& spool = *config.inbound_spool;
    const auto& router = config.router_config;
    const auto& db = config.db_pool_config;
    const auto& storage = config.storage;
    if (!config.use_database || !db.nodes.empty() || !db.initialize_script.empty() ||
        router.shard_count != 1 || (!router.shards.empty() && (!router.shards.front().db_config_file.empty() ||
                                                            router.shards.front().db_pool_config ||
                                                            !router.shards.front().storage_root.empty())))
        throw std::invalid_argument("inbound_spool requires one authoritative writer without shard overrides");
    const bool relay = has_inbound_spool_role(config, SmtpSpoolRole::trusted_relay);
    const bool submission = has_inbound_spool_role(config, SmtpSpoolRole::authenticated_submission);
    if (relay) {
        if (db.achieve != "mariadb" || submission || has_inbound_spool_role(config, SmtpSpoolRole::local_inbound))
            throw std::invalid_argument("trusted_relay spool requires its own MariaDB writer and cannot publish mailbox records");
        if (!config.external_delivery_enabled || config.system_domain.empty() || config.trusted_relay_networks.empty())
            throw std::invalid_argument("trusted_relay spool requires outbound delivery, a relay domain and explicit trusted sources");
        for (const auto& entry : config.trusted_relay_networks) {
            in_addr ipv4{};
            in6_addr ipv6{};
            const auto slash = entry.find('/');
            uint64_t prefix = 0;
            if (slash == std::string::npos) {
                if (inet_pton(AF_INET, entry.c_str(), &ipv4) == 1 || inet_pton(AF_INET6, entry.c_str(), &ipv6) == 1) continue;
            } else if (inet_pton(AF_INET, entry.substr(0, slash).c_str(), &ipv4) == 1 &&
                       parse_uint(std::string_view(entry).substr(slash + 1), prefix) && prefix > 0 && prefix <= 32) {
                continue;
            }
            throw std::invalid_argument("trusted_relay spool requires valid addresses or nonzero IPv4 prefixes");
        }
    } else if (db.achieve != "mysql" || !spool.mariadb_writer_uuid.empty()) {
        throw std::invalid_argument("mailbox spool requires a single Oracle MySQL writer");
    }
    if ((relay || submission) && (!config.outbound_max_attempts || config.outbound_max_attempts > INT32_MAX))
        throw std::invalid_argument("spool outbound.max_attempts must be a positive SQL integer");
    const auto& writer = config.storage_writer;
    if (!storage.body_routing || !writer.body_routing.smtp_write_source.empty() ||
        writer.local_segment.write_smtp || writer.s3.split_smtp_attachments)
        throw std::invalid_argument("inbound_spool requires a separate routed writer and no other SMTP write override");
    const auto& sources = storage.body_routing->sources;
    if (!std::any_of(sources.begin(), sources.end(), [&](const auto& source) {
            return source.id == spool.write_source && source.kind == mail_system::storage::MailBodySourceKind::local_file;
        }))
        throw std::invalid_argument("inbound_spool write_source must name a routed local_file source");
    const auto valid_uuid = [](std::string_view id) {
        return id.size() == 32 && id.find_first_not_of('0') != std::string_view::npos &&
            std::all_of(id.begin(), id.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    };
    if (spool.journal_root.empty() || !valid_uuid(spool.journal_uuid))
        throw std::invalid_argument("inbound_spool requires a journal root and a nonzero 32-character lowercase hex UUID");
    if (relay && !valid_uuid(spool.mariadb_writer_uuid))
        throw std::invalid_argument("trusted_relay spool requires a provisioned mariadb_writer_uuid");

    for (const auto& listener : config.smtp_listeners) {
        if (!listener.uses_inbound_spool()) continue;
        const auto required = listener.spool_role == SmtpSpoolRole::authenticated_submission ? InboundAuthPolicy::ON : InboundAuthPolicy::OFF;
        if (listener.auth_policy != required)
            throw std::invalid_argument("inbound_spool auth_policy does not match spool_role");
    }
}

} // namespace mail_system
