#include "mail_system/back/mailServer/outbound/mx_routing_utils.h"
#include "mail_system/back/common/logger.h"

#include <unordered_set>

namespace mail_system {
namespace outbound {
namespace {

std::string extract_domain(const std::string& email) {
    const auto at_pos = email.find('@');
    if (at_pos == std::string::npos || at_pos + 1 >= email.size()) {
        return {};
    }
    return email.substr(at_pos + 1);
}

std::string trim_trailing_dot(std::string host) {
    while (!host.empty() && host.back() == '.') {
        host.pop_back();
    }
    return host;
}

bool is_ipv6_literal(const std::string& address) {
    return address.find(':') != std::string::npos;
}

std::string lower_copy(std::string s) {
    for (auto& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return s;
}

} // namespace

bool has_external_recipient(const mail& mail_data, const std::vector<std::string>& local_domains) {
    const auto is_local = [&](const std::string& domain) {
        const auto want = lower_copy(domain);
        for (const auto& d : local_domains)
            if (lower_copy(d) == want) return true;
        return false;
    };
    for (const auto& recipient : mail_data.to) {
        const auto domain = extract_domain(recipient);
        if (!domain.empty() && !is_local(domain)) {
            LOG_OUTBOUND_DEBUG("Recipient {} is external (domain: {})", recipient, domain);
            return true;
        }
    }
    return false;
}

std::vector<std::string> build_target_hosts(const OutboxRecord& record,
                                            IDnsResolver* resolver,
                                            const std::unordered_map<std::string, OutboundConfig::StaticRoute>* static_routes) {
    std::vector<std::string> hosts_v4;
    std::vector<std::string> hosts_v6;
    std::unordered_set<std::string> unique_hosts;
    const auto domain = extract_domain(record.recipient);

    // 静态路由优先 (跳过 DNS)
    if (static_routes && !domain.empty()) {
        auto it = static_routes->find(domain);
        if (it != static_routes->end()) {
            LOG_OUTBOUND_INFO("Static route: {} → {}:{}", domain, it->second.host, it->second.port);
            hosts_v4.push_back(it->second.host);
            return hosts_v4;
        }
    }

    if (resolver && !domain.empty()) {
        SyncDnsWrapper sync(*resolver);
        auto mx_records = sync.resolve_mx(domain);
        for (const auto& mx : mx_records) {
            auto mx_host = trim_trailing_dot(mx.host);
            if (mx_host.empty()) {
                continue;
            }

            auto addresses = sync.resolve_host_addresses(mx_host);
            for (const auto& addr : addresses) {
                if (!addr.empty() && unique_hosts.insert(addr).second) {
                    if (is_ipv6_literal(addr)) {
                        hosts_v6.push_back(addr);
                    } else {
                        hosts_v4.push_back(addr);
                    }
                }
            }
        }

        // RFC 5321 implicit MX fallback: when no MX hosts were found,
        // treat the recipient domain itself as the mail host target.
        if (hosts_v4.empty() && hosts_v6.empty()) {
            auto addresses = sync.resolve_host_addresses(domain);
            for (const auto& addr : addresses) {
                if (!addr.empty() && unique_hosts.insert(addr).second) {
                    if (is_ipv6_literal(addr)) {
                        hosts_v6.push_back(addr);
                    } else {
                        hosts_v4.push_back(addr);
                    }
                }
            }
        }
    }

    std::vector<std::string> hosts;
    hosts.reserve(hosts_v4.size() + hosts_v6.size());
    hosts.insert(hosts.end(), hosts_v4.begin(), hosts_v4.end());
    hosts.insert(hosts.end(), hosts_v6.begin(), hosts_v6.end());

    return hosts;
}

} // namespace outbound
} // namespace mail_system
