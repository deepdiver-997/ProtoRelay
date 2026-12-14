#ifndef TRADITIONAL_SMTPS_FSM_H
#define TRADITIONAL_SMTPS_FSM_H

#include "framework/session_base.h"
#include "framework/fsm/fsm_engine.h"
#include "framework/storage/i_read_stream.h"
#include "framework/thread_pool/thread_pool_base.h"
#include "mail_system/back/entities/mail.h"
#include "mail_system/back/common/logger.h"
#include "mail_system/back/common/auth_cache.h"
#include "mail_system/back/common/account_policy.h"
#include "mail_system/back/persist_storage/persistent_queue.h"
#include "mail_system/back/mailServer/fsm/smtps/smtps_types.hpp"
#include "mail_system/back/mailServer/fsm/smtps/smtps_desc.h"
#include "mail_system/back/router/i_shard_router.h"
#include "mail_system/back/algorithm/snow.h"
#include "mail_system/back/algorithm/smtp_utils.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mail_system {

struct ServerConfig;
template <typename ConnectionType>
class SmtpsSession;  // 前向声明

// Holds the fsm engine instead of inheriting pr::FsmBase: dispatch, guard
// replies and the transition write points now live in the engine (design
// §3.2/§4 step 2a). Protocol behavior (handlers, policies, async wrappers) is
// unchanged; the guard/handler tables moved to make_smtps_desc + register_.
template <typename ConnectionType>
class TraditionalSmtpsFsm {
public:
    using Engine = pr::fsm::Engine<ConnectionType, SmtpsState, SmtpsEvent>;

protected:
    std::shared_ptr<pr::ThreadPoolBase> m_ioThreadPool;
    std::shared_ptr<pr::ThreadPoolBase> m_workerThreadPool;
    std::shared_ptr<router::IShardRouter> m_shardRouter;
    std::shared_ptr<IMailboxCache> m_mailboxCache;
    std::shared_ptr<mail_system::persist_storage::PersistentQueue> m_persistentQueue;

public:
    std::shared_ptr<AuthCache> m_authCache = std::make_shared<AuthCache>();
    // RCPT TO 校验缓存（独立于认证缓存，缓存用户存在性 status：1=存在 0=不存在）
    std::shared_ptr<AuthCache> m_recipientCache = std::make_shared<AuthCache>();
    // RCPT 别名展开缓存（mail_aliases，alias→target 多行=邮件组）：地址 → 投递目标
    // 列表；空 vector = 已确认非别名（负缓存）。public 供测试注入，与 m_recipientCache 同。
    std::shared_ptr<LruCache<std::string, std::vector<std::string>>> m_aliasCache =
        std::make_shared<LruCache<std::string, std::vector<std::string>>>(10000, std::chrono::seconds(300));

    std::shared_ptr<AccountPolicy> account_policy_;
    Engine engine_;

public:
    TraditionalSmtpsFsm(
        std::shared_ptr<pr::ThreadPoolBase> io_thread_pool,
        std::shared_ptr<pr::ThreadPoolBase> worker_thread_pool,
        std::shared_ptr<persist_storage::PersistentQueue> persistent_queue,
        std::shared_ptr<router::IShardRouter> shard_router
    ) : m_ioThreadPool(io_thread_pool),
        m_workerThreadPool(worker_thread_pool),
        m_shardRouter(std::move(shard_router)),
        m_persistentQueue(persistent_queue),
        engine_(make_smtps_desc(/*allow_starttls=*/!std::is_same_v<ConnectionType, pr::SslConnection>)) {
        account_policy_ = std::make_shared<AccountPolicy>(m_shardRouter, m_authCache, m_workerThreadPool);
        account_policy_->set_recipient_caches(m_recipientCache, m_aliasCache);
        // 旧 on_invalid_transition 在回 500 之外还 set_error(InvalidCommand)；
        // desc 的回复格式化器拿不到 session，经引擎 violation observer 补上。
        // Engine 是依赖别名：嵌套类型须经 typename 引入局部别名（GCC 生产工具链强制）。
        using SessionPtr = typename Engine::SessionPtr;
        engine_.set_violation_observer(
            [](const SessionPtr& s) { s->set_error(pr::SessionError::InvalidCommand); });
        register_handlers();
    }

    ~TraditionalSmtpsFsm() = default;
    void set_authenticator(std::shared_ptr<IAccountAuthenticator> authenticator) {
        account_policy_->set_authenticator(std::move(authenticator));
    }


    void set_mailbox_cache(std::shared_ptr<IMailboxCache> cache) { m_mailboxCache = cache; }
    std::shared_ptr<IMailboxCache> get_mailbox_cache() const { return m_mailboxCache; }

    // 处理事件
    void process_event(std::shared_ptr<pr::SessionBase<ConnectionType>> session, SmtpsEvent event);
    void auto_process_event(std::shared_ptr<pr::SessionBase<ConnectionType>> session);

