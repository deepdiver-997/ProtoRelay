#include "mail_system/back/mailServer/outbound_server.h"
#include "mail_system/back/submission/outbound_config_factory.h"
#include "mail_system/back/mailServer/smtps_server.h"
#include <chrono>
#include <cstdio>
#include "framework/connection/ssl_connection.h"
#include "framework/connection/tcp_connection.h"
#include "mail_system/back/mailServer/outbound/cares_dns_resolver.h"
#include "mail_system/back/mailServer/outbound/outbound_config.h"
#include "mail_system/back/common/logger.h"
#include "mail_system/back/common/inbound_spool_config.h"
#include "mail_system/back/common/smtp_db_experiment.h"
#include "mail_system/back/common/smtp_durable_experiment.h"
#include "mail_system/back/db/null_db_pool.h"
#include "mail_system/back/repository/smtp_metadata_batch_repository.h"
#include "mail_system/back/storage/routed_mail_body_provider.h"
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <memory>
#include <netdb.h>
#include <arpa/inet.h>

namespace mail_system {
namespace {

const SmtpConfig& check_inbound_ack_startup(const SmtpConfig& config,
                                              const std::shared_ptr<router::IShardRouter>& router) {
    validate_inbound_spool_config(config);
    if (config.any_ordinary_inbound_ack(inbound_ack_requires_queue) && !config.use_database)
        throw std::invalid_argument("Explicit SMTP ACK modes require the ordinary persistence queue");
    if (config.any_ordinary_inbound_ack([](auto mode) { return mode == InboundAckMode::AFTER_DB_PUBLISH; })) {
        if (!router || router->shard_count() == 0)
            throw std::invalid_argument("after_db_publish requires real database pools");
        for (size_t shard = 0; shard < router->shard_count(); ++shard) {
            const auto pool = router->get_db_pool(shard);
            if (!pool || dynamic_cast<NullDBPool*>(pool.get()))
                throw std::invalid_argument("after_db_publish requires a real database pool for every SMTP shard");
        }
    }
    return config;
}

bool inside_path(const std::filesystem::path& path, const std::filesystem::path& parent) {
    const auto relative = path.lexically_relative(parent);
    return !relative.empty() && *relative.begin() != "..";
}

std::shared_ptr<repository::IPersistenceRepository> make_smtp_db_experiment(
    const SmtpConfig& cfg, const std::shared_ptr<router::IShardRouter>& router, SmtpDbExperiment experiment) {
    if (experiment.mode.empty()) return {};
    auto pool = router ? router->get_db_pool(0) : nullptr;
    if (!pool || dynamic_cast<NullDBPool*>(pool.get()) || router->shard_count() != 1)
        throw std::runtime_error("SMTP DB experiment requires the real configured single-shard database pool");

    LOG_SERVER_INFO("SMTP_DB_EXPERIMENT mode={} connector={}", experiment.mode, cfg.db_pool_config.achieve);
    if (experiment.local_finalizer) return {}; // Keep the stock repository and transaction.
    return experiment.async_mailbox ? repository::make_sql_persistence_repository(router, true)
                                    : repository::make_smtp_metadata_batch_repository(
                                          router, experiment.batch, experiment.multi_row);
}

#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
std::shared_ptr<persist_storage::SmtpDurableSpool> make_durable_spool(
    const SmtpConfig& cfg, const SmtpDurableExperiment& experiment,
    const std::shared_ptr<storage::IStorageProvider>& storage_provider) {
    const auto hold = experiment.hold == "before-publish" ? persist_storage::SmtpSpoolHold::before_publish
                    : experiment.hold == "after-commit"   ? persist_storage::SmtpSpoolHold::after_commit
                                                         : persist_storage::SmtpSpoolHold::none;
    if (experiment.routed) {
        const auto routed = std::dynamic_pointer_cast<const storage::RoutedMailBodyProvider>(storage_provider);
        if (!routed || !routed->has_active_smtp_writer())
            throw std::runtime_error("SMTP routed durable spool requires the configured shard-0 body router and writer");
        auto options = experiment.spool;
        options.routed = std::make_shared<const persist_storage::SmtpSpoolRoutedLocator>(
            [routed](std::string_view locator, uint64_t mail_id) { return routed->accepts_committed(locator, mail_id); });
        auto writer = persist_storage::open_smtp_spool_batch_writer(cfg.db_pool_config, experiment.db_datadir,
            experiment.recipients, experiment.connections, options.profile, options.routed);
        // The journal and DB are the publication destinations; the active body
        // writer and historical member list may change across a safe restart.
        auto name_space = experiment.journal.string() + "|" + writer.namespace_id + "|routed-batch-receipt-v1";
        return std::make_shared<persist_storage::SmtpDurableSpool>(experiment.journal, std::move(name_space),
            std::move(writer.targets), std::move(writer.submit), hold, experiment.batch, experiment.connections,
            std::move(options));
    }
    const auto body_root = std::filesystem::canonical(experiment.body_root).string();
    if (experiment.batch) {
        auto writer = persist_storage::open_smtp_spool_batch_writer(cfg.db_pool_config, experiment.db_datadir,
                                                                    experiment.recipients, experiment.connections,
                                                                    experiment.spool.profile);
        auto name_space = body_root + "|" + writer.namespace_id + "|batch-receipt-v1";
        return std::make_shared<persist_storage::SmtpDurableSpool>(experiment.journal, std::move(name_space),
            std::move(writer.targets), std::move(writer.submit), hold, experiment.batch, experiment.connections,
            experiment.spool);
    }
    auto writer = persist_storage::open_smtp_spool_writer(cfg.db_pool_config, experiment.db_datadir,
                                                          experiment.recipients.front(), experiment.spool.profile);
    auto name_space = body_root + "|" + writer.namespace_id;
    return std::make_shared<persist_storage::SmtpDurableSpool>(experiment.journal, std::move(name_space),
        std::move(writer.target), std::move(writer.submit), hold, experiment.spool);
}
#endif

} // namespace

SmtpsServer::SmtpsServer(const SmtpConfig& config,
     std::shared_ptr<pr::ThreadPoolBase> ioThreadPool,
      std::shared_ptr<pr::ThreadPoolBase> wokerThreadPool,
       std::shared_ptr<router::IShardRouter> shardRouter)
        : TcpServerBase(check_inbound_ack_startup(config, shardRouter), ioThreadPool, wokerThreadPool, shardRouter) {
    auto cfg = typed_config_snapshot();
    for (const auto& listener : cfg->smtp_listeners) smtp_listeners_.emplace(listener.port, listener);
    has_inbound_ack_overrides_ = cfg->has_inbound_ack_overrides();
    const auto experiment = read_smtp_db_experiment(*cfg);
    m_smtpDbExperiment = !experiment.mode.empty();
    const auto durable = read_smtp_durable_experiment(*cfg);
    if (has_inbound_ack_overrides_ && (durable || m_smtpDbExperiment))
        throw std::invalid_argument("listener ACK overrides cannot use experimental SMTP persistence");
    auto repository = make_smtp_db_experiment(*cfg, m_shardRouter, experiment);
    if (cfg->inbound_spool) {
        if (durable || m_smtpDbExperiment || m_shardRouter->shard_count() != 1)
            throw std::invalid_argument("inbound_spool requires one production writer without experiment overrides");
        const auto& profile = *cfg->inbound_spool;
        auto routed = std::dynamic_pointer_cast<storage::RoutedMailBodyProvider>(m_shardRouter->get_storage(0));
        if (routed) m_inboundSpoolWriter = routed->with_inbound_spool_writer(profile.write_source);
        if (!m_inboundSpoolWriter)
            throw std::runtime_error("inbound_spool routed local_file writer is unavailable");

        namespace fs = std::filesystem;
        if (!fs::is_directory(fs::symlink_status(profile.journal_root)))
            throw std::invalid_argument("inbound_spool requires a pre-existing dedicated journal directory");
        const auto journal = fs::canonical(profile.journal_root);
        std::string body_root;
        for (const auto& source : cfg->storage.body_routing->sources) {
            if (source.kind == storage::MailBodySourceKind::s3_split) continue;
            const auto root = fs::canonical(source.root);
            if (inside_path(journal, root) || inside_path(root, journal))
                throw std::invalid_argument("inbound_spool journal and body roots must be disjoint");
            if (source.id == profile.write_source) body_root = root.string();
        }
        auto db = m_shardRouter->get_db_pool(0);
        if (!db) throw std::runtime_error("inbound_spool requires a live database writer");
        using mail_system::repository::InboundSpoolPublication;
        const bool relay = has_inbound_spool_role(*cfg, SmtpSpoolRole::trusted_relay);
        const bool submission = has_inbound_spool_role(*cfg, SmtpSpoolRole::authenticated_submission);
        auto identity = mail_system::repository::check_inbound_spool_database(*db, cfg->db_pool_config.database,
            relay ? std::optional{profile.mariadb_writer_uuid} : std::nullopt,
            relay ? InboundSpoolPublication::relay : submission ? InboundSpoolPublication::submission : InboundSpoolPublication::local);
        const auto writer_tag = relay ? "mariadb:" + identity.writer_generation : identity.server_uuid;
        const auto name_space = writer_tag + ":" + identity.schema_name + ":" + profile.write_source + ":" + body_root;
        auto owns = [source = profile.write_source](const std::string& locator, uint64_t mail_id) {
            storage::RoutedMailBodyLocator parsed;
            return storage::parse_routed_mail_body_locator(locator, parsed) && parsed.store_id == source &&
                parsed.mail_id == mail_id && parsed.kind == storage::MailBodySourceKind::local_file;
        };
        auto verify_body = [routed, owns](const std::string& locator, uint64_t mail_id) {
            storage::IoError error;
            uint64_t size = 0;
            return owns(locator, mail_id) && routed->object_size(locator, size, error);
        };
        auto remove_deduplicated = [writer = m_inboundSpoolWriter, owns](const std::string& locator, uint64_t mail_id) {
            storage::IoError error;
            return owns(locator, mail_id) && writer->remove_object(locator, error);
        };
        m_inboundSpoolBodyBudget = std::make_shared<persist_storage::InboundSpoolBodyBudget>(body_root, journal);
        m_inboundSpool = std::make_shared<persist_storage::InboundDurableSpool>(journal, profile.journal_uuid,
            name_space, typed_config_snapshot()->all_local_domains(), mail_system::repository::make_sql_persistence_repository(m_shardRouter, false, std::move(identity)),
            std::move(verify_body), persist_storage::DurablePublishQueueOptions{}, persist_storage::DurablePublishIo{},
            std::move(remove_deduplicated));
    }
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    if (durable) {
        auto pool = m_shardRouter ? m_shardRouter->get_db_pool(0) : nullptr;
        if (!pool || dynamic_cast<NullDBPool*>(pool.get()) || m_shardRouter->shard_count() != 1)
            throw std::runtime_error("SMTP durable spool requires the real isolated database pool");
        m_durableSpool = make_durable_spool(*cfg, *durable, m_shardRouter->get_storage(0));
    }
#endif

    // DNS resolver (共享基础资源，入站验证+出站投递+DNSBL共用)
    m_dnsResolver = std::make_shared<outbound::CaresDnsResolver>();
    // 2026-08-27: 注入 metrics。DNS 解析慢/失败的可见性靠这个 weak_ptr 推。
    // m_dnsResolver 是 shared_ptr<IDnsResolver> 接口类型，set_metrics 是
    // CaresDnsResolver 派生类扩展；本构造器知道创建的是 CaresDnsResolver 实例，
    // 用 static_pointer_cast 安全下转。
    std::static_pointer_cast<outbound::CaresDnsResolver>(m_dnsResolver)
        ->set_metrics(get_metrics());

    // SMTP 专用：持久化队列和出站投递
    if (durable) {
        LOG_SERVER_INFO("SMTP durable spool fixture: stock queue and outbound poller disabled");
    } else if (m_shardRouter && cfg->use_database) {
        if (!m_persistentQueue) {
            m_persistentQueue = std::make_shared<persist_storage::PersistentQueue>(
                m_shardRouter, m_workerThreadPool, std::move(repository), experiment.inline_finalizer);
            m_persistentQueue->set_local_domains(cfg->all_local_domains());
            persist_storage::PersistentQueuePressureConfig pressure_config;
            pressure_config.max_inflight_mails = cfg->persist_max_inflight_mails;
            pressure_config.min_available_memory_mb = cfg->persist_min_available_memory_mb;
            pressure_config.min_db_available_connections = cfg->persist_min_db_available_connections;
            m_persistentQueue->set_pressure_config(pressure_config);
            // 出站 max_attempts：config → outbox 行（入队时写列，重试/DEAD 判断用）
            m_persistentQueue->set_max_attempts(cfg->outbound_max_attempts);
            m_metricsQueue = m_persistentQueue;
            LOG_SERVER_INFO("PersistentQueue created for SMTP server");
        }

        // 新 outbound 引擎：DB 路径下默认启用，PQ 在 has_external_recipient
        // 命中时会调 submit() 触发投递。
        // Neither local benchmark arm may poll or claim outbound rows.
        if (!m_outboundServer && !experiment.local_finalizer) {
            m_outboundServer = submission::make_outbound_server(*this, cfg->router_config, *cfg);
        }
        if (m_outboundServer) {
            m_persistentQueue->set_outbound_server(m_outboundServer);
            LOG_SERVER_INFO("OutboundServer (new engine) wired into PersistentQueue");
        }
    } else if (!cfg->perf_mode && m_shardRouter && cfg->external_delivery_enabled) {
        // 无 DB 中继直投：不创建持久化队列（无 DB 不落 mails/outbox），但出站
        // 引擎的 submit() 自包含——静态路由命中时跳过 DNS，outbox 拉取与结果
        // 记账在空池上是空操作。trusted relay / dual-server e2e / 边缘中继
        // （本地无用户体系）依赖这条路径；perf_mode 保持旧的纯接收语义。
        if (!m_outboundServer) {
            m_outboundServer = submission::make_outbound_server(*this, cfg->router_config, *cfg);
            // 无 outbox 可拉/可记账；绝不触碰 DB 池（见 set_direct_mode 注释）
            m_outboundServer->set_direct_mode(true);
        }
        LOG_SERVER_INFO("OutboundServer (direct relay, no persistence) enabled");
    } else {
        LOG_SERVER_WARN("No database pool — SMTP outbound delivery disabled");
    }

    if (cfg->any_ordinary_inbound_ack(inbound_ack_requires_queue) && !m_persistentQueue)
        throw std::invalid_argument("Explicit SMTP ACK modes require the ordinary persistence queue");
    log_inbound_ack_policy();

    m_tcp_fsm = std::make_shared<TraditionalSmtpsFsm<pr::TcpConnection>>(
        m_ioThreadPool, m_workerThreadPool, m_persistentQueue, m_shardRouter);
    m_ssl_fsm = std::make_shared<TraditionalSmtpsFsm<pr::SslConnection>>(
        m_ioThreadPool, m_workerThreadPool, m_persistentQueue, m_shardRouter);

    // DB 路径下 m_outboundServer 已被 wire 到 PersistentQueue；启动它开始拉 outbox
    if (m_outboundServer) {
        m_outboundServer->start();
        LOG_SERVER_INFO("OutboundServer (new engine) started");
    }
}

SmtpsServer::~SmtpsServer() {
    try { stop_metrics_server(); } catch (...) {}
    stop();
}

void SmtpsServer::refresh_metrics() {
    MailServerBase::refresh_metrics();
    if (auto metrics = get_metrics().lock()) {
        if (auto queue = m_metricsQueue.lock()) {
            metrics->set_gauge("protorelay_queue_depth", {}, queue->queue_size());
            metrics->set_gauge("protorelay_queue_inflight", {}, queue->inflight_count());
        }
        if (!m_inboundSpool) return;
        const auto status = m_inboundSpool->status();
        metrics->set_gauge("protorelay_inbound_spool_pending", {}, status.written_through - status.published_through);
        metrics->set_gauge("protorelay_inbound_spool_staged", {}, status.staged);
        metrics->set_gauge("protorelay_inbound_spool_inflight", {}, status.in_flight_sequence ? 1 : 0);
        metrics->set_gauge("protorelay_inbound_spool_blocked", {}, status.blocked ? 1 : 0);
        metrics->set_gauge("protorelay_inbound_spool_retrying", {}, status.retrying ? 1 : 0);
        metrics->set_gauge("protorelay_inbound_spool_drained", {}, status.drained ? 1 : 0);
        metrics->set_gauge("protorelay_inbound_spool_bytes", {}, status.journal_bytes);
        metrics->set_gauge("protorelay_inbound_spool_uploads", {}, m_inboundSpoolBodyBudget->active());
    }
}

bool SmtpsServer::reload_config_locked(const std::string& filename) {
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    if (m_durableSpool) {
        LOG_SERVER_WARN("Config reload is disabled for the SMTP durable spool fixture");
        return false;
    }
#endif
    if (m_smtpDbExperiment) {
        LOG_SERVER_WARN("Config reload is disabled for the SMTP database fixture");
        return false;
    }
    if (!TypedMailServerBase<SmtpConfig>::reload_config_locked(filename)) return false;
    log_inbound_ack_policy();
    return true;
}

void SmtpsServer::log_inbound_ack_policy() {
    const auto cfg = typed_config_snapshot();
    const auto path = [&](InboundAckMode mode) {
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
        if (m_durableSpool) return "after_durable_spool";
#endif
        if (mode == InboundAckMode::AFTER_DURABLE_SPOOL) return "after_durable_spool";
        if (!m_persistentQueue) return "after_body_commit";
        if (inbound_ack_on_enqueue(mode)) return "after_memory_enqueue";
        if (mode == InboundAckMode::AFTER_DB_PUBLISH) return "after_db_publish";
        return "after_persistence_result";
    };
    LOG_SERVER_INFO("SMTP inbound ACK: policy={} path={}",
                    inbound_ack_mode_to_string(cfg->inbound_ack_mode), path(cfg->inbound_ack_mode));
    if (!has_inbound_ack_overrides_) return;
    for (const auto& listener : cfg->smtp_listeners) {
        const auto mode = listener.effective_ack(cfg->inbound_ack_mode);
        LOG_SERVER_INFO("SMTP inbound ACK: port={} policy={} path={}", listener.port,
                        inbound_ack_mode_to_string(mode), path(mode));
    }
}

void SmtpsServer::stop(pr::ServerState state) {
    if (m_inboundSpool && !m_inboundSpool->status().stopped) {
        const auto status = m_inboundSpool->shutdown();
        LOG_SERVER_INFO("SMTP inbound spool stopped: written={} published={} in_flight={} drained={} blocked={}",
            status.written_through, status.published_through, status.in_flight_sequence, status.drained, status.blocked);
    }
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    if (m_durableSpool) m_durableSpool->shutdown();
#endif
    if (m_outboundServer) { m_outboundServer->stop(); LOG_SERVER_INFO("OutboundServer stopped"); }
    if (m_persistentQueue) {
        m_persistentQueue->shutdown();
        m_persistentQueue.reset();
        LOG_SERVER_INFO("PersistentQueue shutdown");
    }
    TcpServerBase::stop(state);
}

SmtpListenerConfig SmtpsServer::listener_config(uint16_t local_port, const ListenerConfig& endpoint) const {
    if (has_inbound_ack_overrides_ && (!local_port || local_port != endpoint.port))
        throw std::runtime_error("SMTP listener identity changed while selecting inbound ACK");
    const auto it = smtp_listeners_.find(endpoint.port);
    if (it != smtp_listeners_.end()) {
        if (it->second.type != endpoint.type)
            throw std::runtime_error("SMTP listener transport differs from its configured policy");
        return it->second;
    }
    SmtpListenerConfig policy;
    static_cast<ListenerConfig&>(policy) = endpoint;
    return policy;
}

std::shared_ptr<SmtpsSession<pr::TcpConnection>> SmtpsServer::make_tcp_session(
    std::unique_ptr<pr::TcpConnection> conn, const ListenerConfig& lc)
{
    const auto policy = listener_config(has_inbound_ack_overrides_ ? conn->get_local_port() : 0, lc);
    auto session = std::make_shared<SmtpsSession<pr::TcpConnection>>(
        this, std::move(conn), m_tcp_fsm);
    session->set_listener_config(policy);
    if (policy.uses_inbound_spool())
        session->set_inbound_spool(m_inboundSpool, m_inboundSpoolWriter, m_inboundSpoolBodyBudget, policy.spool_role);
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    session->set_durable_spool(m_durableSpool);
#endif
    return session;
}

std::shared_ptr<SmtpsSession<pr::SslConnection>> SmtpsServer::make_ssl_session(
    std::unique_ptr<pr::SslConnection> conn, const ListenerConfig& lc)
{
    const auto policy = listener_config(has_inbound_ack_overrides_ ? conn->get_local_port() : 0, lc);
    auto session = std::make_shared<SmtpsSession<pr::SslConnection>>(
        this, std::move(conn), m_ssl_fsm);
    session->set_listener_config(policy);
    if (policy.uses_inbound_spool())
        session->set_inbound_spool(m_inboundSpool, m_inboundSpoolWriter, m_inboundSpoolBodyBudget, policy.spool_role);
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    session->set_durable_spool(m_durableSpool);
#endif
    return session;
}

namespace {
uint64_t dnsbl_now() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}
// zen 对列入 IP 返回 127.0.0.2~7（多列入源组合，阿里内网 DNS 实测还会附带
// 127.0.0.10/11）。回调拿到的 addrs 里任一落在 2~7 即 listed；127.0.100.x
// （限流）、127.255.255.x（查询错误）一律不算，否则 resolver 一限流就全网误杀。
bool dnsbl_listed(const std::vector<std::string>& addrs) {
    for (const auto& a : addrs) {
        const std::string p = "127.0.0.";
        if (a.compare(0, p.size(), p) != 0) continue;
        const int last = atoi(a.c_str() + p.size());
        if (last >= 2 && last <= 7) return true;
    }
    return false;
}
} // namespace

