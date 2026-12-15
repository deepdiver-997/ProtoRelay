#pragma once

#include "framework/server_base.h"
#include "framework/net/dns_resolver.h"
#include "mail_system/back/server_config.h"
#include "mail_system/back/router/i_shard_router.h"
#include <mutex>
#include <unordered_map>

namespace mail_system {
class IMailboxCache;

// Mail resources belong to the application. The framework owns neither these
// resources nor the shared runtimes injected by bootstrap/the application main.
class MailServerBase : public pr::ServerBase {
public:
    ~MailServerBase() override;
    std::shared_ptr<const pr::ServerConfig> config_snapshot() const override = 0;
    void refresh_metrics() override;
    // Composition-root phase two, after quiesce_sessions and storage drain.
    // Virtual dispatch reaches SMTP/webmail queue/outbound teardown, without
    // granting an individual server ownership of any shared storage runtime.
    void stop_after_local_storage() { stop(); }
    void increment_mails_accepted();
    void set_mailbox_cache(std::shared_ptr<IMailboxCache> cache) { m_mailboxCache = std::move(cache); }
    std::shared_ptr<IMailboxCache> get_mailbox_cache() const { return m_mailboxCache; }
    std::shared_ptr<router::IShardRouter> get_shard_router() const { return m_shardRouter; }
    std::shared_ptr<pr::IDnsResolver> get_dns_resolver() const { return m_dnsResolver; }

    std::shared_ptr<router::IShardRouter> m_shardRouter;
    std::shared_ptr<IMailboxCache> m_mailboxCache;
    std::shared_ptr<pr::IDnsResolver> m_dnsResolver;
    std::string m_domain;
    std::atomic<size_t> mails_accepted_total_{0};

protected:
    MailServerBase(const MailConfig& config, std::shared_ptr<pr::ThreadPoolBase> io,
                   std::shared_ptr<pr::ThreadPoolBase> workers,
                   std::shared_ptr<router::IShardRouter> router);
    bool reload_config_locked(const std::string& filename) override = 0;

private:
    // Baselines belong to each exporter, never to a runtime-wide metrics weak_ptr.
    // Serialize concurrent scrapes and reset when a new metrics registry replaces it.
    std::mutex local_storage_metrics_mutex_;
    std::weak_ptr<pr::MetricsServer> local_storage_metrics_registry_;
    std::unordered_map<const pr::LocalStorageRuntime*, pr::LocalStorageRuntimeSnapshot>
        local_storage_metrics_last_;
};

// Generic framework readers and protocol readers share the same object and
// control block. Retaining either view pins the entire immutable generation.
template<class C>
class TypedMailServerBase : public MailServerBase {
public:
    using Config = C;

    TypedMailServerBase(const C& config, std::shared_ptr<pr::ThreadPoolBase> io,
                        std::shared_ptr<pr::ThreadPoolBase> workers,
                        std::shared_ptr<router::IShardRouter> router)
        : MailServerBase(config, std::move(io), std::move(workers), std::move(router)),
          config_(std::make_shared<const C>(config)) {}

    ~TypedMailServerBase() override {
        // Metrics can reload/read snapshots even for maintenance-only servers.
        try { stop_metrics_server(); } catch (...) {}
    }

    std::shared_ptr<const C> typed_config_snapshot() const { return std::atomic_load(&config_); }
    std::shared_ptr<const pr::ServerConfig> config_snapshot() const final {
        return typed_config_snapshot();
    }

protected:
    bool reload_config_locked(const std::string& filename) override;
    void publish_typed_config(std::shared_ptr<const C> config) {
        std::atomic_store(&config_, std::move(config));
    }

private:
    std::shared_ptr<const C> config_;
};

extern template class TypedMailServerBase<SmtpConfig>;
extern template class TypedMailServerBase<ImapConfig>;
extern template class TypedMailServerBase<Pop3Config>;
extern template class TypedMailServerBase<WebmailConfig>;
} // namespace mail_system