    // 获取状态名称
    static std::string get_state_name(SmtpsState state);

    // 获取事件名称
    static std::string get_event_name(SmtpsEvent event);

    using AuthCallback = std::function<void(bool ok, int shard)>;
    // session 用 shared_ptr 保活：异步 DB 回调（真异步 worker 线程）期间 session 不会提前析构
    void auth_user_async(std::shared_ptr<pr::SessionBase<ConnectionType>> session,
                         const std::string& mail_address,
                         const std::string& password, AuthCallback cb);

    // RCPT TO 校验：异步检查本地收件人是否存在（回调 exists=true 表示存在且 status=1）
    void user_exists_async(std::shared_ptr<pr::SessionBase<ConnectionType>> session,
                           const std::string& mail_address,
                           std::function<void(bool exists)> cb);

    // RCPT TO 收件人解析（2026-10-18 别名/邮件组）：真实用户 → {地址本身}；
    // 别名 → 全部在用目标（已由 build_alias_targets_query 的 JOIN users 保证，
    // 天然无 alias→alias 链）；两者皆非 → 空列表（调用方回 550）。
    void resolve_recipient_async(std::shared_ptr<pr::SessionBase<ConnectionType>> session,
                                 const std::string& mail_address,
                                 std::function<void(std::vector<std::string> targets)> cb);

    // 别名目标查询（m_aliasCache 缓存 → DB）。DB 故障/无连接按非别名处理返回空
    // 且不写负缓存（提交路径对空结果回退为"原样接受"，不能把故障固化 5 分钟）。
    void alias_targets_async(std::shared_ptr<pr::SessionBase<ConnectionType>> session,
                             const std::string& alias_address,
                             std::function<void(std::vector<std::string> targets)> cb);

    // 每日发信配额：认证账号 MAIL FROM 时原子占用今日一个配额（条件 UPDATE + ROW_COUNT）。
    // 回调 allowed=true 表示占用成功（或配额关闭/DB 故障 fail-open）；false = 超限。
    // session pause 由调用方武定的引擎 Transition 承担（fsm 2b：包装不再自带 pause，
    // 回调经 executor post 仍在连接线程执行）。
    void check_send_quota_async(std::shared_ptr<pr::SessionBase<ConnectionType>> session,
                                const std::string& mail_address,
                                std::function<void(bool allowed)> cb);


private:
    static void cleanup_streamed_attachments(SmtpsContext* ctx);

    void register_handlers();

    void handle_init_connect(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    void handle_greeting_ehlo(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    void handle_wait_auth_starttls(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    void handle_wait_auth_auth(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    void handle_plain_auth_response(std::shared_ptr<pr::SessionBase<ConnectionType>> session,
                                    std::string_view response);
    void verify_auth_attempt(std::shared_ptr<pr::SessionBase<ConnectionType>> session,
                             std::string username, const std::string& password, const char* mechanism);
    void reject_auth_response(std::shared_ptr<pr::SessionBase<ConnectionType>> session, bool canceled);
    void handle_wait_auth_username(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    void handle_wait_auth_password(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    void handle_wait_auth_mail_from(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    void handle_wait_mail_from_mail_from(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    void handle_rset(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    void handle_wait_rcpt_to_rcpt_to(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    void handle_wait_data_data(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    void handle_in_message_data(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    void handle_in_message_data_end(std::shared_ptr<pr::SessionBase<ConnectionType>> session);

    // DATA_END 在 commit_body_async 回调（本地内联 / 远程 provider 线程）之后的
    // 收尾：MIME 预解析（异步读）→ 入站校验 → 入队 + 250/451。transition 是
    // handle_in_message_data_end 武定的引擎转移（pause 即刻生效），全链出口经
    // finish/finish_closing 收口。
    static void finish_data_end_after_commit(
        std::shared_ptr<pr::SessionBase<ConnectionType>> session,
        std::shared_ptr<typename Engine::Transition> transition);

    // 在只读视图上做 MIME 预解析并写 sidecar。static：回调里无 this 可用。
    static void parse_and_save_mime_tree(std::shared_ptr<pr::SessionBase<ConnectionType>> session,
                                         std::string_view raw);

    // MIME 预解析之后的收尾：入站校验（可选异步）→ 入队 + 250/451。
    static void finish_data_end_after_read(
        std::shared_ptr<pr::SessionBase<ConnectionType>> session,
        std::shared_ptr<typename Engine::Transition> transition,
        std::shared_ptr<const ServerConfig> cfg,
        std::shared_ptr<const pr::IReadStream> raw = {});
    void handle_wait_quit_quit(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    void handle_timeout(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    void handle_error(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
    // 空行（EMPTY 事件）：静默吞掉，自环收口续读。
    void handle_empty(std::shared_ptr<pr::SessionBase<ConnectionType>> session);
};

} // namespace mail_system


#endif // TRADITIONAL_SMTPS_FSM_H