bool SmtpsServer::should_reject_connection(std::string& reason, const std::string& client_ip) const {
    auto cfg = typed_config_snapshot();
    auto state = m_dnsblState;  // shared_ptr：回调捕获它，server 析构后仍安全

    // DNSBL 反垃圾检查（zen.spamhaus.org）。io 线程只查缓存，miss 时
    // fail-open 交 c-ares 异步回填：accept 路径绝不做同步 DNS（旧版每新
    // 连接一次 getaddrinfo，扫描器换连接反复打会阻塞 io）。首次放行的连接
    // 在结果回来前通常已处理完，但 spammer 高频重试会从第二次起被拦。
    if (!cfg->perf_mode && cfg->dnsbl_enabled && !client_ip.empty()) {
        pr::IpMatcher exempt;
        for (const auto& e : cfg->ip_whitelist) exempt.add(e);
        for (const auto& e : cfg->trusted_relay_networks) exempt.add(e);
        std::string reversed;
        in_addr address{};
        if (!exempt.match(client_ip) &&
            inet_pton(AF_INET, client_ip.c_str(), &address) == 1) {
            const auto* bytes = reinterpret_cast<const unsigned char*>(&address.s_addr);
            reversed = std::to_string(bytes[3]) + "." + std::to_string(bytes[2]) + "." +
                       std::to_string(bytes[1]) + "." + std::to_string(bytes[0]);
        }

        if (!reversed.empty()) {
            const auto now = dnsbl_now();
            bool listed = false;
            bool have = false;
            bool start_lookup = false;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                auto it = state->cache.find(client_ip);
                if (it != state->cache.end() && it->second.expires > now) {
                    listed = it->second.listed;
                    have = true;
                } else if (state->inflight.size() < 4096 &&
                           state->inflight.insert(client_ip).second) {
                    start_lookup = true;  // 本线程负责发起，inflight 去重
                }
            }
            if (start_lookup) {
                auto dns = get_dns_resolver();
                if (!dns) {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->inflight.erase(client_ip);
                } else {
                    dns->async_resolve_host(reversed + ".zen.spamhaus.org",
                        [state, client_ip](std::vector<std::string> addrs) {
                            const bool l = dnsbl_listed(addrs);
                            const auto now2 = dnsbl_now();
                            std::lock_guard<std::mutex> lock2(state->mutex);
                            state->inflight.erase(client_ip);
                            // addrs 空：NXDOMAIN（干净）或 DNS 故障，二者不可
                            // 区分，统一 1h 后重查；非空未列入 2h；列入 15min。
                            const uint64_t ttl = l ? 900 : 3600;
                            if (state->cache.size() > 4096) {
                                for (auto it = state->cache.begin(); it != state->cache.end();)
                                    it = (it->second.expires <= now2) ? state->cache.erase(it)
                                                                       : std::next(it);
                                if (state->cache.size() > 4096) state->cache.clear();
                            }
                            state->cache[client_ip] = SmtpsServer::DnsblEntry{l, now2 + ttl};
                        });
                }
            }
            if (have && listed) {
                reason = "DNSBL listed: " + reversed + ".zen.spamhaus.org";
                return true;
            }
        }
    }

    if (cfg->maxConnections > 0 &&
        active_connections_.load(std::memory_order_relaxed) >= cfg->maxConnections) {
        reason = "max connections reached";
        return true;
    }

    if (m_persistentQueue &&
        cfg->persist_max_inflight_mails > 0 &&
        m_persistentQueue->inflight_count() >= cfg->persist_max_inflight_mails) {
        reason = "persist inflight limit reached";
        return true;
    }

    return false;
}

} // namespace mail_system
