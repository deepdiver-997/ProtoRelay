#ifndef MAIL_SYSTEM_OUTBOUND_SERVER_H
#define MAIL_SYSTEM_OUTBOUND_SERVER_H

#include "framework/metrics_server.h"
#include "framework/net/dns_resolver.h"
#include "framework/thread_pool/thread_pool_base.h"
#include "framework/net/client_transport.h"
#include "mail_system/back/mailServer/session/outbound_smtp_session.h"
#include "mail_system/back/mailServer/outbound/outbound_types.hpp"
#include "mail_system/back/mailServer/outbound/outbox_repository.h"
#include <map>
#include <vector>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <chrono>
#include <atomic>


namespace mail_system {
namespace router { class IShardRouter; }
namespace outbound {

// ================================================================
// OutboundServer — 出站投递调度器（事件驱动）
//
//   水位预占 + CAS 单拉取周期：
//   - try_pull() 先判水位，再 CAS 抢占拉取周期
//   - 抢占后预占 BATCH_SIZE，claim 回调中修正
//   - 新入队通知可唤醒退避中的轮询器；DB 任务只由领取路径派发
//   - claim 返回空时指数退避重试，不释放 is_pulling_
//   - 空闲回收由独立 steady_timer 驱动
//   - 不再常驻占用 worker 线程
//
//   实现：见 src/mail_system/back/mailServer/outbound/outbound_server.cpp
//   (non-template 类，仅声明保留在头文件)
// ================================================================
class OutboundServer : public std::enable_shared_from_this<OutboundServer> {
public:
    static constexpr int DEFAULT_MAX_SESSIONS_PER_MX = 4;
    static constexpr int DEFAULT_IDLE_TIMEOUT_SEC = 120;
    static constexpr int DEFAULT_MAX_MX_ENTRIES = 256;
    static constexpr int DEFAULT_BATCH_SIZE = 32;
    static constexpr int64_t LOW_WATERMARK = 16;
    static constexpr int MIN_RETRY_DELAY_SEC = 5;
    static constexpr int MAX_RETRY_DELAY_SEC = 60;

    OutboundServer(std::shared_ptr<pr::ThreadPoolBase> io,
                   std::shared_ptr<pr::ThreadPoolBase> workers,
                   std::shared_ptr<router::IShardRouter> shard_router,
                   std::shared_ptr<pr::IDnsResolver> dns_resolver,
                   OutboundConfig config, std::string local_domain,
                   std::vector<std::string> shard_storage_roots,
                   int max_per_mx = DEFAULT_MAX_SESSIONS_PER_MX,
                   int idle_timeout = DEFAULT_IDLE_TIMEOUT_SEC);

    ~OutboundServer();

    // ── 生命周期 ──────────────────────────────────────────────
    void start();
    void stop();

    // ── 投递入口 ──────────────────────────────────────────────
    void submit(std::unique_ptr<MailDeliveryTask> task, int port = -1); // 无 DB 直投
    void notify_outbox_ready();

    // ── 拉取入口（水位检查 + CAS 抢占） ───────────────────────
    void try_pull();

    // ── 空闲回收 ──────────────────────────────────────────────
    void evict_idle();

    // ── 健康检查 ──────────────────────────────────────────────
    size_t total_sessions() const;
    bool is_running() const;

    const OutboundConfig& config() const;

    // 2026-08-27: metrics 注入。weak_ptr 避免循环引用；未注入时 push no-op。
    // 注入时机：SmtpsServer 启动后调 inject_metrics_to_outbound()
    // （与 SmtpsServer::m_persistentQueue 注入同模式）。
    void set_metrics(std::weak_ptr<pr::MetricsServer> m) { m_metrics = m; }

    // 直投模式（无 outbox 持久化，SmtpsServer 的 use_database=false 中继分支）：
    // submit() 照常工作；但 outbox 拉取（try_pull/claim）与投递结果 DB 记账全部
    // 跳过——没有记录可拉，也不得触碰 shard router 的 DB 池（单槽 mock/受限
    // 连接会被 claim 占死，见 smtps_fsm_concurrency_test 2026-11-13 挂死实录）。
    void set_direct_mode(bool on) { direct_mode_ = on; }

private:
    // 端口解析：static_routes[domain] > ports[0] > 25
    int resolve_port(const std::string& domain) const;

