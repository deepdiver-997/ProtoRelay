#ifndef SMTPS_SESSION_H
#define SMTPS_SESSION_H

#include "mail_system/back/common/logger.h"
#include "mail_system/back/diagnostics/smtp_pipeline_trace.h"
#include "framework/connection/tcp_connection.h"
#include "framework/connection/ssl_connection.h"
#include "framework/session_base.h"
#include "mail_system/back/mailServer/mail_server_base.h"
#include "mail_system/back/entities/mail.h"
#include "mail_system/back/mailServer/fsm/smtps/smtps_types.hpp"
#include "mail_system/back/mailServer/fsm/smtps/traditional_smtps_fsm.h"
#include "mail_system/back/algorithm/smtp_utils.h"
#include "mail_system/back/algorithm/snow.h"
#include "mail_system/back/algorithm/line_folder.h"
#include "mail_system/back/persist_storage/persistent_queue.h"
#include "mail_system/back/persist_storage/inbound_durable_spool.h"
#include "mail_system/back/persist_storage/inbound_spool_body_budget.h"
#include "mail_system/back/repository/inbound_spool_recipients.h"
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
#include "mail_system/back/persist_storage/smtp_durable_spool.h"
#endif
#include "mail_system/back/storage/i_storage_provider.h"
#include "mail_system/back/storage/mail_body_writer.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <memory>
#include <regex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>

namespace mail_system {

namespace outbound { class OutboundServer; }

enum class SmtpSubmissionOutcome { queued, without_database, journaled, published, refused, failed, timed_out, unknown };

struct SmtpSubmissionResult {
    SmtpSubmissionOutcome outcome;
    uint64_t mail_id = 0;
    std::string error;
};

template <typename ConnectionType>
class SmtpsSession : public pr::SessionBase<ConnectionType> {
    friend class TraditionalSmtpsFsm<ConnectionType>;
    static constexpr size_t MAX_BODY_BYTES = 10 * 1024 * 1024;

public:
    MailServerBase* get_server() const { return static_cast<MailServerBase*>(this->m_server); }
    SmtpsSession(
        MailServerBase* server,
        std::unique_ptr<ConnectionType> connection,
        std::shared_ptr<TraditionalSmtpsFsm<ConnectionType>> fsm);

    ~SmtpsSession() {
        if (inbound_spool_slot_) inbound_spool_budget_->release();
        this->session_authenticated_ = context_.is_authenticated;
    }

    void set_listener_config(const ListenerConfig& lc, std::optional<InboundAckMode> ack = std::nullopt) {
        context_.listener_config = lc;
        listener_ack_override_ = ack;
    }
    InboundAckMode effective_inbound_ack(InboundAckMode fallback) const {
        return listener_ack_override_.value_or(fallback);
    }

    static void start(std::shared_ptr<SmtpsSession> self);
    static void start_after_starttls(std::shared_ptr<SmtpsSession> self);

    void handle_read(const std::string& data) override;
    void trace_append_inbound(const std::string& data) override;
    void process_read() override;
    bool has_buffered_input() const override;
    std::string extract_one_line() override;
    std::chrono::milliseconds compute_reply_delay() const override;
    void* get_fsm() const override;
    void* get_context() override;

    void set_current_state(int state) override;
    void set_next_event(int event) override;
    int get_current_state() const override;
    int get_next_event() const override;
    std::string get_last_command_args() const override;
    std::string take_auth_input() { return std::exchange(last_command_args_, {}); }

    // ── Mail 实体管理（已从 pr::SessionBase 下放到此）──────────────
    mail* get_mail() { return mail_.get(); }
    std::unique_ptr<mail> get_mail_ptr() { return std::move(mail_); }

    void create_mail_on_data_command();
    using SubmitComplete = std::function<void(SmtpSubmissionResult)>;
    void async_submit_mail(InboundAckMode ack_mode, std::chrono::milliseconds timeout, SubmitComplete complete);
    void set_inbound_spool(std::shared_ptr<persist_storage::InboundDurableSpool> spool,
                           std::shared_ptr<storage::IStorageProvider> writer,
                           std::shared_ptr<persist_storage::InboundSpoolBodyBudget> budget,
                           SmtpSpoolRole role) {
        inbound_spool_ = std::move(spool);
        inbound_spool_writer_ = std::move(writer);
        inbound_spool_budget_ = std::move(budget);
        inbound_spool_role_ = role;
    }
    bool reserve_inbound_spool_body() {
        if (!inbound_spool_) return true;
        if (inbound_spool_slot_ || !inbound_spool_allows_data()) return false;
        inbound_spool_slot_ = inbound_spool_budget_ && inbound_spool_budget_->try_acquire();
        return inbound_spool_slot_;
    }
    bool uses_inbound_spool() const { return static_cast<bool>(inbound_spool_); }
    SmtpSpoolRole inbound_spool_role() const { return inbound_spool_role_; }
    bool add_inbound_spool_relay_recipient(std::string address);
    void pin_inbound_spool_recipient(std::string address, std::function<void(repository::InboundSpoolLookup)> complete);
    bool inbound_spool_allows_data() const;
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    void set_durable_spool(std::shared_ptr<persist_storage::SmtpDurableSpool> spool) { durable_spool_ = std::move(spool); }
    bool uses_batched_durable_spool() const { return durable_spool_ && durable_spool_->batched(); }
    bool durable_spool_recipient_allowed(std::string_view address) const {
        return durable_spool_ && durable_spool_->accepts_recipient(address);
    }
    bool durable_spool_allows_data() const {
        const auto& addresses = context_.recipient_addresses;
        return !durable_spool_ || (addresses.size() == 1 && durable_spool_->allows_data(addresses.front()));
    }
#endif

