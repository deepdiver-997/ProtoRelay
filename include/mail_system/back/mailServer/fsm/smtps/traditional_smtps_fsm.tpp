#ifndef TRADITIONAL_SMTPS_FSM_TPP
#define TRADITIONAL_SMTPS_FSM_TPP

#include "mail_system/back/algorithm/smtp_utils.h"
#include "mail_system/back/common/mail_crypto.h"
#include "mail_system/back/common/safe_parse.h"
#include "mail_system/back/inbound/inbound_verifier.h"
#include "mail_system/back/mailServer/idle_push_registry.h"
#include "mail_system/back/storage/i_storage_provider.h"
#include "mail_system/back/common/mime_parser.h"
#include <filesystem>
#include <stdexcept>
#include "mail_system/back/mailServer/session/smtps_session.h"
#include "mail_system/back/mailServer/smtps_server.h"
#include <arpa/inet.h>

namespace mail_system {

namespace {

// trusted_relay_networks 匹配：条目为精确 IP（含 IPv6）或 IPv4 CIDR。
// 精确条目走字符串比较；CIDR 用 inet_pton 转主机序后按前缀比较，解析失败则跳过该条目。
// 前缀用严格解析：这段跑在 io 线程的 RCPT handler 里，std::stoi 遇到 "10.0.0.0/" 或
// "/x" 这类配置笔误会抛 invalid_argument 穿出 handler，io 线程的 run() 退出后不再重进，
// 挂在该 io_context 上的全部连接静默僵死；而宽松解析把坏前缀当成 0 = 信任全网 = 开放中继。
inline bool ip_in_trusted_networks(const std::string& ip,
                                   const std::vector<std::string>& networks) {
    if (ip.empty() || networks.empty()) return false;
    for (const auto& entry : networks) {
        if (entry == ip) return true;
        const auto slash = entry.find('/');
        if (slash == std::string::npos) continue;

        uint64_t prefix = 0;
        if (!parse_uint(std::string_view(entry).substr(slash + 1), prefix) || prefix > 32) continue;

        struct in_addr base{}, addr{};
        if (inet_pton(AF_INET, entry.substr(0, slash).c_str(), &base) != 1 ||
            inet_pton(AF_INET, ip.c_str(), &addr) != 1) {
            continue;  // 非 IPv4 CIDR/IPv4 客户端：只可能被上面的精确匹配命中
        }
        const uint32_t mask = prefix == 0 ? 0u : ~0u << (32 - prefix);
        if ((ntohl(base.s_addr) & mask) == (ntohl(addr.s_addr) & mask)) return true;
    }
    return false;
}

// 密码校验见 common/bcrypt.h::verify_password_hash（bcrypt / MD5 / 明文自动识别，
// 三协议共用）；原先此处的文件内副本已并入。
} // namespace

// ========== 工具函数实现 ==========
template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::cleanup_streamed_attachments(SmtpsContext* ctx) {
    if (ctx) algorithm::cleanup_streamed_attachments(*ctx);
}

// ========== 初始化 ==========
template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::register_handlers() {
    // Guards/replies live in make_smtps_desc(); handlers mirror the previous
    // init_state_handlers registration exactly.
    auto add = [this](SmtpsState s, SmtpsEvent e,
                      void (TraditionalSmtpsFsm::*handler)(
                          std::shared_ptr<pr::SessionBase<ConnectionType>>)) {
        engine_.add_handler(s, e, [this, handler](std::shared_ptr<pr::SessionBase<ConnectionType>> session) {
            (this->*handler)(std::move(session));
        });
    };

    add(SmtpsState::INIT, SmtpsEvent::CONNECT,
        &TraditionalSmtpsFsm::handle_init_connect);
    add(SmtpsState::WAIT_EHLO, SmtpsEvent::EHLO,
        &TraditionalSmtpsFsm::handle_greeting_ehlo);
    add(SmtpsState::GREETING, SmtpsEvent::EHLO,
        &TraditionalSmtpsFsm::handle_greeting_ehlo);

    // STARTTLS 行/句柄随连接类型门控（desc 侧 allow_starttls 同一条件）
    if constexpr (!std::is_same_v<ConnectionType, pr::SslConnection>)
        add(SmtpsState::WAIT_AUTH, SmtpsEvent::STARTTLS,
            &TraditionalSmtpsFsm::handle_wait_auth_starttls);

    add(SmtpsState::WAIT_AUTH, SmtpsEvent::AUTH,
        &TraditionalSmtpsFsm::handle_wait_auth_auth);
    add(SmtpsState::WAIT_AUTH, SmtpsEvent::EHLO,
        &TraditionalSmtpsFsm::handle_greeting_ehlo);
    add(SmtpsState::WAIT_AUTH_USERNAME, SmtpsEvent::AUTH,
        &TraditionalSmtpsFsm::handle_wait_auth_username);
    add(SmtpsState::WAIT_AUTH_PASSWORD, SmtpsEvent::AUTH,
        &TraditionalSmtpsFsm::handle_wait_auth_password);
    add(SmtpsState::WAIT_AUTH, SmtpsEvent::MAIL_FROM,
        &TraditionalSmtpsFsm::handle_wait_auth_mail_from);
    add(SmtpsState::WAIT_MAIL_FROM, SmtpsEvent::MAIL_FROM,
        &TraditionalSmtpsFsm::handle_wait_mail_from_mail_from);
    add(SmtpsState::WAIT_RCPT_TO, SmtpsEvent::RCPT_TO,
        &TraditionalSmtpsFsm::handle_wait_rcpt_to_rcpt_to);
    add(SmtpsState::WAIT_RCPT_TO, SmtpsEvent::DATA,
        &TraditionalSmtpsFsm::handle_wait_data_data);
    add(SmtpsState::WAIT_RCPT_TO, SmtpsEvent::MAIL_FROM,
        &TraditionalSmtpsFsm::handle_wait_auth_mail_from);
    add(SmtpsState::WAIT_DATA, SmtpsEvent::DATA,
        &TraditionalSmtpsFsm::handle_wait_data_data);
    add(SmtpsState::IN_MESSAGE, SmtpsEvent::DATA,
        &TraditionalSmtpsFsm::handle_in_message_data);
    add(SmtpsState::IN_MESSAGE, SmtpsEvent::DATA_END,
        &TraditionalSmtpsFsm::handle_in_message_data_end);
    for (auto state : smtp_rset_states)
        add(state, SmtpsEvent::RSET, &TraditionalSmtpsFsm::handle_rset);

    for (int i = 1; i < static_cast<int>(SmtpsState::WAIT_QUIT) + 1; ++i)
        add(static_cast<SmtpsState>(i), SmtpsEvent::QUIT,
            &TraditionalSmtpsFsm::handle_wait_quit_quit);
    add(SmtpsState::WAIT_QUIT, SmtpsEvent::MAIL_FROM,
        &TraditionalSmtpsFsm::handle_wait_auth_mail_from);

    for (int i = 0; i < static_cast<int>(SmtpsState::WAIT_QUIT) + 1; ++i) {
        add(static_cast<SmtpsState>(i), SmtpsEvent::ERROR,
            &TraditionalSmtpsFsm::handle_error);
        add(static_cast<SmtpsState>(i), SmtpsEvent::TIMEOUT,
            &TraditionalSmtpsFsm::handle_timeout);
        add(static_cast<SmtpsState>(i), SmtpsEvent::EMPTY,
            &TraditionalSmtpsFsm::handle_empty);
    }
}

// ========== 事件处理 ==========
template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::process_event(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session, SmtpsEvent event)
{
    if constexpr (ENABLE_SMTP_DETAIL_DEBUG_LOG) {
        LOG_SMTP_DETAIL_DEBUG("Current State: {}, Event: {}",
            TraditionalSmtpsFsm<ConnectionType>::get_state_name(static_cast<SmtpsState>(session->get_current_state())),
            TraditionalSmtpsFsm<ConnectionType>::get_event_name(event));
    }
    engine_.dispatch(session, event);
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::auto_process_event(std::shared_ptr<pr::SessionBase<ConnectionType>> session) {
    if (!session) return;
    engine_.dispatch(session,
        static_cast<SmtpsEvent>(session->get_next_event()));
}

// ========== 各状态处理函数 ==========

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_init_connect(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    // 两段 banner（先 GREETING、写完 220 再 WAIT_EHLO）：第一段 apply 走引擎
    // 收口（CONNECT 时命令缓冲必空，drain 无害），第二段 reply_then_settle。
    engine_.apply(session, SmtpsState::GREETING);
    engine_.reply_then_settle(session, "220 SMTPS Server", SmtpsState::WAIT_EHLO);
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_greeting_ehlo(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    LOG_SMTP_DETAIL_DEBUG("Received EHLO: {}", session->get_last_command_args());
    if (auto* ctx = static_cast<SmtpsContext*>(session->get_context()))
        ctx->ehlo_domain = session->get_last_command_args();

    // RFC 5321: EHLO 响应首行必须是服务器自身的域名（非回显客户端 EHLO 参数）。
    // Gmail 会校验该主机名：若服务器自称是 "*.google.com"（回显客户端）会触发安全中止。
    auto cfg = static_cast<SmtpsSession<ConnectionType>*>(session.get())->get_server()->typed_config_snapshot();
    std::string helo = cfg->helo_hostname.empty() ? cfg->system_domain : cfg->helo_hostname;
    if (helo.empty()) helo = session->get_last_command_args();

    std::string response = "250-" + helo + " Hello\r\n"
        "250-SIZE 10240000\r\n"
        "250-8BITMIME\r\n";
    {
        auto* ctx = static_cast<SmtpsContext*>(session->get_context());
        if constexpr (!std::is_same_v<ConnectionType, pr::SslConnection>) {
            if (ctx->listener_config.advertise_starttls)
                response += "250-STARTTLS\r\n";
        }
        if (ctx->listener_config.auth_policy != InboundAuthPolicy::OFF)
            response += "250-AUTH LOGIN PLAIN\r\n";
    }
    response += "250 SMTPUTF8\r\n";

    engine_.reply_then_settle(session, std::move(response), SmtpsState::WAIT_AUTH);
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_wait_auth_starttls(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    // 未通告的能力不得生效（RFC 3207 §4）：显式拒绝，会话保持在 WAIT_AUTH 可继续收信
    if (auto* ctx = static_cast<SmtpsContext*>(session->get_context());
        !ctx->listener_config.advertise_starttls) {
        engine_.reply_then_settle(session, "502 5.5.1 STARTTLS not supported",
                                  SmtpsState::WAIT_AUTH);
        return;
    }
    // 220 分支：先落 INIT（apply_closing：不 drain 不续读——连接即将交给 TLS
    // 会话，新输入必须由对端发起），写回调里 handoff 交接连接与 trace。
    engine_.apply_closing(session, SmtpsState::INIT);
    session->do_async_write("220 Ready to start TLS\r\n",
        [](std::shared_ptr<pr::SessionBase<ConnectionType>> self, const std::error_code& ec) mutable {
            if (ec) { LOG_SMTP_DETAIL_ERROR("Error sending STARTTLS: {}", ec.message()); return; }
            auto server = static_cast<SmtpsServer*>(self->get_server());
            auto trace = self->take_trace_buffer();   // 交接给 TLS 会话，延续对话记录
            server->handoff_starttls(self->release_connection(), std::move(trace));
        });
}

namespace {

inline std::optional<std::string> decode_smtp_auth_response(std::string_view response) {
    if (response == "=") return std::string{};  // SASL 的零字节初始响应
    if (response.empty() || response.size() > 4096 || response.size() % 4 != 0) return std::nullopt;
    auto decoded = outbound::base64_decode(std::string(response));
    if (decoded.empty() || outbound::base64_encode(
            reinterpret_cast<const unsigned char*>(decoded.data()), decoded.size()) != response)
        return std::nullopt;
    return decoded;
}

inline bool valid_smtp_auth_user(std::string_view username) {
    return !username.empty() && std::all_of(username.begin(), username.end(), [](unsigned char c) {
        return c > 0x20 && c != 0x7f;
    });
}

} // namespace

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::reject_auth_response(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session, bool canceled)
{
    static_cast<SmtpsContext*>(session->get_context())->reset_auth_attempt();
    engine_.reply_then_settle(session, canceled ? "501 5.7.0 Authentication canceled" :
        "501 5.5.2 Invalid authentication response", SmtpsState::WAIT_AUTH);
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::verify_auth_attempt(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session,
    std::string username, const std::string& password, const char* mechanism)
{
    auto* ctx = static_cast<SmtpsContext*>(session->get_context());
    ctx->reset_auth_attempt();
    if (username.find('@') == std::string::npos) {
        auto cfg = static_cast<SmtpsSession<ConnectionType>*>(session.get())->get_server()->typed_config_snapshot();
        username += "@" + cfg->system_domain;
    }
    // 验密回调前暂停读；成功才发布候选身份。失败留痕不包含客户端输入。
    auto transition = std::make_shared<typename Engine::Transition>(
        engine_.begin_transition(session, SmtpsState::WAIT_MAIL_FROM, "235 Authentication successful"));
    auth_user_async(session, username, password,
        [session, transition, username, mechanism](bool ok, int shard) mutable {
            auto* c = static_cast<SmtpsContext*>(session->get_context());
            if (ok) {
                c->client_username = std::move(username);
                c->is_authenticated = true;
                c->shard_index = shard;
                transition->finish(true);
                return;
            }
            LOG_SMTP_WARN("SMTP auth failed: mechanism={} peer={}", mechanism, session->get_client_ip());
            if (session->record_auth_failure_and_check()) { session->close_after_flush(); return; }
            transition->finish(SmtpsState::WAIT_AUTH, "535 Authentication failed");
        });
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_plain_auth_response(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session, std::string_view response)
{
    const auto decoded = decode_smtp_auth_response(response);
    if (decoded) {
        const auto first = decoded->find('\0');
        const auto second = first == std::string::npos ? first : decoded->find('\0', first + 1);
        if (second != std::string::npos && second + 1 < decoded->size() &&
            decoded->find('\0', second + 1) == std::string::npos) {
            auto username = decoded->substr(first + 1, second - first - 1);
            if (valid_smtp_auth_user(username)) {
                verify_auth_attempt(session, std::move(username), decoded->substr(second + 1), "PLAIN");
                return;
            }
        }
    }
    reject_auth_response(session, response == "*");
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_wait_auth_auth(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    auto* smtp = static_cast<SmtpsSession<ConnectionType>*>(session.get());
    const auto args = smtp->take_auth_input();
    if ((smtp->uses_inbound_spool() && smtp->inbound_spool_role() != SmtpSpoolRole::authenticated_submission)
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
        || smtp->uses_batched_durable_spool()
#endif
    ) {
        engine_.reply_then_settle(session, "502 AUTH disabled for this listener", SmtpsState::WAIT_AUTH);
        return;
    }
    auto* ctx = static_cast<SmtpsContext*>(session->get_context());
    if (ctx->is_authenticated) {
        engine_.reply_then_settle(session, "503 5.5.1 Already authenticated", SmtpsState::WAIT_AUTH);
        return;
    }
    if (ctx->plain_auth_expected) {
        handle_plain_auth_response(session, args);
        return;
    }

    const auto start = args.find_first_not_of(" \t");
    const auto end = args.find_first_of(" \t", start);
    auto mechanism = start == std::string::npos ? std::string{} : args.substr(start, end - start);
    std::transform(mechanism.begin(), mechanism.end(), mechanism.begin(),
                   [](unsigned char c) { return std::toupper(c); });
    const auto sep = args.find_first_not_of(" \t", end);
    const auto response = sep == std::string::npos ? std::string_view{} : std::string_view(args).substr(sep);
    if (mechanism == "PLAIN") {
        if (response.empty()) {
            ctx->plain_auth_expected = true;
            engine_.reply_then_settle(session, "334 ", SmtpsState::WAIT_AUTH);
        } else {
            handle_plain_auth_response(session, response);
        }
    } else if (mechanism == "LOGIN") {
        if (response.empty()) {
            engine_.reply_then_settle(session, "334 VXNlcm5hbWU6", SmtpsState::WAIT_AUTH_USERNAME);
        } else {
            auto username = decode_smtp_auth_response(response);
            if (!username || !valid_smtp_auth_user(*username)) {
                reject_auth_response(session, response == "*");
                return;
            }
            ctx->auth_login_username = std::move(*username);
            engine_.reply_then_settle(session, "334 UGFzc3dvcmQ6", SmtpsState::WAIT_AUTH_PASSWORD);
        }
    } else {
        ctx->reset_auth_attempt();
        engine_.reply_then_settle(session, "504 5.5.4 Unrecognized authentication mechanism", SmtpsState::WAIT_AUTH);
    }
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_wait_auth_username(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    const auto response = static_cast<SmtpsSession<ConnectionType>*>(session.get())->take_auth_input();
    auto username = decode_smtp_auth_response(response);
    if (!username || !valid_smtp_auth_user(*username)) {
        reject_auth_response(session, response == "*");
        return;
    }
    static_cast<SmtpsContext*>(session->get_context())->auth_login_username = std::move(*username);
    engine_.reply_then_settle(session, "334 UGFzc3dvcmQ6", SmtpsState::WAIT_AUTH_PASSWORD);
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_wait_auth_password(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    auto* ctx = static_cast<SmtpsContext*>(session->get_context());
    const auto response = static_cast<SmtpsSession<ConnectionType>*>(session.get())->take_auth_input();
    const auto password = decode_smtp_auth_response(response);
    if (!password || password->empty() || password->find('\0') != std::string::npos ||
        ctx->auth_login_username.empty()) {
        reject_auth_response(session, response == "*");
        return;
    }
    verify_auth_attempt(session, std::move(ctx->auth_login_username), *password, "LOGIN");
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_wait_auth_mail_from(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    // AUTH policy check — 外部发件人是否需要认证：
    // - listener auth_policy=ON（465/587 提交端口）始终要求认证
    // - listener auth_policy=AUTO（25）按 inbound_auth_policy 决定，默认 off = 无需认证
    //   之前错误地按 listener AUTO 处理（require_auth=!is_trusted_server，而该值从未被置真），
    //   导致所有外部入站投递都被 530 拒绝
    {
        auto* ctx = static_cast<SmtpsContext*>(session->get_context());
        const auto& lc = ctx->listener_config;
        const auto* smtp = static_cast<SmtpsSession<ConnectionType>*>(session.get());
        const auto cfg = smtp->get_server()->typed_config_snapshot();
        if (smtp->uses_inbound_spool() && smtp->inbound_spool_role() == SmtpSpoolRole::trusted_relay &&
            !ip_in_trusted_networks(session->get_client_ip(), cfg->trusted_relay_networks)) {
            engine_.reply_then_settle(session, "550 5.7.1 Relay access denied", SmtpsState::WAIT_AUTH);
            return;
        }

        bool require_auth = false;
        switch (lc.auth_policy) {
        case InboundAuthPolicy::ON:
            require_auth = true;
            break;
        case InboundAuthPolicy::AUTO:
            switch (cfg->inbound_auth_policy) {
            case InboundAuthPolicy::ON:   require_auth = true; break;
            case InboundAuthPolicy::AUTO: require_auth = !ctx->is_trusted_server; break;
            case InboundAuthPolicy::OFF:  require_auth = false; break;
            }
            break;
        case InboundAuthPolicy::OFF:
            break;
        }

        if (require_auth && !ctx->is_authenticated) {
            engine_.reply_then_settle(session, "530 5.7.1 Authentication required",
                                      SmtpsState::WAIT_AUTH);
            return;
        }
    }

    auto addr_start = session->get_last_command_args().find('<');
    auto addr_end   = session->get_last_command_args().find('>', addr_start != std::string::npos ? addr_start + 1 : 0);
    if (addr_start != std::string::npos && addr_end != std::string::npos) {
        auto* ctx = static_cast<SmtpsContext*>(session->get_context());

        // 本域发件人边界（规则 1）：未认证且不在 trusted_relay_networks 的会话
        // （公网 25 直连）信封发件人落在本域只能是伪造——合法本域邮件只走认证
        // 提交 / webmail / 信任中继三种入口。空信封 <>（退信）豁免；必须在进入
        // SPF/配额 proceed 之前确定性拒绝，不依赖 DNS。状态处理与下方 SPF 硬拒
        // 一致：回 WAIT_AUTH 继续读。
        {
            auto cfg = static_cast<SmtpsSession<ConnectionType>*>(session.get())->get_server()->typed_config_snapshot();
            const std::string envelope_sender = session->get_last_command_args().substr(
                addr_start + 1, addr_end - addr_start - 1);
            const auto* smtp = static_cast<SmtpsSession<ConnectionType>*>(session.get());
            const bool trusted_relay = (!smtp->uses_inbound_spool() || smtp->inbound_spool_role() == SmtpSpoolRole::trusted_relay) &&
                ip_in_trusted_networks(session->get_client_ip(), cfg->trusted_relay_networks);
            if (cfg->reject_unauthenticated_local_sender && !ctx->is_authenticated && !trusted_relay &&
                AccountPolicy::envelope_sender_is_local(envelope_sender, cfg->all_local_domains())) {
                LOG_SMTP_INFO("MAIL FROM local domain sender rejected: {} (from {})",
                              envelope_sender, session->get_client_ip());
                engine_.reply_then_settle(session,
                    "550 5.7.1 Sender address rejected: local domain requires authentication",
                    SmtpsState::WAIT_AUTH);
                return;
            }
        }

        // 新的有效信封替换上一事务，必须在保存本封 SPF 等状态之前清理。
        static_cast<SmtpsSession<ConnectionType>*>(session.get())->discard_current_mail();
        ctx->sender_address = AccountPolicy::submission_sender(
            ctx->is_authenticated ? ctx->client_username : "",
            session->get_last_command_args().substr(addr_start + 1, addr_end - addr_start - 1));

        // MAIL FROM 后续处理（SPF 检查 → 250 / 拒绝）抽成 proceed：
        // 认证账号要先过每日发信配额，通过后再进入 SPF 逻辑
        auto cfg = static_cast<SmtpsSession<ConnectionType>*>(session.get())->get_server()->typed_config_snapshot();
        // 认证提交豁免 SPF：SPF 只该管 MTA 间未认证投递（RFC 7208 语义）。
        // 认证客户端已用密码证明身份，且发件人强制等于自身账号，无从伪装，
        // 对它们做 SPF 只会把从非授权 IP 登录的合法用户（家里/咖啡馆）误杀。
        bool need_spf = !cfg->perf_mode && cfg->inbound_spf_mode != "off" &&
                        !ctx->is_authenticated &&
                        !ctx->sender_address.empty() && ctx->sender_address != "<>";
        std::string client_ip = session->get_client_ip();
        std::string sender = ctx->sender_address;
        std::string ehlo = ctx->ehlo_domain;
        std::string spf_mode = cfg->inbound_spf_mode;

        // 配额/SPF 异步窗口由引擎 Transition 占据（武定即 pause，替代旧手写
        // set_paused(true)）。成功出口 stash WAIT_RCPT_TO + 250 Ok；quota/SPF
        // 拒绝显式回 WAIT_AUTH（两出口目标不同，见 proceed 内注释）。
        auto transition = std::make_shared<typename Engine::Transition>(
            engine_.begin_transition(session, SmtpsState::WAIT_RCPT_TO, "250 Ok"));

        auto proceed = [session, transition, need_spf, client_ip, sender, ehlo, spf_mode]() {
            // SPF check — 异步（worker 线程池执行 DNS 查询，不阻塞 io_context）
            if (!need_spf) {
                transition->finish(true);   // stash: WAIT_RCPT_TO + 250 Ok
                return;
            }

            auto* dns = static_cast<MailServerBase*>(session->get_server())->get_dns_resolver().get();
            if (!dns) {
                transition->finish(true);
                return;
            }

            // DNS 窗口由 transition 占据（武定即 pause，io 线程不再消费本
            // session，回调独占操作无需 post）。两个出口目标不同（250 →
            // stash 的 WAIT_RCPT_TO；550 → 显式回 WAIT_AUTH —— handler 可能
            // 从 WAIT_MAIL_FROM/WAIT_RCPT_TO 进入，非自环），用显式目标重载。
            inbound::InboundVerifier::check_spf_only_async(*dns, client_ip, sender, ehlo,
                [session, transition, sender, spf_mode](inbound::SpfResult spf) {
                    auto* c = static_cast<SmtpsContext*>(session->get_context());
                    c->spf_checked = true;
                    c->spf_result = spf.result;
                    c->spf_reason = spf.reason;
                    std::string reject;
                    if (spf.result == "fail" && spf_mode == "hard")
                        reject = "SPF hard-fail for " + sender;
                if (!reject.empty()) {
                    static_cast<SmtpsSession<ConnectionType>*>(session.get())->discard_current_mail();
                    transition->finish(SmtpsState::WAIT_AUTH,
                                       "550 5.7.1 SPF verification failed: " + reject);
                    } else {
                        transition->finish(true);
                    }
                });
        };

        // 认证账号（465/587 提交）：MAIL FROM 时原子占用当日一个配额，超限 550 拒收。
        // 未认证入站（25 端口 MTA 投递）无账号，不计数。异步窗口（quota + SPF）
        // 由上面的 transition 占据；包装回调经 executor post 仍在连接线程续跑。
        if (ctx->is_authenticated) {
            this->check_send_quota_async(session, ctx->sender_address,
                [this, session, transition, proceed](bool allowed) {
                    if (!allowed) {
                        static_cast<SmtpsSession<ConnectionType>*>(session.get())->discard_current_mail();
                        transition->finish(SmtpsState::WAIT_AUTH,
                                           "550 5.7.0 Daily sending quota exceeded");
                        return;
                    }
                    proceed();
                });
        } else {
            proceed();
        }
    } else {
        engine_.reply_then_settle(session, "501 Syntax error in parameters or arguments",
                                  SmtpsState::WAIT_AUTH);
    }
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_wait_mail_from_mail_from(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    handle_wait_auth_mail_from(session);
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_rset(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    const auto state = static_cast<SmtpsState>(session->get_current_state());
    if (!algorithm::trim(session->get_last_command_args()).empty()) {
        engine_.reply_then_settle(session, "501 5.5.2 RSET does not take arguments", state);
        return;
    }
    static_cast<SmtpsSession<ConnectionType>*>(session.get())->discard_current_mail();
    engine_.reply_then_settle(session, "250 2.0.0 Reset state", smtp_state_after_rset(state));
}

namespace {
// 别名展开目标追加进收件人列表，跳过已存在的：同一封邮件对同一收件人重复
// 记录会撞 mail_mailbox 的 uk_mail_box_user 唯一键，回滚整个持久化事务。
template <typename Context>
void push_recipient_deduped(Context* c, std::vector<std::string>& targets) {
    for (auto& t : targets) {
        if (std::find(c->recipient_addresses.begin(), c->recipient_addresses.end(), t)
                == c->recipient_addresses.end())
            c->recipient_addresses.push_back(std::move(t));
    }
}
} // namespace

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_wait_rcpt_to_rcpt_to(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    auto addr_start = session->get_last_command_args().find('<');
    auto addr_end   = session->get_last_command_args().find('>', addr_start != std::string::npos ? addr_start + 1 : 0);
    if (addr_start == std::string::npos || addr_end == std::string::npos) {
        engine_.reply_then_settle(session, "501 Syntax error in parameters or arguments",
                                  SmtpsState::WAIT_RCPT_TO);
        return;
    }

    std::string recipient = algorithm::trim(
        session->get_last_command_args().substr(addr_start + 1, addr_end - addr_start - 1));
    if (recipient.empty()) {
        engine_.reply_then_settle(session, "501 Syntax error in parameters or arguments",
                                  SmtpsState::WAIT_RCPT_TO);
        return;
    }

    auto* ctx = static_cast<SmtpsContext*>(session->get_context());
    auto* smtp = static_cast<SmtpsSession<ConnectionType>*>(session.get());
    if (smtp->uses_inbound_spool()) {
        const auto cfg = smtp->get_server()->typed_config_snapshot();
        const auto role = smtp->inbound_spool_role();
        const auto at = recipient.rfind('@');
        const bool local = at != std::string::npos && [&] {
            const auto d = algorithm::to_lower(recipient.substr(at + 1));
            const auto domains = cfg->all_local_domains();
            return std::find(domains.begin(), domains.end(), d) != domains.end();
        }();
        const bool authorized = role == SmtpSpoolRole::authenticated_submission ? ctx->is_authenticated :
            !ctx->is_authenticated && (role != SmtpSpoolRole::trusted_relay ||
                ip_in_trusted_networks(session->get_client_ip(), cfg->trusted_relay_networks));
        const char* reply = nullptr;
        if (!authorized || (local && role == SmtpSpoolRole::trusted_relay) ||
            (!local && (role == SmtpSpoolRole::local_inbound || !cfg->external_delivery_enabled))) {
            reply = "550 5.7.1 Relay access denied";
        } else if (!local) {
            if (!repository::inbound_spool_queueable_recipient(recipient))
                reply = "501 5.1.3 Recipient address cannot be queued";
            else
                reply = smtp->add_inbound_spool_relay_recipient(std::move(recipient)) ? "250 Ok" : "452 4.5.3 Too many recipients";
        }
        if (reply) {
            engine_.reply_then_settle(session, reply, SmtpsState::WAIT_RCPT_TO);
            return;
        }
        auto transition = std::make_shared<typename Engine::Transition>(
            engine_.begin_transition(session, SmtpsState::WAIT_RCPT_TO));
        smtp->pin_inbound_spool_recipient(std::move(recipient), [transition](repository::InboundSpoolLookup result) {
            using Lookup = repository::InboundSpoolLookup;
            const char* reply = "451 4.3.0 Recipient lookup temporarily unavailable";
            if (result == Lookup::found) reply = "250 Ok";
            else if (result == Lookup::unknown) reply = "550 5.1.1 User unknown";
            else if (result == Lookup::too_many) reply = "452 4.5.3 Too many recipients";
            transition->finish(SmtpsState::WAIT_RCPT_TO, reply);
        });
        return;
    }
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    if (smtp->uses_batched_durable_spool() &&
        (!ctx->recipient_addresses.empty() || !smtp->durable_spool_recipient_allowed(recipient))) {
        engine_.reply_then_settle(session, "550 5.7.1 Only one pinned local recipient is allowed",
                                  SmtpsState::WAIT_RCPT_TO);
        return;
    }
#endif

    // 认证客户端（465/587 提交）：允许任意收件人（含外部域名，按提交模式转发）
    if (ctx->is_authenticated) {
        // 外部投递开关：external_delivery_enabled=false 时拒外部域收件人。
        // 内部投递（system_domain）不受影响；未认证 25 端口 MTA 入站本来就禁中继。
        auto cfg = static_cast<SmtpsSession<ConnectionType>*>(session.get())->get_server()->typed_config_snapshot();
        const auto local_domains = cfg->all_local_domains();
        std::string domain;
        auto at = recipient.rfind('@');
        if (at != std::string::npos) domain = algorithm::to_lower(algorithm::trim(recipient.substr(at + 1)));
        const bool is_local = std::find(local_domains.begin(), local_domains.end(), domain) != local_domains.end();
        if (!AccountPolicy::recipient_allowed(recipient, local_domains, cfg->external_delivery_enabled)) {
            LOG_SMTP_INFO("RCPT external delivery disabled: {}", recipient);
            engine_.reply_then_settle(session, "550 5.7.1 External delivery disabled",
                                      SmtpsState::WAIT_RCPT_TO);
            return;
        }
        // 本地域收件人：别名展开（邮件组，webmail/客户端 587 提交同一语义）。
        // 非别名或别名查询失败 → 原样接受：提交模式不因别名查询新增拒绝理由，
        // 保持"未认证路径才做存在性校验"的既有语义。别名查询窗口由 transition
        // 占据（stash: WAIT_RCPT_TO + 250 Ok）。
        if (is_local) {
            auto transition = std::make_shared<typename Engine::Transition>(
                engine_.begin_transition(session, SmtpsState::WAIT_RCPT_TO, "250 Ok"));
            this->alias_targets_async(session, recipient,
                [session, transition, recipient](std::vector<std::string> targets) {
                    auto* c = static_cast<SmtpsContext*>(session->get_context());
                    if (targets.empty()) {
                        c->recipient_addresses.push_back(recipient);
                    } else {
                        push_recipient_deduped(c, targets);
                    }
                    transition->finish(true);
                });
            return;
        }
        ctx->recipient_addresses.push_back(recipient);
        engine_.reply_then_settle(session, "250 Ok", SmtpsState::WAIT_RCPT_TO);
        return;
    }

    // 未认证（25 端口 MTA 入站）：禁止中继，只收本地已注册用户
    auto cfg = static_cast<SmtpsSession<ConnectionType>*>(session.get())->get_server()->typed_config_snapshot();
    std::string local = recipient;
    std::string domain;
    auto at = recipient.rfind('@');
    if (at != std::string::npos) {
        local = recipient.substr(0, at);
        domain = recipient.substr(at + 1);
    }
    local = algorithm::trim(local);

    // 信任中继网段（上游 MTA 信任跳）：接受任意收件人，跳过 relay-denied 与
    // 本地用户校验（中继节点本地本就无用户体系）
    if (ip_in_trusted_networks(session->get_client_ip(), cfg->trusted_relay_networks)) {
        LOG_SMTP_INFO("RCPT trusted relay accepted: {} (from {})",
                      recipient, session->get_client_ip());
        ctx->recipient_addresses.push_back(recipient);
        engine_.apply(session, SmtpsState::WAIT_RCPT_TO, "250 Ok");
        return;
    }

    // 外部域名（非本系统域名集合）→ 拒绝中继
    {
        const auto d = algorithm::to_lower(domain);
        const auto domains = cfg->all_local_domains();
        if (std::find(domains.begin(), domains.end(), d) == domains.end()) {
            LOG_SMTP_INFO("RCPT relay denied: {} (domain {})", recipient, domain);
            engine_.reply_then_settle(session, "550 5.7.1 Relay access denied",
                                      SmtpsState::WAIT_RCPT_TO);
            return;
        }
    }

    // 本地域名但无本地部分 → 语法错误
    if (local.empty()) {
        engine_.reply_then_settle(session, "501 Syntax error in parameters or arguments",
                                  SmtpsState::WAIT_RCPT_TO);
        return;
    }

    // 本地域名 → 收件人解析：真实用户直收；别名展开为全部在用目标（邮件组）；
    // 两者皆非 → 550 User unknown。解析链（缓存/DB/别名多跳）整体在一个
    // transition 窗口内，出口按结果显式给回复（同一目标 WAIT_RCPT_TO）。
    auto transition = std::make_shared<typename Engine::Transition>(
        engine_.begin_transition(session, SmtpsState::WAIT_RCPT_TO));
    this->resolve_recipient_async(session, recipient,
        [session, transition, recipient](std::vector<std::string> targets) {
            auto* c = static_cast<SmtpsContext*>(session->get_context());
            if (targets.empty()) {
                LOG_SMTP_WARN("RCPT user unknown: {}", recipient);
                transition->finish(SmtpsState::WAIT_RCPT_TO, "550 5.1.1 User unknown");
                return;
            }
            push_recipient_deduped(c, targets);
            transition->finish(SmtpsState::WAIT_RCPT_TO, "250 Ok");
        });
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_wait_data_data(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    auto* smtp_session = dynamic_cast<SmtpsSession<ConnectionType>*>(session.get());
    if (smtp_session && (!smtp_session->reserve_inbound_spool_body()
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
        || !smtp_session->durable_spool_allows_data()
#endif
    )) {
        auto transition = engine_.begin_transition(session, std::nullopt);
        transition.finish_closing();
        session->do_async_write("451 Requested action aborted: durable spool admission rejected\r\n",
            [](auto s, const std::error_code&) { s->close(); });
        return;
    }
    if (smtp_session) smtp_session->create_mail_on_data_command();

    // shape A 收口：354 + 落 IN_MESSAGE + 续读，不 drain（旧的"写回调里
    // set+read"逐字等价；IN_MESSAGE 的 bulk 读取模式由 session 虚接口切换）。
    engine_.reply_then_settle(session, "354 Start mail input; end with <CRLF>.<CRLF>",
                              SmtpsState::IN_MESSAGE);
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_in_message_data(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    session->do_async_read();
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_in_message_data_end(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    auto* ctx = static_cast<SmtpsContext*>(session->get_context());
    std::string resp = ctx->abort_reason.empty() ? "552 Message size exceeds limit\r\n" : ctx->abort_reason + "\r\n";
    if (ctx->body_limit_exceeded) {
        cleanup_streamed_attachments(ctx);
        // 收尾即关：落终态（不 drain 不续读），写完 552 由回调 close。
        engine_.apply_closing(session, SmtpsState::WAIT_QUIT);
        session->do_async_write(resp,
            [](std::shared_ptr<pr::SessionBase<ConnectionType>> s, const std::error_code&) mutable { s->close(); });
        return;
    }

    auto* smtp_session = dynamic_cast<SmtpsSession<ConnectionType>*>(session.get());
    if (!smtp_session) { session->close(); return; }

    // 正文没能落盘就绝不能往下走去回 250：那等于骗发送方 MTA 把邮件从队列里删掉。
    // 回 451 让对方稍后重投。
    //
    // commit 走异步形状：本地后端回调内联执行（与原同步版行为完全一致）；
    // 远程后端将来覆写真异步时回调来自 provider 线程。整个 DATA_END 收尾链
    // （commit → MIME 预解析 → 入站校验 → 入队/持久化等待 → 250/451）由一个
    // 引擎 Transition 占据：武定即 pause（io 线程停止消费），任一线程的出口
    // 经 finish（目标态 + 回复，引擎 post 回连接线程收口三件套）或
    // finish_closing（关断路径：落态不续读）。
    auto transition = std::make_shared<typename Engine::Transition>(
        engine_.begin_transition(session, SmtpsState::WAIT_QUIT));
    smtp_session->commit_body_async(
        [session, transition](bool committed, const storage::IoError& commit_err) {
            auto* c = static_cast<SmtpsContext*>(session->get_context());
            auto* smtp_s = dynamic_cast<SmtpsSession<ConnectionType>*>(session.get());
            if (!committed) {
                cleanup_streamed_attachments(c);
                if (smtp_s) smtp_s->discard_current_mail();
                // retryable（ENOSPC/网络/5xx）→ 451 让发送方稍后重投；
                // permanent（EACCES/4xx/超上限）→ 550，重投结果不会改变。
                const bool retry = commit_err.retryable();
                LOG_SMTP_DETAIL_ERROR("DATA_END commit failed (retryable={}): {} {}",
                                      retry, commit_err.code, commit_err.message);
                transition->finish_closing();
                session->do_async_write(retry
                        ? "451 4.3.0 Failed to store message, try again later\r\n"
                        : "550 5.3.0 Failed to store message\r\n",
                    [](std::shared_ptr<pr::SessionBase<ConnectionType>> s, const std::error_code&) mutable {
                        s->close();
                    });
                return;
            }
            finish_data_end_after_commit(session, transition);
        });
}

// DATA_END 在正文确认落盘之后的处理：MIME 预解析（异步读）→ 入站校验
// （可选异步）→ 入队 + 250/451。commit_body 的回调（本地内联 / 远程
// provider 线程）在这里续跑。整链仍处于 handle_in_message_data_end 武定的
// transition 窗口内（pause 持续到出口收口）。
template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::finish_data_end_after_commit(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session,
    std::shared_ptr<typename Engine::Transition> transition)
{
    auto* ctx = static_cast<SmtpsContext*>(session->get_context());
    auto* smtp_session = dynamic_cast<SmtpsSession<ConnectionType>*>(session.get());
    if (!smtp_session) { session->close(); return; }

    auto cfg = static_cast<SmtpsSession<ConnectionType>*>(session.get())->get_server()->typed_config_snapshot();

    // Reuse the provider's complete RFC 5322 view for MIME preparse and DKIM.
    // Local providers mmap; remote providers reconstruct/download just once.
    const auto worker = session->get_server()->m_workerThreadPool; // static 上下文：经 server 取池
    const bool has_body = smtp_session->get_mail() && !smtp_session->get_mail()->body_path.empty();
    const std::string body_key = has_body ? smtp_session->get_mail()->body_path : std::string{};
    const auto provider = smtp_session->body_provider_;
    const bool routed = storage::is_routed_mail_body_key(body_key);
    const bool requires_provider = smtp_session->body_requires_provider_ || routed;
    const bool skip_unneeded_read = smtp_session->body_skip_unneeded_read_;
    const bool verify_dkim = !cfg->perf_mode && !ctx->verification_run && cfg->inbound_dkim_mode != "off";
    const auto* route = dynamic_cast<const storage::RoutedMailBodyProvider*>(provider.get());
    const bool preparse = !skip_unneeded_read || (!routed && (route ? route->has_legacy_metadata_cache()
        : dynamic_cast<pr::storage::IObjectMetadataCache*>(provider.get()) != nullptr));
    auto fail_read = [session, transition, smtp_session, cleanup = !requires_provider || provider](const std::string& error) {
        LOG_SMTP_DETAIL_ERROR("DATA_END cannot read stored message: {}", error);
        if (cleanup) smtp_session->discard_current_mail();
        else smtp_session->reset_mail_state(); // Never treat a versioned object key as a path.
        transition->finish_closing();
        session->do_async_write("451 Requested action aborted: local processing error\r\n",
            [](std::shared_ptr<pr::SessionBase<ConnectionType>> s, const std::error_code&) { s->close(); });
    };

    if (requires_provider && !provider) {
        fail_read("missing shard storage provider");
        return;
    }
    auto trace = smtp_session->pipeline_trace();
    if (trace) trace->mark(diagnostics::SmtpStage::read_start);
    if (!preparse && !verify_dkim) {
        if (trace) trace->mark(diagnostics::SmtpStage::read_end);
        finish_data_end_after_read(session, transition, cfg);
        return; // Neither optional consumer needs a read-back after commit.
    }
    if (!provider) {
        // Only a legacy path may use the filesystem directly.
        try {
            if (has_body) {
                std::error_code fec;
                const auto local_sz = std::filesystem::file_size(body_key, fec);
                if (!fec && local_sz > 0 &&
                    static_cast<std::uintmax_t>(cfg->inbound_mime_parse_limit_bytes) >= local_sz) {
                    storage::IoError read_err;
                    auto body_read = storage::MappedReadStream::open(body_key, read_err);
                    if (body_read) parse_and_save_mime_tree(session, body_read->view());
                    else LOG_FILE_IO_ERROR("Failed to open mail body for MIME parse: {}", read_err.message);
                } else if (!fec &&
                           local_sz > static_cast<std::uintmax_t>(cfg->inbound_mime_parse_limit_bytes)) {
                    // 超阈值大邮件：worker 池后台扫结构回填 sidecar，不占 ACK 路径
                    schedule_mime_sidecar_backfill(worker, provider, body_key,
                        static_cast<std::uint64_t>(local_sz), cfg->inbound_mime_backfill_limit_bytes);
                }
            }
        } catch (const std::exception& e) {
            fail_read(e.what());
            return;
        }
        if (trace) trace->mark(diagnostics::SmtpStage::read_end);
        finish_data_end_after_read(session, transition, cfg);
        return;
    }

    provider->async_open_read(body_key,
        [session, transition, cfg, fail_read, requires_provider, preparse, verify_dkim, trace,
         worker, provider, body_key](
            std::unique_ptr<pr::IReadStream> stream, const storage::IoError& read_err) {
            if (trace) trace->mark(diagnostics::SmtpStage::read_end);
            try {
                if (!stream) {
                    if (requires_provider || verify_dkim) {
                        fail_read(read_err.message);
                        return;
                    }
                    LOG_FILE_IO_ERROR("Failed to open mail body for MIME parse: {}", read_err.message);
                }
                if (preparse && stream && !stream->empty() &&
                    static_cast<std::uint64_t>(cfg->inbound_mime_parse_limit_bytes) >= stream->size()) {
                    parse_and_save_mime_tree(session, stream->view());
                } else if (preparse && stream && !stream->empty() &&
                           stream->size() > static_cast<std::uint64_t>(cfg->inbound_mime_parse_limit_bytes)) {
                    // 超阈值大邮件：worker 池后台扫结构回填 sidecar，不占 ACK 路径
                    schedule_mime_sidecar_backfill(worker, provider, body_key, stream->size(),
                                                   cfg->inbound_mime_backfill_limit_bytes);
                }
            } catch (const std::exception& e) {
                fail_read(e.what());
                return;
            }
            finish_data_end_after_read(session, transition, cfg,
                verify_dkim ? std::shared_ptr<const pr::IReadStream>(std::move(stream)) : nullptr);
        });
}

// 在只读视图上做 MIME 预解析并写 sidecar JSON（失败不阻塞收信）。
// 只允许在持有 session 独占（IO 线程 handler 内 / pause 期间的回调）时调用。
template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::parse_and_save_mime_tree(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session,
    std::string_view raw)
{
    auto* smtp_session = dynamic_cast<SmtpsSession<ConnectionType>*>(session.get());
    if (!smtp_session || !smtp_session->get_mail() || raw.empty()) {
        return;
    }
    parse_mime_tree(raw, smtp_session->get_mail()->mime_root);
    auto metadata = mime_metadata_store_for(smtp_session->body_provider_);
    save_mime_tree(metadata, smtp_session->get_mail()->body_path,
                   smtp_session->get_mail()->mime_root);
}

// MIME 预解析之后的收尾：本域发件人边界（规则 2/3）→ 入站校验（可选异步）→ 入队 + 250/451。
template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::finish_data_end_after_read(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session,
    std::shared_ptr<typename Engine::Transition> transition,
    std::shared_ptr<const SmtpConfig> cfg,
    std::shared_ptr<const pr::IReadStream> raw)
{
    // 同一配置快照同时决定回读与验签；别名查询连续持有 transition 和 MIME 视图。
    auto finish_after_sender_boundary = [session, transition, cfg, raw = std::move(raw)]() {
        auto* ctx = static_cast<SmtpsContext*>(session->get_context());
        auto* smtp_session = dynamic_cast<SmtpsSession<ConnectionType>*>(session.get());
        if (!smtp_session) { session->close(); return; }

    try {

    // Inbound verification (DKIM/DMARC/SPF) — 异步（worker 线程池执行 DNS/验签，不阻塞 io_context）
    bool needs_verify = !cfg->perf_mode && (
        (!ctx->spf_checked && cfg->inbound_spf_mode != "off") ||
         cfg->inbound_dkim_mode != "off" || cfg->inbound_dmarc_mode != "off");

    // 入队 + 响应（after_enqueue / after_persist）。vr 有值则先记录校验结果。
    auto finalize_mail = [session, smtp_session, transition](std::optional<inbound::VerificationResult> vr) {
        try {
            if (vr) {
                auto* c = static_cast<SmtpsContext*>(session->get_context());
                c->dkim_result = vr->dkim.result;
                c->dmarc_result = vr->dmarc.result;
                if (!c->spf_checked) { c->spf_result = vr->spf.result; c->spf_checked = true; }
                c->verification_run = true;
            }
            const auto config = smtp_session->get_server()->typed_config_snapshot();
            const auto timeout = std::chrono::milliseconds(config->inbound_persist_wait_timeout_ms);
            auto trace = smtp_session->pipeline_trace();
            const auto ack = smtp_session->effective_inbound_ack(config->inbound_ack_mode);
            smtp_session->async_submit_mail(ack, timeout,
                [session, transition, trace = std::move(trace)](SmtpSubmissionResult result) {
                    using Outcome = SmtpSubmissionOutcome;
                    if (session->is_closed()) return;
                    auto* smtp = static_cast<SmtpsSession<ConnectionType>*>(session.get());
                    const char* error_reply = "451 Requested action aborted: local processing error\r\n";
                    switch (result.outcome) {
                    case Outcome::published:
                        // A journal ACK or an in-memory admission is not an INBOX event.
                        if (auto* c = static_cast<SmtpsContext*>(session->get_context())) {
                            for (const auto& rcpt : c->recipient_addresses)
                                IdlePushRegistry::instance().notify_account(rcpt);
                        }
                        if (trace) {
                            trace->mark(diagnostics::SmtpStage::ack_ready);
                            try {
                                const auto line = trace->finish_line();
                                if (!line.empty()) LOG_SMTP_INFO("{}", line);
                            } catch (...) {} // Sampling must never prevent a confirmed ACK.
                        }
                        [[fallthrough]];
                    case Outcome::queued:
                    case Outcome::without_database:
                    case Outcome::journaled:
                        smtp->reset_mail_state();
                        smtp->get_server()->increment_mails_accepted();
                        transition->finish(SmtpsState::WAIT_MAIL_FROM, "250 OK");
                        return;
                    case Outcome::refused:
                        error_reply = "451 Requested action aborted: insufficient storage or backend pressure\r\n";
                        break;
                    case Outcome::timed_out:
                        error_reply = "451 Requested action aborted: local processing timeout\r\n";
                        break;
                    case Outcome::unknown:
                        error_reply = "451 Requested action aborted: local processing outcome unknown\r\n";
                        break;
                    case Outcome::failed:
                        break;
                    }
                    // For an admitted mail the sink retains ownership, including on a late commit.
                    LOG_SMTP_WARN("Submission not acknowledged mail_id={} reason={}", result.mail_id, result.error);
                    transition->finish_closing();
                    session->do_async_write(error_reply, [](auto s, const std::error_code&) { s->close(); });
                });
        } catch (const std::exception& e) {
            LOG_SMTP_DETAIL_ERROR("DATA_END processing exception: {}", e.what());
            if (smtp_session) smtp_session->discard_current_mail();
            transition->finish_closing();
            session->do_async_write("451 Requested action aborted: local processing error\r\n",
                [](std::shared_ptr<pr::SessionBase<ConnectionType>> s, const std::error_code&) mutable { s->close(); });
        }
    };

    if (needs_verify && !ctx->verification_run) {
        std::string client_ip = session->get_client_ip();
        std::string mail_from = ctx->sender_address;
        std::string helo = ctx->ehlo_domain;
        std::string headers = ctx->header_buffer;
        const std::string body_path = (smtp_session->get_mail() && !smtp_session->get_mail()->body_path.empty())
            ? smtp_session->get_mail()->body_path : std::string();

        auto* dns = static_cast<MailServerBase*>(session->get_server())->get_dns_resolver().get();
        if (dns && !body_path.empty()) {
            inbound::SpfResult pre_spf{ctx->spf_result, ""};
            // 校验窗口由 transition 占据（pause 已生效），c-ares 回调独占
            // 操作 session，直接续跑 finalize_mail。
            auto complete = [finalize_mail = std::move(finalize_mail)](inbound::VerificationResult vr) mutable {
                finalize_mail(std::move(vr));
            };
            const auto* spf = ctx->spf_checked ? &pre_spf : nullptr;
            const inbound::VerificationOptions options{cfg->inbound_spf_mode, cfg->inbound_dkim_mode,
                                                       cfg->inbound_dmarc_mode};
            if (raw) {
                inbound::InboundVerifier::verify_all_from_stream_async(*dns,
                    client_ip, mail_from, helo, raw, options, std::move(complete), spf);
            } else if (cfg->inbound_dkim_mode == "off") {
                inbound::InboundVerifier::verify_all_async(*dns,
                    client_ip, mail_from, helo, headers, {}, options, std::move(complete), spf);
            } else if (!smtp_session->body_requires_provider_) {
                inbound::InboundVerifier::verify_all_from_file_async(*dns,
                    client_ip, mail_from, helo, headers, body_path, options, std::move(complete), spf);
            } else {
                throw std::runtime_error("versioned mail body has no provider MIME view for DKIM");
            }
            return;
        }
        // dns 不可用或 body_path 空 → 跳过校验，直接入队
    }

    // 同步路径：不需要校验 或 无法校验 → 直接入队 + 响应
    finalize_mail(std::nullopt);
    } catch (const std::exception& e) {
        LOG_SMTP_DETAIL_ERROR("DATA_END processing exception: {}", e.what());
        if (smtp_session) smtp_session->discard_current_mail();
        transition->finish_closing();
        session->do_async_write("451 Requested action aborted: local processing error\r\n",
            [](std::shared_ptr<pr::SessionBase<ConnectionType>> s, const std::error_code&) mutable { s->close(); });
        return;
    }
    };

    // ---- 本域发件人边界（DATA_END，2026-10-20）----
    // 未认证且不在 trusted_relay_networks 的会话（公网 25 直连），From: 头域名等于
    // 本域即头级伪造（攻击模型 B：信封用自己域绕过 SPF、只改 From 头）。规则 3 对
    // 认证提交要求 From 头归属登录账号：精确相等，或 From 地址是登录账号的别名
    // （其别名目标集合包含登录账号；解析复用 alias_targets_async 的 AliasCache，
    // TTL 300s）。信封语义不变：MAIL FROM 仍强制登录账号、配额按信封计，别名
    // 只体现在 From 头。检查必须放在 needs_verify（DNS 工作）与 finalize_mail
    // （入队/持久化）之前：550 后直接丢弃，绝不入队。From 头缺失或解析不出
    // 地址 → 不因本规则拒收（超出规则范围，规则 3 同理）。
    auto* ctx = static_cast<SmtpsContext*>(session->get_context());
    auto* smtp_session = dynamic_cast<SmtpsSession<ConnectionType>*>(session.get());
    if (!smtp_session) { session->close(); return; }
    auto reject_and_close = [session, smtp_session, transition](const char* reply) {
        smtp_session->discard_current_mail();
        transition->finish_closing();
        session->do_async_write(reply,
            [](std::shared_ptr<pr::SessionBase<ConnectionType>> s, const std::error_code&) mutable {
                s->close();
            });
    };

    const std::string from_value =
        inbound::InboundVerifier::extract_from_header_value(ctx->header_buffer);

    // 规则 2：未认证非受信会话，From 头域名等于本域集合
    const auto local_domains = cfg->all_local_domains();
    const bool trusted_relay = (!smtp_session->uses_inbound_spool() ||
        smtp_session->inbound_spool_role() == SmtpSpoolRole::trusted_relay) &&
        ip_in_trusted_networks(session->get_client_ip(), cfg->trusted_relay_networks);
    if (cfg->reject_unauthenticated_local_sender && !ctx->is_authenticated && !trusted_relay &&
        AccountPolicy::from_header_is_local(from_value, local_domains)) {
        LOG_SMTP_INFO("DATA_END From header local domain rejected: {} (from {})",
                      from_value, session->get_client_ip());
        reject_and_close("550 5.7.1 From header rejected: local domain requires authentication\r\n");
        return;
    }

    // 规则 3：认证提交，From 头归属校验（精确匹配 → 别名感知）
    if (cfg->enforce_authenticated_from_match && ctx->is_authenticated) {
        const auto from_addr = AccountPolicy::from_header_address(from_value);
        const std::string auth_user = algorithm::trim(ctx->client_username);
        if (!from_addr.empty() && !AccountPolicy::from_header_matches_account(from_value, auth_user)) {
            if (!AccountPolicy::from_header_is_local(from_value, local_domains)) {
                // 非本域 From 无别名语义可言，维持精确匹配拒绝
                LOG_SMTP_INFO("DATA_END From header mismatch: from={} auth={} (from {})",
                              from_value, auth_user, session->get_client_ip());
                reject_and_close("550 5.7.1 From header does not match authenticated user\r\n");
                return;
            }
            // 本域 From：别名感知。别名查询窗口由 DATA_END 的 transition 占据
            // （pause 已生效；缓存 TTL 300s 命中在当前线程同步回调，DB 路径回调
            // 经包装的 executor post 回连接线程）—— 回调独占操作本 session。
            // 空目标（非别名 / DB 不可用 / 查询失败）= 不匹配，fail-closed 拒绝。
            // 本函数为 static（DATA_END 回调链无 this），经 session 取回 FSM 实例
            //（session 持有 fsm shared_ptr，回调存活期内 FSM 必存活）。
            auto* fsm = static_cast<TraditionalSmtpsFsm<ConnectionType>*>(smtp_session->get_fsm());
            fsm->alias_targets_async(session, from_addr,
                [session, from_addr, auth_user, reject_and_close,
                 pass = std::move(finish_after_sender_boundary)](std::vector<std::string> targets) {
                    if (AccountPolicy::account_in_alias_targets(targets, auth_user)) {
                        LOG_SMTP_INFO("DATA_END From header alias accepted: from={} as alias of {} (from {})",
                                      from_addr, auth_user, session->get_client_ip());
                        pass();
                        return;
                    }
                    LOG_SMTP_INFO("DATA_END From header mismatch: from={} auth={} (from {})",
                                  from_addr, auth_user, session->get_client_ip());
                    reject_and_close("550 5.7.1 From header does not match authenticated user\r\n");
                });
            return;
        }
    }

    // 精确匹配 / 规则关闭 / From 缺失或无法解析 → 直接续跑收尾
    finish_after_sender_boundary();
}
template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_wait_quit_quit(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    session->set_trace_clean_close();   // 正常 QUIT → 连接追踪丢弃
    // 旧实现不写 CLOSED（守卫表 QUIT→CLOSED 行从未生效，靠 close 兜底）；
    // 引擎化后统一"完成即落终态"：apply_closing 不 drain 不续读，缓冲命令
    // 随连接死掉，随后写回调 close。
    engine_.apply_closing(session, SmtpsState::CLOSED);
    session->do_async_write("221 Bye\r\n",
        [](std::shared_ptr<pr::SessionBase<ConnectionType>> s, const std::error_code& ec) mutable {
            if (ec) LOG_SMTP_DETAIL_ERROR("QUIT reply error: {}", ec.message());
            if (s) s->close();
        });
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_timeout(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    // 空行已分离为 EMPTY 事件（2026-10-26），TIMEOUT 不再做 handle_read("")
    // 再解析。真正的闲置超时由 SessionBase watchdog 直接收口（不走本事件）；
    // 本 handler 只处理 STARTTLS 握手后的 next_event_ 占位等防御场景：
    // 自环收口续读，不写不关。
    engine_.apply(session,
        static_cast<SmtpsState>(session->get_current_state()));
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_empty(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    // 空行：静默吞掉（旧行为 = 空行映射 TIMEOUT → handle_timeout 再解析 →
    // 仍 TIMEOUT → 仅续读）。自环收口保持连接与读循环。
    engine_.apply(session,
        static_cast<SmtpsState>(session->get_current_state()));
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::handle_error(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session)
{
    LOG_SMTP_DETAIL_WARN("SMTP error: state={} stay={}",
        TraditionalSmtpsFsm<ConnectionType>::get_state_name(static_cast<SmtpsState>(session->get_current_state())),
        session->stay_times_);
    session->stay_times_++;
    if (session->stay_times_ > 3) {
        session->close();
    } else {
        engine_.reply_then_settle(session,
            "500 Error: Unrecognized command",
            static_cast<SmtpsState>(session->get_current_state()));
    }
}

// ========== 从 SmtpsFsm 迁移的方法实现 ==========

template <typename ConnectionType>
std::string TraditionalSmtpsFsm<ConnectionType>::get_state_name(SmtpsState state) {
    static const std::unordered_map<SmtpsState, std::string> state_names = {
        {SmtpsState::INIT, "INIT"},
        {SmtpsState::GREETING, "GREETING"},
        {SmtpsState::WAIT_EHLO, "WAIT_EHLO"},
        {SmtpsState::WAIT_AUTH, "WAIT_AUTH"},
        {SmtpsState::WAIT_AUTH_USERNAME, "WAIT_AUTH_USERNAME"},
        {SmtpsState::WAIT_AUTH_PASSWORD, "WAIT_AUTH_PASSWORD"},
        {SmtpsState::WAIT_MAIL_FROM, "WAIT_MAIL_FROM"},
        {SmtpsState::WAIT_RCPT_TO, "WAIT_RCPT_TO"},
        {SmtpsState::WAIT_DATA, "WAIT_DATA"},
        {SmtpsState::IN_MESSAGE, "IN_MESSAGE"},
        {SmtpsState::WAIT_QUIT, "WAIT_QUIT"},
        {SmtpsState::CLOSED, "CLOSED"}
    };
    auto it = state_names.find(state);
    if (it != state_names.end()) {
        return it->second;
    }
    return "UNKNOWN_STATE";
}

template <typename ConnectionType>
std::string TraditionalSmtpsFsm<ConnectionType>::get_event_name(SmtpsEvent event) {
    static const std::unordered_map<SmtpsEvent, std::string> event_names = {
        {SmtpsEvent::CONNECT, "CONNECT"},
        {SmtpsEvent::EHLO, "EHLO"},
        {SmtpsEvent::AUTH, "AUTH"},
        {SmtpsEvent::STARTTLS, "STARTTLS"},
        {SmtpsEvent::MAIL_FROM, "MAIL_FROM"},
        {SmtpsEvent::RCPT_TO, "RCPT_TO"},
        {SmtpsEvent::DATA, "DATA"},
        {SmtpsEvent::DATA_END, "DATA_END"},
        {SmtpsEvent::QUIT, "QUIT"},
        {SmtpsEvent::ERROR, "ERROR"},
        {SmtpsEvent::TIMEOUT, "TIMEOUT"},
        {SmtpsEvent::EMPTY, "EMPTY"},
        {SmtpsEvent::RSET, "RSET"}
    };
    auto it = event_names.find(event);
    if (it != event_names.end()) {
        return it->second;
    }
    return "UNKNOWN_EVENT";
}

template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::auth_user_async(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session, const std::string& mail_address,
    const std::string& password, AuthCallback cb)
{
    if (!cb) return;
    if (!session) { cb(false, 0); return; }
    // pause 由调用方武定的引擎 Transition 承担（fsm 2b）；这里只负责把密码
    // 工作的完成 post 回连接 executor —— 回调（状态收口、失败计数、关断）
    // 全部留在连接线程，与迁移前一致。
    auto executor = session->get_connection().executor();
    account_policy_->login_async(mail_address, password,
        [session, executor, cb = std::move(cb)](AccountAuthResult out) mutable {
            executor->post([session, cb = std::move(cb), out = std::move(out)]() mutable {
                if (session->is_closed()) return;
                cb(out.ok, out.ok ? out.shard : 0);
            });
        });
}


template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::user_exists_async(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session, const std::string& mail_address,
    std::function<void(bool exists)> cb)
{
    if (!cb) return;
    if (!session) { cb(false); return; }
    // pause 由调用方的 Transition 承担（fsm 2b），此处仅 post 回连接线程。
    auto executor = session->get_connection().executor();
    account_policy_->user_exists_async(mail_address,
        [session, executor, cb = std::move(cb)](bool exists) mutable {
            executor->post([session, cb = std::move(cb), exists]() mutable {
                if (session->is_closed()) return;
                cb(exists);
            });
        });
}

// RCPT TO 收件人解析：用户（缓存→DB）→ 别名（缓存→DB）→ 空（550）。
// pause 由调用方武定的 Transition 承担（fsm 2b）；查询链的完成回调统一经
// executor post 回连接线程，由调用方回调里的 transition.finish 收口。
template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::resolve_recipient_async(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session, const std::string& mail_address,
    std::function<void(std::vector<std::string>)> cb)
{
    if (!session) { cb({}); return; }

    AuthCacheEntry ce;
    if (m_recipientCache->lookup(mail_address, ce)) {
        if (ce.status == 1) { cb({mail_address}); return; }
        alias_targets_async(std::move(session), mail_address, std::move(cb));
        return;
    }
    user_exists_async(session, mail_address,
        [this, session, mail_address, cb = std::move(cb)](bool exists) mutable {
            if (exists) { cb({mail_address}); return; }
            alias_targets_async(session, mail_address, std::move(cb));
        });
}

// 别名目标查询：缓存（含负缓存=空 vector）→ DB。空结果（确认非别名）同样入缓存；
// DB 失败返回空但不缓存——提交路径对空回退为原样接受，不能把一次故障固化成 5 分钟非别名。
template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::alias_targets_async(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session, const std::string& alias_address,
    std::function<void(std::vector<std::string>)> cb)
{
    if (!cb) return;
    if (!session) {
        account_policy_->alias_targets_async(alias_address, std::move(cb));
        return;
    }
    // pause 由调用方的 Transition 承担（fsm 2b），此处仅 post 回连接线程。
    auto executor = session->get_connection().executor();
    account_policy_->alias_targets_async(alias_address,
        [session, executor, cb = std::move(cb)](std::vector<std::string> targets) mutable {
            executor->post([session, cb = std::move(cb), targets = std::move(targets)]() mutable {
                if (session->is_closed()) return;
                cb(std::move(targets));
            });
        });
}


// 每日发信配额：认证账号 MAIL FROM 时原子占用今日一个配额。
// 条件 UPDATE（跨天归零 + 配额 WHERE）后 SELECT ROW_COUNT() 读实际占用行数：
//   1 行 → 占用成功（allowed=true）；0 行 → 当日配额已超（allowed=false）。
// 失败语义：DB 故障 / 无连接 / 配额关闭（config<=0）→ fail-open 放行并 WARN。
// Account policy may complete inline or on a DB thread; protocol continuation
// always returns to the connection executor, including the disabled-quota path.
template <typename ConnectionType>
void TraditionalSmtpsFsm<ConnectionType>::check_send_quota_async(
    std::shared_ptr<pr::SessionBase<ConnectionType>> session,
    const std::string& mail_address,
    std::function<void(bool allowed)> cb)
{
    if (!cb) return;
    if (!session) { cb(true); return; }
    auto cfg = static_cast<SmtpsSession<ConnectionType>*>(session.get())->get_server()->typed_config_snapshot();
    // pause 由调用方的 Transition 承担（fsm 2b），此处仅 post 回连接线程。
    auto executor = session->get_connection().executor();
    auto complete = [session, executor, cb = std::move(cb)](bool allowed) mutable {
        executor->post([session, cb = std::move(cb), allowed]() mutable {
            if (session->is_closed()) return;
            cb(allowed);
        });
    };
    if (!cfg || cfg->smtp_daily_send_limit <= 0) { complete(true); return; }
    account_policy_->check_send_quota_async(mail_address, cfg->smtp_daily_send_limit, std::move(complete));
}


} // namespace mail_system

#endif // TRADITIONAL_SMTPS_FSM_TPP
