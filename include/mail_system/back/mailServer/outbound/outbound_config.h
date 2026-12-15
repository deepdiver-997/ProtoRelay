#ifndef MAIL_SYSTEM_OUTBOUND_CONFIG_H
#define MAIL_SYSTEM_OUTBOUND_CONFIG_H

#include <cstdint>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace mail_system {
namespace outbound {

struct OutboundConfig {
    // === Identity / DKIM ===
    std::string helo_domain = "outbound.local";
    std::string mail_from_domain;
    bool rewrite_header_from = true;
    bool dkim_enabled = false;
    std::string dkim_selector = "default";
    std::string dkim_domain;
    std::string dkim_private_key_file;

    // === Delivery ===
    std::vector<uint16_t> ports = {25, 587, 465};
    size_t max_attempts = 8;

    // === Static MX routes (跳过 DNS, domain → host:port) ===
    struct StaticRoute {
        std::string host;
        uint16_t port = 25;
        bool operator==(const StaticRoute& other) const { return host == other.host && port == other.port; }
    };
    std::unordered_map<std::string, StaticRoute> static_routes;
    // === Catch-all 兜底路由：static_routes 无逐域命中时，外投发往该 host（跳过 DNS MX）。
    //      默认空 = 原行为（对域名做 DNS MX）。作边缘中继跳（阿里云 → RackNerd）用；
    //      不改核心投递语义，仅当配置此字段才生效。见 server_config 解析。 ===
    StaticRoute default_route;

    // === Polling backoff ===
    int busy_sleep_ms     = 20;
    int backoff_base_ms   = 50;
    int backoff_max_ms    = 1200;
    size_t backoff_shift_cap = 6;

    bool operator==(const OutboundConfig& other) const {
        return std::tie(helo_domain, mail_from_domain, rewrite_header_from, dkim_enabled, dkim_selector,
                        dkim_domain, dkim_private_key_file, ports, max_attempts, static_routes,
                        default_route, busy_sleep_ms, backoff_base_ms, backoff_max_ms, backoff_shift_cap) ==
               std::tie(other.helo_domain, other.mail_from_domain, other.rewrite_header_from, other.dkim_enabled,
                        other.dkim_selector, other.dkim_domain, other.dkim_private_key_file, other.ports,
                        other.max_attempts, other.static_routes, other.default_route, other.busy_sleep_ms,
                        other.backoff_base_ms, other.backoff_max_ms, other.backoff_shift_cap);
    }
};

} // namespace outbound
} // namespace mail_system
#endif