    // 冲刷剩余缓冲并异步持久化正文（含 fsync）；回调携带 (是否落盘成功, 错误信息)。
    // 本地 runtime 可卸载 fsync；完成回连接 executor 更新 writer/session，
    // 保持后续 MIME/协议续作不占 commit worker。回调同时保活本次 writer，
    // 关闭或 reset 后的旧提交不得作用于新邮件。
    void commit_body_async(std::function<void(bool ok, const storage::IoError& error)> cb);
    const std::shared_ptr<diagnostics::SmtpPipelineTrace>& pipeline_trace() const noexcept { return pipeline_trace_; }

    void reset_mail_state();
    void discard_current_mail();

    void process_message_data(const std::string& data);
    void finalize_attachment_from_context();
    void parse_smtp_command(const std::string& data);

private:
    bool awaiting_auth_response() const;
    void handle_write_failure();
    void finalize_submission_metadata();
    void transfer_mail_ownership_to_outbound();
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    bool async_submit_durable_spool(std::chrono::milliseconds timeout, persist_storage::SmtpDurableSpool::Complete complete);
#endif

    // 将 DATA 阶段收到的正文数据交给 body_writer_
    // 缓冲、刷盘与偏移推进全部由 MailBodyWriter 负责
    void append_body_data(const char* data, size_t size);

    // 清理邮件相关的所有文件（邮件体和附件）
    // 在邮件持久化失败或需要删除时调用
    void cleanup_mail_files(mail* mail_ptr);

    std::shared_ptr<TraditionalSmtpsFsm<ConnectionType>> fsm_;
    // state_ 跨线程访问：io 线程在 has_buffered_input() 中读取，异步回调线程在
    // set_current_state() 中写入（DNS/DB 回调直接续跑 FSM）。用 atomic 消除竞争。
    std::atomic<int> state_{static_cast<int>(SmtpsState::INIT)};
    SmtpsEvent next_event_;
    bool ignore_current_command_;
    SmtpsContext context_;
    std::optional<InboundAckMode> listener_ack_override_;
    std::string last_command_args_;

    // 正文写入器。DATA 命令时创建，reset_mail_state() 时销毁；
    // 未 commit 就销毁会自动 abort 并删掉半成品文件。
    std::shared_ptr<storage::MailBodyWriter> body_writer_;
    std::shared_ptr<storage::IStorageProvider> body_provider_;
    std::size_t body_storage_shard_ = 0;
    bool body_requires_provider_ = false;
    bool body_requires_confirmed_publication_ = false;
    bool body_skip_unneeded_read_ = false;
    std::shared_ptr<diagnostics::SmtpPipelineTrace> pipeline_trace_;

    // 正文落盘前的超长行折叠器（跨 TCP 块携带半行，DATA 结束时 flush）。
    // reset_mail_state() 时一并 reset，与 body_writer_ 生命周期对齐。
    algorithm::LineFolder body_line_folder_;

    std::shared_ptr<persist_storage::PersistentQueue> persistent_queue_;
    std::shared_ptr<persist_storage::InboundDurableSpool> inbound_spool_;
    std::shared_ptr<storage::IStorageProvider> inbound_spool_writer_;
    std::shared_ptr<persist_storage::InboundSpoolBodyBudget> inbound_spool_budget_;
    SmtpSpoolRole inbound_spool_role_ = SmtpSpoolRole::local_inbound;
    bool inbound_spool_slot_ = false;
    std::vector<repository::InboundSpoolTarget> inbound_spool_targets_;
    std::vector<std::string> inbound_spool_relay_recipients_;
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    std::shared_ptr<persist_storage::SmtpDurableSpool> durable_spool_;
#endif
    std::shared_ptr<outbound::OutboundServer> outbound_server_;
    uint64_t submitting_mail_id_ = 0;

    std::unique_ptr<mail> mail_;
};

using TcpSmtpsSession = SmtpsSession<pr::TcpConnection>;
using SslSmtpsSession = SmtpsSession<pr::SslConnection>;

} // namespace mail_system


#endif // SMTPS_SESSION_H
