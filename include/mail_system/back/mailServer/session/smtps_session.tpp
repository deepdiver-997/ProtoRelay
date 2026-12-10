#pragma once

#include <exception>
#include "mail_system/back/storage/mail_object_key_layout.h"
#include "mail_system/back/storage/mail_body_key.h"
#include "mail_system/back/mailServer/smtps_server.h"
#include "mail_system/back/mailServer/outbound/outbound_types.hpp"
#include "mail_system/back/mailServer/outbound/mx_routing_utils.h"

namespace mail_system {

template <typename ConnectionType>
SmtpsSession<ConnectionType>::SmtpsSession(
    MailServerBase* server,
    std::unique_ptr<ConnectionType> connection,
    std::shared_ptr<TraditionalSmtpsFsm<ConnectionType>> fsm
) : pr::SessionBase<ConnectionType>(std::move(connection), server)
    , fsm_(std::move(fsm))
    , next_event_(SmtpsEvent::CONNECT)
    , ignore_current_command_(false)
    , context_()
    // TODO: `static_cast<SmtpsServer*>(server)` 假定 server 一定是 SmtpsServer。
    // 传非 SmtpsServer（如测试里的 pr::ServerBase 派生类）会在 server+0x228 处越界读堆垃圾，
    // 构造野 shared_ptr 导致间歇性 SIGBUS/SIGSEGV（smtps_fsm_test 曾 ~70% 崩溃）。
    // 加固选项（任选，勿再裸转型）：
    //   1) dynamic_cast<SmtpsServer*>(server) + null 兜底（需 RTTI，本项目已启用）
    //   2) pr::ServerBase 加虚访问器 get_persistent_queue()，SmtpsServer 覆写返回 m_persistentQueue
    //      （会向传输无关基类引入 SMTP 专属语义，抽象污染）
    //   3) 构造函数显式接收 shared_ptr<PersistentQueue> 参数（最纯，但需改 make_tcp_session 调用点）
    , persistent_queue_(static_cast<SmtpsServer*>(server)->m_persistentQueue)
    , outbound_server_(static_cast<SmtpsServer*>(server)->m_outboundServer) {}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::start(std::shared_ptr<SmtpsSession> self) {
    pr::SessionBase<ConnectionType>::do_handshake(
        self,
        pr::net::HandshakeRole::server,
        [](std::shared_ptr<pr::SessionBase<ConnectionType>> s, const std::error_code& ec) mutable {
            if (ec) { LOG_SESSION_ERROR("Handshake failed: {}", ec.message()); return; }
            s->rearm(s->config_read_timeout());   // 挂接看门狗：闲置/对端断电 over read_timeout 回收
            auto fsm = static_cast<TraditionalSmtpsFsm<ConnectionType>*>(s->get_fsm());
            fsm->process_event(s, SmtpsEvent::CONNECT);
        }
    );
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::start_after_starttls(std::shared_ptr<SmtpsSession> self) {
    pr::SessionBase<ConnectionType>::do_handshake(
        self,
        pr::net::HandshakeRole::server,
        [](std::shared_ptr<pr::SessionBase<ConnectionType>> s, const std::error_code& ec) mutable {
            if (ec) { LOG_SESSION_ERROR("STARTTLS handshake failed: {}", ec.message()); return; }
            s->set_current_state(static_cast<int>(SmtpsState::WAIT_EHLO));
            // 防御性空输入占位（被真实命令的 parse 覆盖前若被派发，EMPTY 自环
            // 静默吞掉；此前占位为 TIMEOUT，空行分离后统一 EMPTY 语义）
            s->set_next_event(static_cast<int>(SmtpsEvent::EMPTY));
            LOG_SMTP_DETAIL_INFO("STARTTLS handshake complete, waiting for EHLO on TLS session");
            s->rearm(s->config_read_timeout());
            s->do_async_read();
        }
    );
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::handle_read(const std::string& data) {
    // watchdog：每个入站单元（命令 / DATA 数据块）续命。经 rearm post 到 io 线程，
    // 从 worker 线程续跑路径（drain）被调用也安全。闲置 over read_timeout 即回收。
    this->rearm(this->config_read_timeout());
    parse_smtp_command(data);
}

template <typename ConnectionType>
bool SmtpsSession<ConnectionType>::has_buffered_input() const {
    // SMTP 保持对裸 \n 的兼容性（部分客户端不遵守 CRLF 规范）
    if (static_cast<SmtpsState>(state_.load(std::memory_order_acquire)) == SmtpsState::IN_MESSAGE)
        return !this->command_read_buffer_.empty();
    return this->command_read_buffer_.find('\n') != std::string::npos;
}

template <typename ConnectionType>
std::string SmtpsSession<ConnectionType>::extract_one_line() {
    // IN_MESSAGE 状态下返回全部缓冲数据（body 按块处理）
    if (static_cast<SmtpsState>(state_.load(std::memory_order_acquire)) == SmtpsState::IN_MESSAGE)
        return this->take_buffered_input();

    auto pos = this->command_read_buffer_.find('\n');
    if (pos == std::string::npos) return {};
    std::string line = this->command_read_buffer_.substr(0, pos + 1);
    this->command_read_buffer_.erase(0, pos + 1);
    return line;
}

template <typename ConnectionType>
std::chrono::milliseconds SmtpsSession<ConnectionType>::compute_reply_delay() const {
    return std::chrono::milliseconds(0);
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::process_read() {
    if (ignore_current_command_) {
        ignore_current_command_ = false;
        this->do_async_read();
        return;
    }
    auto fsm = static_cast<TraditionalSmtpsFsm<ConnectionType>*>(this->get_fsm());
    fsm->auto_process_event(this->shared_from_this());
}

template <typename ConnectionType>
void* SmtpsSession<ConnectionType>::get_fsm() const {
    return fsm_.get();
}

template <typename ConnectionType>
void* SmtpsSession<ConnectionType>::get_context() {
    return &context_;
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::set_current_state(int state) {
    state_.store(state, std::memory_order_release);
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::set_next_event(int event) {
    next_event_ = static_cast<SmtpsEvent>(event);
}

template <typename ConnectionType>
int SmtpsSession<ConnectionType>::get_current_state() const {
    return state_.load(std::memory_order_acquire);
}

template <typename ConnectionType>
int SmtpsSession<ConnectionType>::get_next_event() const {
    return int(next_event_);
}

template <typename ConnectionType>
std::string SmtpsSession<ConnectionType>::get_last_command_args() const {
    return last_command_args_;
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::commit_body_async(
    std::function<void(bool ok, const storage::IoError& error)> cb) {
    if (!this->get_mail()) {
        // 压根没有邮件（例如 DATA 之前就被拒），无正文可提交
        if (cb) cb(true, storage::IoError{});
        return;
    }
    if (!body_writer_) {
        // 有邮件却没有写入器 = 打开写入流时就失败了，正文从未落盘。
        // 这里绝不能回调 true，否则会放一封空正文的邮件过去并回 250。
        LOG_SESSION_ERROR("Mail {} has no body write stream, cannot commit",
                          this->get_mail()->id);
        handle_write_failure();
        if (cb) cb(false, storage::IoError::permanent("no body write stream"));
        return;
    }

    // Pin this writer as well as the session: reset may replace body_writer_ while
    // a commit is queued. Completion and MIME continuation belong to the socket.
    auto writer = body_writer_;
    const auto mail_id = this->get_mail()->id;
    auto executor = this->get_connection().executor();
    auto dispatch_failed = std::make_shared<std::atomic<bool>>(false);
    auto trace = pipeline_trace_;
    if (trace) trace->mark(diagnostics::SmtpStage::data_end);
    writer->commit_async(
        [self = this->shared_from_this(), writer, mail_id, dispatch_failed, cb = std::move(cb)]
        (bool ok, const storage::IoError& error) mutable {
            // A failed executor cannot safely run protocol cleanup on the storage
            // thread. Leave the paused connection to its watchdog/root quiescence;
            // never continue to a success ACK or touch owner-thread mail state.
            if (dispatch_failed->load()) {
                LOG_SESSION_ERROR("Commit completion dispatch failed for mail {}", mail_id);
                return;
            }
            auto* s = static_cast<SmtpsSession<ConnectionType>*>(self.get());
            if (s->is_closed() || s->body_writer_ != writer ||
                !s->get_mail() || s->get_mail()->id != mail_id) return;
            if (!ok) {
                LOG_SESSION_ERROR("Failed to commit mail body for mail {}: {} (retryable={})",
                                  mail_id, error.message, error.retryable());
                s->handle_write_failure();
            } else {
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
                auto& path = s->get_mail()->body_path;
                if (storage::is_pending_local_segment_key(path)) {
                    std::string committed_key;
                    try { committed_key = writer->committed_key(); } catch (...) {}
                    if (!storage::is_local_segment_key(committed_key) ||
                        storage::is_pending_local_segment_key(committed_key)) {
                        s->handle_write_failure();
                        if (cb) cb(false, storage::IoError::retryable("missing committed segment locator", EIO));
                        return;
                    }
                    path.swap(committed_key);
                }
#endif
                LOG_SESSION_INFO("Committed mail body, {} bytes", writer->bytes_total());
            }
            if (cb) cb(ok, error);
        },
        [executor = std::move(executor), self = this->shared_from_this(), writer,
         mail_id, dispatch_failed, trace](std::function<void()> completion) {
            try {
                if (trace) trace->mark(diagnostics::SmtpStage::storage_done);
                executor->post([self, writer, mail_id, trace, completion = std::move(completion)]() mutable {
                    if (trace) trace->mark(diagnostics::SmtpStage::storage_owner);
                    auto* s = static_cast<SmtpsSession<ConnectionType>*>(self.get());
                    // Cancel before publication: afterwards both the stream and
                    // writer would be committed and could retain an orphan body.
                    if (s->is_closed() || s->body_writer_ != writer ||
                        !s->get_mail() || s->get_mail()->id != mail_id) writer->abort();
                    completion();
                });
            } catch (...) {
                dispatch_failed->store(true);
                throw;
            }
        });
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::handle_write_failure() {
    if (!this->get_mail()) {
        return;
    }

    if (this->get_mail()->persist_status == persist_storage::PersistStatus::PENDING) {
        this->get_mail()->persist_status = persist_storage::PersistStatus::CANCELLED;
        LOG_SESSION_WARN("Mail {} write failed, marked as CANCELLED", this->get_mail()->id);
    } else {
        LOG_SESSION_WARN("Mail {} write failed after processing started, submitting delete task", this->get_mail()->id);
        if (persistent_queue_) {
            // 队列在本次调用内同步快照分片/id 后自行投递异步擦除；这里不得把
            // mail* 捕获进工作线程 lambda：session 复位（mail_ = nullptr）可能
            // 先于任务执行，池线程延迟解引用即 use-after-free（ASan 实证）。
            persistent_queue_->delete_task(*this->get_mail());
        }
    }
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::append_body_data(const char* data, size_t size) {
    if (!body_writer_) {
        LOG_SESSION_WARN("Body data arrived without an open write stream, dropping {} bytes", size);
        return;
    }

    // 首次失败已通过 handle_write_failure 标记 CANCELLED / 提交清理任务；
    // 之后每个 chunk 都只是丢弃，避免重复提交 delete_task 刷爆工作线程池。
    if (body_writer_->failed()) {
        return;
    }

    storage::IoError error;
    const auto write_started = pipeline_trace_ ? diagnostics::SmtpPipelineTrace::now_us() : 0;
    const bool written = body_writer_->write(data, size, error);
    if (pipeline_trace_) pipeline_trace_->add_write_us(diagnostics::SmtpPipelineTrace::now_us() - write_started);
    if (!written) {
        LOG_SESSION_ERROR("Failed to write mail body for mail {}: {}",
                          this->get_mail() ? this->get_mail()->id : 0,
                          error.message);
        handle_write_failure();
    }
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::create_mail_on_data_command() {
    if (this->get_mail()) {
        LOG_SESSION_WARN("Mail already created, skipping");
        return;
    }

    LOG_SESSION_INFO("Creating new mail object on DATA command");
    try { pipeline_trace_ = diagnostics::SmtpPipelineTrace::sample(); } catch (...) {}
    this->mail_ = std::make_unique<mail>();
    auto& gen = algorithm::get_snowflake_generator();
    this->get_mail()->from = context_.sender_address;
    this->get_mail()->to = context_.recipient_addresses;
    this->mail_->id = gen.next_id();
    for (size_t i = 0; i < this->get_mail()->to.size(); ++i) {
        this->mail_->ids.push_back(gen.next_id());
    }
    this->get_mail()->send_time = std::time(nullptr);
    this->get_mail()->status = 1;
    this->get_mail()->box_id = 1;
    this->get_mail()->subject = "(无主题)";
    this->get_mail()->persist_status = persist_storage::PersistStatus::PENDING;

    auto storage_provider = this->get_server()->m_shardRouter->get_storage(
        static_cast<size_t>(this->context_.shard_index));
    if (storage_provider) {
        try {
            auto& layout = dynamic_cast<storage::IMailObjectKeyLayout&>(*storage_provider);
            this->get_mail()->body_path = layout.build_smtp_mail_body_key(this->get_mail()->id);
        } catch (const std::exception& error) {
            LOG_SESSION_ERROR("Cannot resolve mail body object key: {}", error.what());
            // Match open_write failure: no stream, CANCELLED, and DATA_END
            // rejects commit instead of accepting an empty body or local path.
            handle_write_failure();
            return;
        }
    } else {
        auto cfg = std::atomic_load(&this->get_server()->m_config);
        std::string body_path = cfg->mail_storage_path;
        if (!body_path.empty() && body_path.back() != '/' && body_path.back() != '\\') {
            body_path.push_back('/');
        }
        body_path += std::to_string(this->get_mail()->id);
        this->get_mail()->body_path = body_path;
    }

    // 整个 DATA 阶段只打开一次写入句柄，写入位置由 MailBodyWriter 用显式 offset 管理。
    // 没有 storage provider 时直接用本地文件流，不再各处重复手写 ofstream。
    storage::IoError open_error;
    std::unique_ptr<storage::IWriteStream> stream;
    if (storage_provider) {
        stream = storage_provider->open_write(this->get_mail()->body_path, open_error);
    } else {
        stream = storage::LocalFileWriteStream::open(this->get_mail()->body_path, open_error);
    }
    if (!stream) {
        LOG_SESSION_ERROR("Failed to open mail body write stream for {}: {}",
                          this->get_mail()->body_path, open_error.message);
        body_writer_ = std::make_shared<storage::MailBodyWriter>(std::move(open_error));
        handle_write_failure();
        return;
    }
    body_writer_ = std::make_shared<storage::MailBodyWriter>(std::move(stream));

    LOG_SESSION_INFO("Created mail {} on DATA command, from: {}, recipients: {}",
        this->get_mail()->id, this->get_mail()->from, this->get_mail()->to.size());
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::finalize_submission_metadata() {
    if (!context_.parsed_subject.empty()) {
        this->get_mail()->subject = context_.parsed_subject;
    }
    if (!context_.source_message_id.empty()) {
        this->get_mail()->source_message_id = context_.source_message_id;
    }
    this->get_mail()->header = context_.header_buffer;

    for (auto& att : context_.streamed_attachments) {
        this->get_mail()->attachments.push_back(std::move(att));
    }
}

template <typename ConnectionType>
persist_storage::SubmitOwnedMailResult SmtpsSession<ConnectionType>::submit_mail_to_queue() {
    persist_storage::SubmitOwnedMailResult result;
    if (!this->get_mail()) {
        result.error = "no current mail";
        LOG_SESSION_WARN("No mail to submit");
        return result;
    }
    finalize_submission_metadata();
    const auto& body_path = this->get_mail()->body_path;
    if (storage::is_pending_local_segment_key(body_path)) {
        result.error = "local segment locator is not committed";
        return result;
    }
    if (!persistent_queue_ && storage::is_versioned_mail_body_key(body_path)) {
        result.error = "versioned mail body publication requires a persistence queue";
        return result;
    }
    if (persistent_queue_) {
        auto owned_mail = this->get_mail_ptr();
        result = persistent_queue_->submit_owned_mail(std::move(owned_mail),
                                                      static_cast<std::size_t>(context_.shard_index), pipeline_trace_);
        if (!result.accepted) {
            this->mail_ = std::move(result.rejected_mail);
            LOG_SESSION_ERROR("Failed to submit mail {} to persistent queue: {}",
                              this->get_mail() ? this->get_mail()->id : 0,
                              result.error);
            return result;
        }
        pending_submission_ = result.ticket;
        LOG_SESSION_INFO("Submitted mail {} to persistent queue", pending_submission_.mail_id);
    } else {
        // 压测 / 无 DB 模式：直接标记接受
        result.accepted = true;
        result.ticket.mail_id = this->get_mail()->id;
        result.ticket.status = this->get_mail()->persist_status;
        result.ticket.complete(persist_storage::PersistStatus::SUCCESS);
        pending_submission_ = result.ticket;
        LOG_SESSION_INFO("Mail {} accepted without persistence (null queue)", this->get_mail()->id);
        // 无 DB 中继直投（引擎存在 + 有外部收件人才生效）。放在最后：可能
        // 转移 mail_ 所有权，上面的日志/票据读取须先完成。
        transfer_mail_ownership_to_outbound();
    }

    return result;
}

#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
template <typename ConnectionType>
bool SmtpsSession<ConnectionType>::async_submit_durable_spool(
    std::chrono::milliseconds timeout, persist_storage::SmtpDurableSpool::Complete complete) {
    using persist_storage::SmtpSpoolCompletion;
    const auto* message = this->get_mail();
    if (!durable_spool_ || !message) return false;
    finalize_submission_metadata();
    if (context_.is_authenticated || context_.shard_index != 0 || message->to.size() != 1 ||
        message->ids.size() != 1 || !durable_spool_->accepts_recipient(message->to.front()) ||
        message->save_sent_copy || !message->source_message_id.empty() || !message->attachments.empty() ||
        !storage::is_local_segment_key(message->body_path) || storage::is_pending_local_segment_key(message->body_path))
        return false;

    struct Wait {
        std::shared_ptr<pr::net::ITimer> timer;
        persist_storage::SmtpDurableSpool::Complete complete;
    };
    auto executor = this->get_connection().executor();
    auto wait = std::make_shared<Wait>(Wait{executor->make_timer(), std::move(complete)});
    const auto finish = [wait](SmtpSpoolCompletion result) {
        // Both the timer and the writer notification dispatch on this executor.
        if (!wait->complete) return;
        auto notify = std::move(wait->complete);
        try { wait->timer->cancel(); } catch (...) {}
        notify(result);
    };
    persist_storage::SmtpSpoolMail record{message->id, message->ids.front(), static_cast<int64_t>(message->send_time),
                                         message->body_path, message->from, message->subject};
    const bool admitted = durable_spool_->submit(std::move(record), message->to.front(),
        [executor, finish](SmtpSpoolCompletion result) {
        try { executor->post([finish, result] { finish(result); }); }
        catch (...) { LOG_SESSION_ERROR("Cannot dispatch durable spool completion"); }
    });
    if (!admitted) return false;

    // Accepted staging work may become durable even if this connection closes
    // or times out. The session must no longer compensate by discarding it.
    mail_.reset();
    try {
        wait->timer->expires_after(timeout);
        wait->timer->async_wait([finish](const std::error_code& error) {
            if (!error) finish(SmtpSpoolCompletion::unknown);
        });
    } catch (...) {
        finish(SmtpSpoolCompletion::unknown);
    }
    return true;
}
#endif

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::transfer_mail_ownership_to_outbound() {
    // 无 DB 中继直投：SmtpsServer 在 non-perf + external_delivery_enabled 且
    // 无持久化队列时装配直投引擎。出站引擎 submit() 自包含（静态路由命中时
    // 跳过 DNS），outbox 拉取与结果记账在空池上是空操作。逐收件人建任务、
    // 各持一份 mail 拷贝（与 PersistentQueue 的 outbox 记录任务同构）；
    // 正文文件在 commit_body 已落盘，null-queue 模式下无人回收（与既有
    // 压测行为一致）。本域收件人无用户体系可投，跳过——与 250 接受前的
    // null-queue 语义相同。
    auto outbound = outbound_server_;
    if (!outbound || !this->get_mail()) return;
    const std::string local_domain = get_server()->m_domain;

    const auto owned = this->get_mail_ptr(); // 转移所有权；域外任务持有拷贝
    if (!owned) return;
    const std::uint64_t mail_id = owned->id;
    size_t handed = 0;
    for (const auto& recipient : owned->to) {
        const auto at = recipient.rfind('@');
        if (at == std::string::npos || at + 1 >= recipient.size()) continue;
        const std::string domain = recipient.substr(at + 1);
        if (domain.empty() || domain == local_domain) continue;
        auto task = std::make_unique<outbound::MailDeliveryTask>();
        task->mail_id = mail_id;
        task->record_id = 0; // 无 outbox 行：结果记账走空池
        task->sender = owned->from;
        task->recipient = recipient;
        task->mail_ptr = std::make_shared<mail>(*owned);
        if (auto router = get_server()->get_shard_router())
            task->body_storage = router->get_storage(static_cast<size_t>(this->context_.shard_index));
        outbound->submit(std::move(task));
        ++handed;
    }
    if (handed > 0)
        LOG_SESSION_INFO("Mail {} handed to direct outbound relay: {} external recipient(s)",
                         mail_id, handed);
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::async_wait_pending_mail(
    std::chrono::milliseconds timeout, persist_storage::PersistCompletion::Complete callback) {
    pending_submission_.async_wait(this->get_connection().executor(), timeout, std::move(callback));
}

template <typename ConnectionType>
bool SmtpsSession<ConnectionType>::check_mail_persist_status() {
    if (!has_pending_mail_submission()) {
        LOG_SESSION_WARN("No pending mail submission to check persist status");
        return false;
    }

    auto status = get_pending_mail_persist_status();

    if (status == persist_storage::PersistStatus::SUCCESS) {
        LOG_SESSION_INFO("Mail {} persisted successfully", pending_submission_.mail_id);
        return true;
    }

    if (status == persist_storage::PersistStatus::PENDING ||
        status == persist_storage::PersistStatus::PROCESSING) {
        // 仍在处理中，调用方应继续等待
        LOG_SESSION_DEBUG("Mail {} still processing (status {})",
                          pending_submission_.mail_id,
                          static_cast<int>(status));
        return false;
    }

    LOG_SESSION_ERROR("Mail {} persist failed with status {}",
        pending_submission_.mail_id, static_cast<int>(status));
    return false;
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::discard_current_mail() {
    if (!this->get_mail()) {
        return;
    }
    cleanup_mail_files(this->get_mail());
    reset_mail_state();
}

template <typename ConnectionType>
bool SmtpsSession<ConnectionType>::has_pending_mail_submission() const {
    return pending_submission_.valid();
}

template <typename ConnectionType>
persist_storage::PersistStatus SmtpsSession<ConnectionType>::get_pending_mail_persist_status() const {
    if (!pending_submission_.valid()) {
        return persist_storage::PersistStatus::CANCELLED;
    }
    return pending_submission_.status.load();
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::cancel_pending_mail_submission() {
    if (pending_submission_.valid()) {
        pending_submission_.request_cancel();
    }
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::clear_pending_mail_submission() {
    pending_submission_ = persist_storage::PersistSubmissionTicket{};
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::cleanup_mail_files(mail* mail_ptr) {
    if (!mail_ptr) {
        return;
    }

    // An unfinished split upload owns its cleanup. Do not race its live PUTs with DELETE.
    const bool split_upload_pending = storage::is_split_mail_key(mail_ptr->body_path) &&
                                     (!body_writer_ || !body_writer_->committed());
    if (!mail_ptr->body_path.empty() && !split_upload_pending) {
        auto router = this->get_server()->get_shard_router();
        auto provider = router ? router->get_storage(static_cast<size_t>(this->context_.shard_index)) : nullptr;
        if (provider) {
            storage::IoError error;
            if (provider->remove_object(mail_ptr->body_path, error)) {
                LOG_SESSION_INFO("Cleaned up mail body: {}", mail_ptr->body_path);
            } else {
                LOG_SESSION_WARN("Failed to clean up mail body: {}, error={}", mail_ptr->body_path, error.message);
            }
        } else if (storage::is_versioned_mail_body_key(mail_ptr->body_path)) {
            LOG_SESSION_WARN("Cannot clean up versioned mail_id={} without storage provider", mail_ptr->id);
        } else if (std::remove(mail_ptr->body_path.c_str()) == 0) {
            LOG_SESSION_INFO("Deleted mail body file: {}", mail_ptr->body_path);
        } else {
            LOG_SESSION_WARN("Failed to delete mail body file: {}", mail_ptr->body_path);
        }
    }

    for (const auto& att : mail_ptr->attachments) {
        if (!att.filepath.empty()) {
            if (this->get_server()->m_shardRouter->get_storage(static_cast<size_t>(this->context_.shard_index))) {
                storage::IoError error;
                if (this->get_server()->m_shardRouter->get_storage(static_cast<size_t>(this->context_.shard_index))->remove_object(att.filepath, error)) {
                    LOG_SESSION_INFO("Deleted attachment file: {}", att.filepath);
                } else {
                    LOG_SESSION_WARN("Failed to delete attachment file: {}, error={}", att.filepath, error.message);
                }
            } else if (std::remove(att.filepath.c_str()) == 0) {
                LOG_SESSION_INFO("Deleted attachment file: {}", att.filepath);
            } else {
                LOG_SESSION_WARN("Failed to delete attachment file: {}", att.filepath);
            }
        }
    }

    for (const auto& att : context_.streamed_attachments) {
        if (!att.filepath.empty()) {
            if (std::remove(att.filepath.c_str()) == 0) {
                LOG_SESSION_INFO("Deleted streamed attachment file: {}", att.filepath);
            } else {
                LOG_SESSION_WARN("Failed to delete streamed attachment file: {}", att.filepath);
            }
        }
    }
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::reset_mail_state() {
    this->mail_ = nullptr;
    // In-flight completion pins the old writer; request abort explicitly rather
    // than relying on destruction when the session drops its own reference.
    if (body_writer_) body_writer_->abort();
    body_writer_.reset();
    pipeline_trace_.reset();
    body_line_folder_.reset();
    clear_pending_mail_submission();

    context_.mail_data.clear();
    context_.header_buffer.clear();
    context_.parsed_subject.clear();
    context_.source_message_id.clear();
    context_.text_body_buffer.clear();
    context_.line_buffer.clear();
    context_.body_limit_exceeded = false;
    context_.streaming_enabled = false;
    context_.multipart = false;
    context_.boundary.clear();
    context_.sender_address.clear();
    context_.recipient_addresses.clear();
    context_.streamed_attachments.clear();

    LOG_SESSION_DEBUG("Mail state reset");
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::process_message_data(const std::string& data) {
    algorithm::process_message_data(context_, data);
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::finalize_attachment_from_context() {
    if (context_.current_part_is_attachment && !context_.current_attachment_filename.empty()) {
        // 附件字节已包含在 body 文件中（DATA 阶段整体落盘），此处仅记录元数据
        attachment att;
        att.filename = context_.current_attachment_filename;
        att.filepath = context_.current_attachment_path;
        att.mime_type = context_.current_part_mime.empty() ? "application/octet-stream" : context_.current_part_mime;
        att.file_size = context_.current_attachment_size;
        att.upload_time = std::time(nullptr);

        context_.streamed_attachments.push_back(std::move(att));
        LOG_SESSION_DEBUG("Attachment finalized and added, total count={}", context_.streamed_attachments.size());
    }

    context_.current_attachment_filename.clear();
    context_.current_attachment_path.clear();
    context_.current_attachment_size = 0;
    context_.current_part_headers.clear();
    context_.current_part_mime.clear();
    context_.current_part_encoding.clear();
    context_.current_part_is_attachment = false;
    context_.base64_remainder.clear();
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::parse_smtp_command(const std::string& data) {
    std::string trimmed;

    if (static_cast<SmtpsState>(state_.load(std::memory_order_acquire)) != SmtpsState::IN_MESSAGE) {
        // extract_one_line 已返回一条完整命令（含 \n），直接 trim 即可
        trimmed = algorithm::trim(data);

        if (trimmed.empty()) {
            // 空行 → EMPTY 事件（fsm 引擎分离，2026-10-26）：此前空行被重载成
            // TIMEOUT 再靠 handle_timeout 的 handle_read("") 再解析分流。
            next_event_ = SmtpsEvent::EMPTY;
            last_command_args_.clear();
            return;
        }

        LOG_SESSION_DEBUG("Handling data: {}", data);
    } else {
        trimmed = algorithm::trim(data);
        LOG_SESSION_DEBUG("Handling data: {}", data);
    }

    if (static_cast<SmtpsState>(state_.load(std::memory_order_acquire)) == SmtpsState::IN_MESSAGE) {
        // DATA 终结符检测/剥离先行：之后所有处理（multipart 引擎、正文落盘）
        // 一律基于剥离后的 write_chunk，终结符行与流水线残余命令不再进引擎。
        bool data_end_seen = (trimmed == ".") || (data.find("\r\n.\r\n") != std::string::npos);
        std::string write_chunk = data;
        if (data_end_seen) {
            // 去掉终止符"\r\n.\r\n"部分避免写入
            size_t pos = write_chunk.find("\r\n.\r\n");
            if (pos != std::string::npos) {
                // 终止符之后的剩余数据（如下一条命令）推回缓冲区
                std::string remaining = write_chunk.substr(pos + 5);
                write_chunk = write_chunk.substr(0, pos);
                if (!remaining.empty())
                    this->command_read_buffer_.append(remaining);
            } else if (trimmed == "." || trimmed == ".\r\n") {
                write_chunk.clear();
            }
        }

        // multipart/附件引擎：喂终结符剥离后的数据（RFC 5321 §4.5.2 去点填充
        // 在其行循环内做，覆盖流式附件与缓冲正文两条路）。
        process_message_data(write_chunk);

        if (!write_chunk.empty()) {
            // 去点填充 + 落盘前折叠超长行（≤2048 字节，防止 BODY[HEADER]/POP3
            // RETR 等原始内容路径对弱缓冲客户端断连）。两者都在折叠器内完成，
            // 折叠器跨块携带半行，行级安全；数据结束时须 flush()（见下 data_end_seen）。
            write_chunk = body_line_folder_.feed(write_chunk);
            append_body_data(write_chunk.data(), write_chunk.size());
        }

        if (data_end_seen) {
            if (std::string tail = body_line_folder_.flush(); !tail.empty()) {
                append_body_data(tail.data(), tail.size());
            }
            finalize_attachment_from_context();
            next_event_ = SmtpsEvent::DATA_END;
            last_command_args_.clear();
        } else {
            next_event_ = SmtpsEvent::DATA;
            if (!context_.streaming_enabled) {
                if (!trimmed.empty() && trimmed[0] == '.') {
                    last_command_args_ = data.substr(data.find('.') + 1);
                } else {
                    last_command_args_ = data;
                }
            } else {
                last_command_args_.clear();
            }
        }

        if (fsm_) {
            LOG_SESSION_DEBUG("IN_MESSAGE next_event_: {}", fsm_->get_event_name(next_event_));
        }
        return;
    }

    ignore_current_command_ = false;

    auto st = static_cast<SmtpsState>(state_.load(std::memory_order_acquire));
    if (st == SmtpsState::WAIT_AUTH_USERNAME || st == SmtpsState::WAIT_AUTH_PASSWORD ||
        (st == SmtpsState::WAIT_AUTH && context_.plain_auth_expected)) {
        next_event_ = SmtpsEvent::AUTH;
        last_command_args_ = trimmed;
        if (fsm_) {
            LOG_SESSION_DEBUG("AUTH next_event_: {}", fsm_->get_event_name(next_event_));
        }
        return;
    }

    std::string command;
    std::string args;
    std::string upper_trimmed = trimmed;
    std::transform(upper_trimmed.begin(), upper_trimmed.end(), upper_trimmed.begin(), ::toupper);

    if (upper_trimmed.compare(0, 9, "MAIL FROM") == 0) {
        command = "MAIL FROM";
        args = trimmed.substr(4);
    } else if (upper_trimmed.compare(0, 7, "RCPT TO") == 0) {
        command = "RCPT TO";
        args = trimmed.substr(4);
    } else {
        size_t space_pos = trimmed.find(' ');
        if (space_pos != std::string::npos) {
            command = trimmed.substr(0, space_pos);
            args = trimmed.substr(space_pos + 1);
        } else {
            command = trimmed;
        }
        std::transform(command.begin(), command.end(), command.begin(), ::toupper);
    }

    last_command_args_ = args;

    LOG_SESSION_DEBUG("command: {}, args: {}", command, args);

    if (command == "EHLO" || command == "HELO") {
        next_event_ = SmtpsEvent::EHLO;
    } else if (command == "AUTH") {
        next_event_ = SmtpsEvent::AUTH;
    } else if (command == "MAIL FROM") {
        next_event_ = SmtpsEvent::MAIL_FROM;
    } else if (command == "RCPT TO") {
        next_event_ = SmtpsEvent::RCPT_TO;
    } else if (command == "DATA") {
        next_event_ = SmtpsEvent::DATA;
    } else if (command == "QUIT") {
        next_event_ = SmtpsEvent::QUIT;
    } else if (command == "STARTTLS") {
        next_event_ = SmtpsEvent::STARTTLS;
    } else {
        next_event_ = SmtpsEvent::ERROR;
        last_command_args_ = "Unknown command: " + command;
    }

    if (fsm_) {
        LOG_SESSION_DEBUG("next_event_: {}", fsm_->get_event_name(next_event_));
    }
}

} // namespace mail_system
