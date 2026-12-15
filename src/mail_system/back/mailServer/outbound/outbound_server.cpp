// ================================================================
// OutboundServer — 出站投递调度器实现
//
// 实现从 include/mail_system/back/mailServer/outbound_server.h 拆出
// （参考 src/framework/server_base.cpp 与 include/framework/server_base.h
//  的 .h+.cpp 范式）
//
// 拆分原因：原 outbound_server.h 404 行所有实现都 inline 在 class 内
//   加重 include 链传播时间、且与同模块其它文件（outbound_smtp_session.h
//   / outbound_smtp_fsm.h 模板类）混淆 .h/.cpp 范式
// 拆后：.h 仅声明 + 成员，.cpp 实现 21 个函数
// SMTP 协议现由 smtp::ClientSession 共享内核实现；OutboundSmtpSession 是策略适配器。
// ================================================================

#include "mail_system/back/mailServer/outbound_server.h"
#include "mail_system/back/common/logger.h"
#include "mail_system/back/router/i_shard_router.h"
#include "mail_system/back/mailServer/outbound/dns_resolver.h"  // SyncDnsWrapper（MX 解析）
#include <filesystem>
#include <stdexcept>
#include <unordered_set>

namespace mail_system {
namespace outbound {

namespace {
constexpr int kOutboxLeaseSeconds = 120;

std::shared_ptr<pr::net::IExecutor> next_scheduler_executor(
        const std::shared_ptr<pr::net::IExecutorProvider>& executors) {
    if (!executors) throw std::invalid_argument("OutboundServer: runtime must provide executors");
    auto executor = executors->next_executor();
    if (!executor) throw std::runtime_error("OutboundServer: runtime returned an empty executor");
    return executor;
}
} // namespace

// ── 构造 / 析构 ────────────────────────────────────────────
OutboundServer::OutboundServer(std::shared_ptr<pr::ThreadPoolBase> io,
                               std::shared_ptr<pr::ThreadPoolBase> workers,
                               std::shared_ptr<router::IShardRouter> shard_router,
                               std::shared_ptr<pr::IDnsResolver> dns_resolver,
                               OutboundConfig config, std::string local_domain,
                               std::vector<std::string> shard_storage_roots,
                               int max_per_mx, int idle_timeout)
    : transports_(std::dynamic_pointer_cast<pr::net::IClientTransportProvider>(io))
    , executors_(std::dynamic_pointer_cast<pr::net::IExecutorProvider>(io))
    , worker_pool_(std::move(workers))
    , shard_router_(std::move(shard_router))
    , dns_resolver_(std::move(dns_resolver))
    , helo_domain_(!config.helo_domain.empty() && config.helo_domain != "outbound.local"
          ? config.helo_domain : std::move(local_domain))
    , max_sessions_per_mx_(max_per_mx)
    , idle_timeout_sec_(idle_timeout)
    , worker_id_("ob-" + std::to_string(reinterpret_cast<uintptr_t>(this)))
    , config_(std::move(config))
    , shard_storage_roots_(std::move(shard_storage_roots))
    , scheduler_executor_(next_scheduler_executor(executors_))
    , evict_timer_(scheduler_executor_->make_timer())
    , retry_timer_(scheduler_executor_->make_timer())
{
    if (!transports_) throw std::invalid_argument("OutboundServer: runtime must provide client transports");
    if (!worker_pool_ || !shard_router_) throw std::invalid_argument("OutboundServer: worker runtime and router are required");
}

OutboundServer::~OutboundServer() { stop(); }

// ── 生命周期 ────────────────────────────────────────────────
void OutboundServer::start() {
    auto weak = weak_from_this();
    if (weak.expired()) throw std::logic_error("OutboundServer::start requires shared ownership");
    if (running_.exchange(true)) return;
    completion_cb_ = [weak](std::optional<OutboxLease> lease, smtp::Result result) {
        if (auto self = weak.lock(); self && self->running_.load())
            self->on_delivery_complete(std::move(lease), std::move(result));
    };

    // 初始拉取：post 到 worker 池，不占常驻线程（直投模式下 try_pull 空转，
    // 不再 post）
    if (!direct_mode_)
        worker_pool_->post([weak]() { if (auto self = weak.lock()) self->try_pull(); });

    // 空闲回收定时器。直投模式不装：周期定时器是 io_context 上的未完成工作，
    // 会把 IOThreadPool::stop(true) 的自然排空挂到下一个 tick（mock 池 fixture
    // 的退出挂死实录）；直投会话随 stop() 统一关闭，无需 30s 回收。
    if (!direct_mode_) schedule_evict();

    LOG_SMTP_INFO("OutboundServer started: worker={}", worker_id_);
}

void OutboundServer::on_delivery_complete(std::optional<OutboxLease> lease, smtp::Result result) {
    const bool success = result.outcome == smtp::Outcome::Accepted;
    const bool permanent = result.outcome == smtp::Outcome::Rejected || result.outcome == smtp::Outcome::AuthFailed;
    const bool unstarted = result.stage == "queue";
    // 直投没有租约，不触碰 DB；DB 任务只能回写领取时的分片和租约。
    if (lease) {
        const auto response = std::to_string(result.code) + " " + result.stage + " " + result.error;
        const auto router = shard_router_;
        worker_pool_->post([router, lease = std::move(*lease), success, permanent, unstarted, response] {
            OutboxWriteResult saved = OutboxWriteResult::error;
            try {
                if (auto db = router->get_db_pool(lease.source_shard)) {
                    OutboxRepository repo;
                    if (unstarted) saved = repo.defer_unstarted(*db, lease.record_id, lease.owner, 5);
                    else if (success) saved = repo.mark_sent(*db, lease.record_id, lease.owner, response);
                    else if (permanent) saved = repo.mark_dead(*db, lease.record_id, lease.owner, response);
                    else saved = repo.mark_retry(*db, lease.record_id, lease.owner, response, 30);
                }
            } catch (...) {} // The lease remains reclaimable after a DB failure.
            if (saved == OutboxWriteResult::stale)
                LOG_SMTP_INFO("Outbound: ignored stale result shard={} record_id={}", lease.source_shard, lease.record_id);
            else if (saved == OutboxWriteResult::error)
                LOG_SMTP_ERROR("Outbound: result persistence failed shard={} record_id={}", lease.source_shard, lease.record_id);
        });
    }

    // 2026-08-27: 投递结果 metrics。domain label 在此 lambda 拿不到（task
    // 已 reset），仅用 {} 标签。counts 数本身比按域分桶价值高（聚合告警阈值）。
    if (!unstarted) {
        if (auto m = m_metrics.lock())
            m->inc_counter(success ? "protorelay_outbound_delivered_total"
                                   : permanent ? "protorelay_outbound_bounced_total"
                                               : "protorelay_outbound_deferred_total", {}, 1);
    }

    // 计数递减和 try_pull 立即可执行（不依赖 DB 写入结果）；直投模式下
    // try_pull 是空操作。
    int64_t prev = pending_count_.fetch_sub(1) - 1;
    if (prev < LOW_WATERMARK) try_pull();
}

void OutboundServer::stop() {
    if (!running_.exchange(false)) return;

    // 取消定时器
    auto evict = evict_timer_;
    auto retry = retry_timer_;
    scheduler_executor_->post([evict, retry] { evict->cancel(); retry->cancel(); });

    std::unique_lock<std::shared_mutex> lk(mutex_);
    for (auto& [mx, sessions] : mx_sessions_)
        for (auto& s : sessions)
            if (s) s->close();
    mx_sessions_.clear();
    LOG_SMTP_INFO("OutboundServer stopped");
}

// ── 投递入口 ────────────────────────────────────────────────
void OutboundServer::submit(std::unique_ptr<MailDeliveryTask> task, int port) {
    if (!running_.load()) { LOG_SMTP_WARN("Outbound: submit while stopped"); return; }
    if (!direct_mode_ || task->lease) {
        LOG_SMTP_ERROR("Outbound: direct submit is not allowed for DB delivery");
        return;
    }
    std::string domain = extract_domain(task->recipient);
    if (domain.empty()) return;

    // 2026-08-27: 外部 submit 入口的 attempts 计数（on_claim_complete 是内部
    // 拉取路径，那里再 push 一次，外部 submit 直接跳过外层路由）。
    if (auto m = m_metrics.lock()) {
        m->inc_counter("protorelay_outbound_attempts_total", {{"domain", domain}}, 1);
    }

    // 端口解析顺序：static_routes[domain] > ports[0] > 25
    int target_port = (port > 0) ? port : resolve_port(domain);
    // target_host: static_routes 命中时是 IP/host（跳过 DNS），否则是 domain
    std::string target_host = resolve_target_host(domain);
    pending_count_.fetch_add(1);
    auto session = acquire_session(target_host, target_port);
    if (session) {
        // DNS 直投（无 static/default 路由 → target_host == 裸域名）→ 同步解析 MX，
        // 注入会话 failover 池，connect 逐个尝试真实邮件服务器 IP。
        if (target_host == domain) {
            auto pool = resolve_mx_pool(domain);
            if (!pool.empty()) session->set_mx_pool(std::move(pool));
        }
        session->submit(std::move(task));
    } else {
        pending_count_.fetch_sub(1);
    }
}

void OutboundServer::notify_outbox_ready() {
    if (!running_.load() || direct_mode_ || outbox_ready_.exchange(true)) return;
    scheduler_executor_->post([weak = weak_from_this()] {
        auto self = weak.lock();
        if (!self || !self->running_.load() || !self->outbox_ready_.load()) return;
        if (!self->retry_waiting_) {
            self->try_pull();
            return;
        }
        // The idle retry retains the claim slot; take it over without a second claim.
        self->retry_waiting_ = false;
        ++self->retry_generation_;
        self->retry_timer_->cancel();
        self->retry_delay_sec_ = MIN_RETRY_DELAY_SEC;
        self->pending_count_.fetch_add(DEFAULT_BATCH_SIZE, std::memory_order_relaxed);
        self->do_claim_batch();
    });
}

// ── 拉取入口（水位检查 + CAS 抢占） ─────────────────────────
void OutboundServer::try_pull() {
    if (!running_.load()) return;
    // 直投模式没有 outbox：不拉取、不触碰 DB 池
    if (direct_mode_) return;
    // 快速路径：水位够高直接返回，无 CAS 开销
    if (pending_count_.load(std::memory_order_relaxed) >= LOW_WATERMARK)
        return;

    // CAS 抢占拉取周期
    bool expected = false;
    if (!is_pulling_.compare_exchange_strong(expected, true))
        return;

    // 预占水位：claim 返回后修正
    pending_count_.fetch_add(DEFAULT_BATCH_SIZE, std::memory_order_relaxed);
    do_claim_batch();
}

// ── 空闲回收 ────────────────────────────────────────────────
void OutboundServer::evict_idle() {
    auto now = std::chrono::steady_clock::now();
    std::unique_lock<std::shared_mutex> lk(mutex_);

    for (auto it = mx_sessions_.begin(); it != mx_sessions_.end();) {
        auto& sessions = it->second;
        sessions.erase(
            std::remove_if(sessions.begin(), sessions.end(),
                [](const SessionPtr& s) { return !s || (s->state() == SessionState::CLOSED && s->queue_size() == 0); }),
            sessions.end());

        bool all_idle = true;
        for (auto& s : sessions) {
            if (s->queue_size() > 0 || s->has_active_task()) {
                all_idle = false;
                last_active_[it->first] = now;
                break;
            }
        }

        if (all_idle && sessions.empty()) {
            last_active_.erase(it->first);
            it = mx_sessions_.erase(it);
        } else if (all_idle) {
            auto li = last_active_.find(it->first);
            auto last = (li != last_active_.end()) ? li->second : now;
            if (now - last > std::chrono::seconds(idle_timeout_sec_)) {
                for (auto& s : sessions) {
                    s->close();
                }
                sessions.clear();
                last_active_.erase(it->first);
                it = mx_sessions_.erase(it);
            } else {
                ++it;
            }
        } else {
            ++it;
        }
    }

    while (mx_sessions_.size() > static_cast<size_t>(DEFAULT_MAX_MX_ENTRIES)) {
        auto oldest = mx_sessions_.begin();
        auto oldest_t = now;
        for (auto mi = mx_sessions_.begin(); mi != mx_sessions_.end(); ++mi) {
            auto li = last_active_.find(mi->first);
            auto t = (li != last_active_.end()) ? li->second
                : std::chrono::steady_clock::time_point::min();
            if (t < oldest_t) { oldest_t = t; oldest = mi; }
        }
        for (auto& s : oldest->second) {
            s->close();
        }
        last_active_.erase(oldest->first);
        mx_sessions_.erase(oldest);
    }
}

// ── 健康检查 ────────────────────────────────────────────────
size_t OutboundServer::total_sessions() const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    size_t n = 0;
    for (auto& [mx, sessions] : mx_sessions_) n += sessions.size();
    return n;
}

bool OutboundServer::is_running() const { return running_.load(); }

// ── 配置注入 ────────────────────────────────────────────────
const OutboundConfig& OutboundServer::config() const { return config_; }

// ── 私有：端口/host 解析 ────────────────────────────────────
int OutboundServer::resolve_port(const std::string& domain) const {
    auto it = config_.static_routes.find(domain);
    if (it != config_.static_routes.end() && it->second.port > 0)
        return it->second.port;
    // catch-all 兜底路由：无逐域 static_route 时用 default_route.port（若配置）
    if (config_.default_route.port > 0)
        return config_.default_route.port;
    if (!config_.ports.empty()) return config_.ports[0];
    return 25;
}

std::string OutboundServer::resolve_target_host(const std::string& domain) const {
    auto it = config_.static_routes.find(domain);
    if (it != config_.static_routes.end() && !it->second.host.empty())
        return it->second.host;
    // catch-all 兜底路由：配了 default_route.host 则外投发往它（跳过 DNS MX）；默认空走 DNS
    if (!config_.default_route.host.empty())
        return config_.default_route.host;
    return domain;
}

std::vector<std::string> OutboundServer::resolve_mx_pool(const std::string& domain) const {
    std::vector<std::string> out;
    if (domain.empty()) return out;
    auto resolver = dns_resolver_;
    if (!resolver) return out;
    outbound::SyncDnsWrapper sync(*resolver);
    std::unordered_set<std::string> seen;
    auto mx_records = sync.resolve_mx(domain);
    for (const auto& mx : mx_records) {
        std::string h = mx.host;
        while (!h.empty() && h.back() == '.') h.pop_back();   // 去尾点
        if (h.empty()) continue;
        for (const auto& addr : sync.resolve_host_addresses(h)) {
            if (!addr.empty() && seen.insert(addr).second) out.push_back(addr);
        }
    }
    // RFC 5321 implicit-MX 兜底：无 MX 时把目标域名自身当邮件主机（A 记录）
    if (out.empty()) {
        for (const auto& addr : sync.resolve_host_addresses(domain)) {
            if (!addr.empty() && seen.insert(addr).second) out.push_back(addr);
        }
    }
    return out;
}

// ── 私有：DB 拉取（发送到 worker 线程池） ────────────────────
void OutboundServer::do_claim_batch() {
    // Commits that notified before this point are visible to the new claim.
    outbox_ready_.exchange(false);
    worker_pool_->post([weak = weak_from_this()] {
        auto self = weak.lock();
        if (!self || !self->running_.load()) return;
        const auto count = self->shard_router_ ? self->shard_router_->shard_count() : 0;
        // Start after the last successful shard to avoid starving quieter shards.
        for (size_t i = 0; i < count; ++i) {
            const auto shard = self->next_claim_shard_ % count;
            self->next_claim_shard_ = (shard + 1) % count;
            std::shared_ptr<DBPool> db;
            std::vector<OutboxRecord> records;
            const auto claim_started = MailDeliveryTask::Clock::now();
            try {
                db = self->shard_router_->get_db_pool(shard);
                if (db) records = self->repo_.claim_batch(*db, DEFAULT_BATCH_SIZE, kOutboxLeaseSeconds);
            } catch (...) {
                LOG_SMTP_ERROR("Outbound: claim failed shard={}", shard);
            }
            if (!records.empty()) {
                self->on_claim_complete(shard, db, claim_started, std::move(records));
                return;
            }
        }
        self->on_claim_complete(0, {}, {}, {});
    });
}

// ── 私有：claim 回调 ────────────────────────────────────────
void OutboundServer::on_claim_complete(size_t shard, const std::shared_ptr<DBPool>& db,
                                       MailDeliveryTask::Clock::time_point claim_started,
                                       std::vector<OutboxRecord> records) {
    if (!running_.load()) return;
    int pulled = static_cast<int>(records.size());
    LOG_SMTP_INFO("Outbound: on_claim_complete pulled={}", pulled);

    // 修正预占水位（只会少不会多，over >= 0）
    int over = DEFAULT_BATCH_SIZE - pulled;
    if (over > 0)
        pending_count_.fetch_sub(over, std::memory_order_relaxed);

    // 无记录：退避重试，不释放 is_pulling_
    if (records.empty()) {
        schedule_retry();
        return;
    }

    // 有数据，重置退避延迟
    scheduler_executor_->post([weak = weak_from_this()] {
        if (auto self = weak.lock()) self->retry_delay_sec_ = MIN_RETRY_DELAY_SEC;
    });

    for (auto& rec : records) {
        OutboxLease lease{rec.id, shard, std::move(rec.lease_owner)};
        try {
            const auto domain = extract_domain(rec.recipient);
            const auto target_port = resolve_port(domain);
            const auto target_host = resolve_target_host(domain);
            if (auto session = acquire_session(target_host, target_port, true)) {
                auto task = std::make_unique<MailDeliveryTask>();
                task->mail_id = rec.mail_id;
                task->lease = lease;
                task->sender = rec.sender;
                task->recipient = rec.recipient;
                task->mail_ptr = repo_.load_mail(*db, rec.mail_id);
                if (task->mail_ptr) task->body_storage = outbox_body_storage(shard, task->mail_ptr->body_path);
                task->attempt_count = rec.attempt_count;
                task->max_attempts = rec.max_attempts;
                task->created_at = claim_started;
                task->ttl = std::chrono::seconds(kOutboxLeaseSeconds - 1); // SQL uses whole seconds.
                if (target_host == domain) {
                    auto pool = resolve_mx_pool(domain);
                    if (!pool.empty()) session->set_mx_pool(std::move(pool));
                }
                if (auto m = m_metrics.lock())
                    m->inc_counter("protorelay_outbound_attempts_total", {{"domain", domain}}, 1);
                LOG_SMTP_INFO("Outbound: dispatching mail_id={} recipient={} target_host={} port={}",
                              rec.mail_id, rec.recipient, target_host, target_port);
                session->submit(std::move(task));
                continue;
            }
        } catch (...) {
            LOG_SMTP_ERROR("Outbound: dispatch failed shard={} record_id={}", shard, rec.id);
            on_delivery_complete(std::move(lease), {smtp::Outcome::TemporaryFailure, 0, "dispatch", "cannot dispatch outbox task"});
            continue;
        }
        // No free MX slot. Do not charge an attempt for this unused reservation.
        if (running_.load()) {
            on_delivery_complete(std::move(lease), {smtp::Outcome::TemporaryFailure, 0, "queue", "all MX sessions busy"});
        } else {
            pending_count_.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    // 水位仍低 → 链式续拉，不释放 is_pulling_
    if (pending_count_.load(std::memory_order_relaxed) < LOW_WATERMARK) {
        pending_count_.fetch_add(DEFAULT_BATCH_SIZE, std::memory_order_relaxed);
        do_claim_batch();
    } else {
        is_pulling_.store(false);
        try_pull(); // A delivery may have completed while the claim slot was held.
    }
}

// ── 私有：退避重试（claim 返回空时） ─────────────────────────
void OutboundServer::schedule_retry() {
    auto weak = weak_from_this();
    scheduler_executor_->post([weak] {
        auto self = weak.lock();
        if (!self || !self->running_.load()) return;
        if (self->outbox_ready_.load()) {
            self->retry_delay_sec_ = MIN_RETRY_DELAY_SEC;
            self->pending_count_.fetch_add(DEFAULT_BATCH_SIZE, std::memory_order_relaxed);
            self->do_claim_batch();
            return;
        }
        self->retry_delay_sec_ = std::min(self->retry_delay_sec_ * 2, MAX_RETRY_DELAY_SEC);
        self->retry_waiting_ = true;
        const auto generation = ++self->retry_generation_;
        self->retry_timer_->expires_after(std::chrono::seconds(self->retry_delay_sec_));
        self->retry_timer_->async_wait([weak, generation](const std::error_code& ec) {
            auto self = weak.lock();
            if (ec || !self || !self->running_.load() || generation != self->retry_generation_) return;
            self->retry_waiting_ = false;
            self->pending_count_.fetch_add(DEFAULT_BATCH_SIZE, std::memory_order_relaxed);
            self->do_claim_batch();
        });
    });
}

void OutboundServer::schedule_evict() {
    auto weak = weak_from_this();
    scheduler_executor_->post([weak] {
        auto self = weak.lock();
        if (!self || !self->running_.load()) return;
        self->evict_timer_->expires_after(std::chrono::seconds(30));
        self->evict_timer_->async_wait([weak](const std::error_code& ec) {
            auto self = weak.lock();
            if (ec || !self || !self->running_.load()) return;
            self->evict_idle();
            self->schedule_evict();
        });
    });
}

std::shared_ptr<pr::storage::IStorageProvider> OutboundServer::outbox_body_storage(size_t shard, const std::string& locator) {
    // Shards can share a DB pool. Explicit shard roots are local-file overrides;
    // their persisted locators identify the exact mail directory without trying reads.
    const auto parent = std::filesystem::path(locator).lexically_normal().parent_path();
    const auto count = std::min(shard_storage_roots_.size(), shard_router_->shard_count());
    std::optional<size_t> default_storage;
    for (size_t i = 0; i < count; ++i) {
        const auto& root = shard_storage_roots_[i];
        if (root.empty()) {
            default_storage = i;
        } else if (parent == (std::filesystem::path(root) / "mail").lexically_normal()) {
            return shard_router_->get_storage(i);
        }
    }
    // Non-local locators use the shared/default provider. Routed providers share
    // the same source registry, including for shards with a local override.
    if (shard < count && !shard_storage_roots_[shard].empty() && default_storage)
        return shard_router_->get_storage(*default_storage);
    return shard_router_->get_storage(shard);
}

// ── 私有：session 池管理 ────────────────────────────────────
OutboundServer::SessionPtr OutboundServer::acquire_session(const std::string& mx, int port, bool ready_only) {
    std::unique_lock<std::shared_mutex> lk(mutex_);
    if (!running_.load()) return {};
    const auto endpoint = mx + '\0' + std::to_string(port);
    last_active_[endpoint] = std::chrono::steady_clock::now();

    auto it = mx_sessions_.find(endpoint);
    if (it != mx_sessions_.end()) {
        auto& sessions = it->second;
        sessions.erase(
            std::remove_if(sessions.begin(), sessions.end(),
                [](const SessionPtr& s) { return !s || (s->state() == SessionState::CLOSED && s->queue_size() == 0); }),
            sessions.end());

        SessionPtr best;
        size_t min_q = SIZE_MAX;
        for (auto& s : sessions) {
            size_t qs = s->queue_size();
            if (qs < min_q) { min_q = qs; best = s; }
        }
        if (best && min_q < (ready_only ? 1 : 100)) return best;

        if (sessions.size() < static_cast<size_t>(max_sessions_per_mx_)) {
            auto new_s = create_session(mx, port);
            sessions.push_back(new_s);
            return new_s;
        }
        return ready_only ? SessionPtr{} : best;
    }

    auto new_s = create_session(mx, port);
    mx_sessions_[endpoint] = {new_s};
    return new_s;
}

OutboundServer::SessionPtr OutboundServer::create_session(const std::string& mx, int port) {
    auto transports = transports_;
    auto worker = worker_pool_;
    auto s = std::make_shared<OutboundSmtpSession>(
        [transports] { return transports->make_client_transport(); }, executors_->next_executor(),
        [worker](std::function<void()> job) { worker->post(std::move(job)); }, mx, port, helo_domain_, m_metrics);
    s->set_outbound_config(config_);
    if (completion_cb_) s->set_completion_cb(completion_cb_);
    return s;
}

std::string OutboundServer::extract_domain(const std::string& addr) {
    auto at = addr.find('@');
    if (at != std::string::npos) return addr.substr(at + 1);
    return addr;
}

} // namespace outbound
} // namespace mail_system
