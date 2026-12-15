#pragma once
#include "mail_system/back/mailServer/mail_server_base.h"
#include "mail_system/back/mailServer/outbound_server.h"
namespace mail_system::submission {
inline outbound::OutboundConfig outbound_config(const SubmissionConfig& cfg) {
    outbound::OutboundConfig out;
    out.helo_domain = cfg.outbound_helo_domain;
    out.mail_from_domain = cfg.outbound_mail_from_domain;
    out.rewrite_header_from = cfg.outbound_rewrite_header_from;
    out.dkim_enabled = cfg.outbound_dkim_enabled;
    out.dkim_selector = cfg.outbound_dkim_selector;
    out.dkim_domain = cfg.outbound_dkim_domain;
    out.dkim_private_key_file = cfg.outbound_dkim_private_key_file;
    out.ports = cfg.outbound_ports;
    out.max_attempts = cfg.outbound_max_attempts;
    out.static_routes = cfg.outbound_static_routes;
    out.default_route = cfg.outbound_default_route;
    return out;
}

inline std::shared_ptr<outbound::OutboundServer> make_outbound_server(
        const MailServerBase& server, const ShardRouterConfig& router, const SubmissionConfig& cfg) {
    std::vector<std::string> roots;
    roots.reserve(router.shards.size());
    for (const auto& shard : router.shards) roots.push_back(shard.storage_root);
    auto delivery = std::make_shared<outbound::OutboundServer>(server.m_ioThreadPool, server.m_workerThreadPool,
        server.get_shard_router(), server.get_dns_resolver(), outbound_config(cfg), server.m_domain, std::move(roots));
    delivery->set_metrics(server.get_metrics());
    return delivery;
}
} // namespace mail_system::submission
