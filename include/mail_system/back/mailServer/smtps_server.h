#ifndef SMTPS_SERVER_H
#define SMTPS_SERVER_H

#include "framework/tcp_server_base.h"
#include "mail_system/back/mailServer/mail_server_base.h"
#include "mail_system/back/mailServer/fsm/smtps/smtps_types.hpp"
#include "mail_system/back/mailServer/fsm/smtps/traditional_smtps_fsm.h"
#include "mail_system/back/mailServer/session/smtps_session.h"
#include "mail_system/back/entities/mail.h"
#include "mail_system/back/persist_storage/persistent_queue.h"
#include "mail_system/back/mailServer/outbound_server.h"
#include <mutex>
#include <unordered_map>

namespace mail_system {

class SmtpsServer : public pr::TcpServerBase<SmtpsSession<pr::TcpConnection>,
                                          SmtpsSession<pr::SslConnection>, TypedMailServerBase<SmtpConfig>> {
public:
    SmtpsServer(const SmtpConfig& config,
         std::shared_ptr<pr::ThreadPoolBase> ioThreadPool,
         std::shared_ptr<pr::ThreadPoolBase> workerThreadPool,
         std::shared_ptr<router::IShardRouter> shardRouter);
    virtual ~SmtpsServer() override;
    void refresh_metrics() override;

protected:
    bool reload_config_locked(const std::string& filename) override;
    void stop(pr::ServerState state = pr::ServerState::Pausing) override;
    bool should_reject_connection(std::string& reason, const std::string& client_ip = "") const override;

    // pr::TcpServerBase 工厂
    std::shared_ptr<SmtpsSession<pr::TcpConnection>> make_tcp_session(
        std::unique_ptr<pr::TcpConnection> conn, const ListenerConfig& lc) override;
    std::shared_ptr<SmtpsSession<pr::SslConnection>> make_ssl_session(
        std::unique_ptr<pr::SslConnection> conn, const ListenerConfig& lc) override;

private:
    void log_inbound_ack_policy();
    SmtpListenerConfig listener_config(uint16_t local_port, const ListenerConfig& endpoint) const;
    bool m_smtpDbExperiment = false;
    std::shared_ptr<persist_storage::InboundDurableSpool> m_inboundSpool;
    std::shared_ptr<storage::IStorageProvider> m_inboundSpoolWriter;
    std::shared_ptr<persist_storage::InboundSpoolBodyBudget> m_inboundSpoolBodyBudget;
    std::unordered_map<uint16_t, SmtpListenerConfig> smtp_listeners_;
    bool has_inbound_ack_overrides_ = false;
    std::weak_ptr<persist_storage::PersistentQueue> m_metricsQueue;
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    std::shared_ptr<persist_storage::SmtpDurableSpool> m_durableSpool;
#endif
    std::shared_ptr<TraditionalSmtpsFsm<pr::TcpConnection>> m_tcp_fsm;
    std::shared_ptr<TraditionalSmtpsFsm<pr::SslConnection>> m_ssl_fsm;

    // DNSBL 结果缓存：should_reject_connection 在 io 线程 accept 路径同步查
    // getaddrinfo，无缓存时每个新连接都要等 DNS（且 spammer 换连接反复打）。
    // listed 短存、未命中长存、解析失败保守不存疑（见 smtps_server.cpp）。
    struct DnsblEntry { bool listed = false; uint64_t expires = 0; };
    mutable std::mutex m_dnsblMutex;
    mutable std::unordered_map<std::string, DnsblEntry> m_dnsblCache;

public:
    std::shared_ptr<persist_storage::PersistentQueue> m_persistentQueue;

    // 新 outbound 引擎（可选注入，为 null 则不启用出站投递）
    std::shared_ptr<outbound::OutboundServer> m_outboundServer;
};

} // namespace mail_system

#endif // SMTPS_SERVER_H