    // 路由目标 host 解析：static_routes[domain] 命中则用静态 host（跳过 DNS）；
    // 未命中返 domain 字符串（让 OutboundSmtpSession 走 DNS 解析）
    std::string resolve_target_host(const std::string& domain) const;
    // DNS 直投目标：同步解析 MX（cares）→ 邮件服务器 IP 列表（含 RFC5321 implicit-A 兜底）。
    // 存到会话的 MX failover 池，connect 逐个尝试。静态/默认路由命中时返回空（不走 MX）。
    std::vector<std::string> resolve_mx_pool(const std::string& domain) const;

    using SessionPtr = std::shared_ptr<OutboundSmtpSession>;
    using SessionList = std::vector<SessionPtr>;
    using CompletionCb = OutboundSmtpSession::CompletionCb;

    // ── DB 拉取（发送到 worker 线程池） ───────────────────────
    void do_claim_batch();
    void on_delivery_complete(std::optional<OutboxLease> lease, smtp::Result result);

    // ── claim 回调：修正水位 + 分发 + 续拉 / 退避重试 ────────
    void on_claim_complete(size_t shard, const std::shared_ptr<DBPool>& db,
                           MailDeliveryTask::Clock::time_point claim_started, std::vector<OutboxRecord> records);

    // ── 退避重试（claim 返回空时） ────────────────────────────
    void schedule_retry();

    // ── 空闲回收定时器（30 秒周期） ───────────────────────────
    void schedule_evict();

    SessionPtr acquire_session(const std::string& mx, int port, bool ready_only = false);
    SessionPtr create_session(const std::string& mx, int port);
    std::shared_ptr<pr::storage::IStorageProvider> outbox_body_storage(size_t shard, const std::string& locator);

    static std::string extract_domain(const std::string& addr);

    // ── 成员 ──────────────────────────────────────────────────
    std::shared_ptr<pr::net::IClientTransportProvider> transports_;
    std::shared_ptr<pr::net::IExecutorProvider> executors_;
    std::shared_ptr<pr::ThreadPoolBase> worker_pool_;
    std::shared_ptr<router::IShardRouter> shard_router_;
    std::shared_ptr<pr::IDnsResolver> dns_resolver_;
    std::string helo_domain_;
    int max_sessions_per_mx_;
    int idle_timeout_sec_;
    std::string worker_id_;
    OutboxRepository repo_;
    CompletionCb completion_cb_;
    const OutboundConfig config_;
    std::vector<std::string> shard_storage_roots_;

    std::atomic<int64_t> pending_count_{0};
    std::atomic<bool> is_pulling_{false};
    std::atomic<bool> outbox_ready_{false};
    size_t next_claim_shard_ = 0; // Accessed only by the active claim worker.
    int retry_delay_sec_ = MIN_RETRY_DELAY_SEC;
    uint64_t retry_generation_ = 0;
    bool retry_waiting_ = false; // Retry state is owned by the scheduler executor.

    mutable std::shared_mutex mutex_;
    std::map<std::string, SessionList> mx_sessions_;
    std::map<std::string, std::chrono::steady_clock::time_point> last_active_;

    std::atomic<bool> running_{false};
    std::shared_ptr<pr::net::IExecutor> scheduler_executor_;
    std::shared_ptr<pr::net::ITimer> evict_timer_;
    std::shared_ptr<pr::net::ITimer> retry_timer_;

    // 2026-08-27: weak_ptr 持 metrics，outbound_server 析构后自动失效。
    std::weak_ptr<pr::MetricsServer> m_metrics;

    // 直投模式（set_direct_mode）：无 outbox 持久化。非 atomic——只在 start()
    // 前的装配窗口写（SmtpsServer 构造线程），运行期只读。
    bool direct_mode_ = false;
};

} // namespace outbound
} // namespace mail_system

#endif // MAIL_SYSTEM_OUTBOUND_SERVER_H
