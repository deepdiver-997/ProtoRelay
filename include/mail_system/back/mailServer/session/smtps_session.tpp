#pragma once

#include <exception>
#include <stdexcept>
#include "mail_system/back/mailServer/smtps_server.h"
#include "mail_system/back/mailServer/outbound/outbound_types.hpp"
#include "mail_system/back/mailServer/outbound/mx_routing_utils.h"

namespace mail_system {

template <typename ConnectionType>
SmtpsSession<ConnectionType>::SmtpsSession(
    TypedMailServerBase<SmtpConfig>* server,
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
    writer->commit_body_async(
        [self = this->shared_from_this(), writer, mail_id, dispatch_failed, cb = std::move(cb)]
        (std::optional<storage::CommittedMailBody> body, const storage::IoError& error) mutable {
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
            if (!body) {
                LOG_SESSION_ERROR("Failed to commit mail body for mail {}: {} (retryable={})",
                                  mail_id, error.message, error.retryable());
                s->handle_write_failure();
            } else {
                s->get_mail()->body_path = std::move(body->locator);
                s->body_requires_provider_ = body->requires_provider;
                s->body_requires_confirmed_publication_ = body->requires_confirmed_publication;
                s->body_skip_unneeded_read_ = body->skip_read_without_metadata_or_verification;
                LOG_SESSION_INFO("Committed mail body, {} bytes", writer->bytes_total());
            }
            if (cb) cb(bool(body), error);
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
    if (!mail_ || mail_->persist_status != persist_storage::PersistStatus::PENDING) return;
    // A writer failure precedes admission. Aborting its stream cannot require
    // compensation in a publication queue that has never seen this message.
    mail_->persist_status = persist_storage::PersistStatus::CANCELLED;
    LOG_SESSION_WARN("Mail {} write failed, marked as CANCELLED", mail_->id);
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::append_body_data(const char* data, size_t size) {
    if (!body_writer_) {
        LOG_SESSION_WARN("Body data arrived without an open write stream, dropping {} bytes", size);
        return;
    }

    // 首次失败已通过 handle_write_failure 标记 CANCELLED / 提交清理任务；
    // 之后每个 chunk 都只是丢弃，避免重复提交 delete_task 刷爆工作线程池。
    if (body_writer_->failed() || (inbound_spool_ && context_.body_limit_exceeded)) return;
    if (inbound_spool_) {
        const auto limit = persist_storage::InboundSpoolBodyBudget::max_body_bytes;
        const auto written = body_writer_->bytes_total();
        if (written > limit || size > limit - written) {
            context_.body_limit_exceeded = true;
            context_.abort_reason = "552 5.3.4 Message exceeds inbound spool size limit";
            body_writer_->abort();
            return;
        }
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
bool SmtpsSession<ConnectionType>::add_inbound_spool_relay_recipient(std::string address) {
    const auto folded = algorithm::to_lower(address);
    for (const auto& existing : inbound_spool_relay_recipients_)
        if (algorithm::to_lower(existing) == folded) return true;
    if (context_.recipient_addresses.size() >= repository::inbound_spool_max_recipients) return false;
    inbound_spool_relay_recipients_.push_back(address);
    context_.recipient_addresses.push_back(std::move(address));
    return true;
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::pin_inbound_spool_recipient(
    std::string address, std::function<void(repository::InboundSpoolLookup)> complete) {
    using Lookup = repository::InboundSpoolLookup;
    auto self = std::static_pointer_cast<SmtpsSession>(this->shared_from_this());
    auto server = get_server();
    auto db = server->m_shardRouter->get_db_pool(0);
    auto executor = this->get_connection().executor();
    const auto local_domains = server->typed_config_snapshot()->all_local_domains();
    auto notify = std::make_shared<std::function<void(Lookup)>>(std::move(complete));
    try {
        server->m_workerThreadPool->post([self, db = std::move(db), executor, local_domains,
                                          address = std::move(address), notify] {
            repository::InboundSpoolRecipients result;
            try {
                if (db) result = repository::resolve_inbound_spool_recipients(*db, address, local_domains);
            } catch (...) {} // An exception is not an unknown user.
            executor->post([self, result = std::move(result), notify]() mutable {
                if (self->is_closed()) return;
                if (result.status == Lookup::found) {
                    auto next = self->inbound_spool_targets_;
                    const auto previous_count = next.size();
                    for (auto& target : result.targets) {
                        const auto existing = std::find_if(next.begin(), next.end(), [&](const auto& pin) {
                            return pin.address == target.address || pin.mailbox_id == target.mailbox_id;
                        });
                        if (existing == next.end()) next.push_back(std::move(target));
                        else if (existing->address != target.address || existing->user_id != target.user_id ||
                                 existing->mailbox_id != target.mailbox_id || existing->uidvalidity != target.uidvalidity) {
                            (*notify)(Lookup::unavailable);
                            return;
                        }
                    }
                    if (next.size() + self->inbound_spool_relay_recipients_.size() > repository::inbound_spool_max_recipients) {
                        (*notify)(Lookup::too_many);
                        return;
                    }
                    for (size_t i = previous_count; i < next.size(); ++i)
                        self->context_.recipient_addresses.push_back(next[i].address);
                    self->inbound_spool_targets_ = std::move(next);
                }
                (*notify)(result.status);
            });
        });
    } catch (...) { (*notify)(Lookup::unavailable); }
}

template <typename ConnectionType>
bool SmtpsSession<ConnectionType>::inbound_spool_allows_data() const {
    if (!inbound_spool_) return true;
    const auto recipients = inbound_spool_targets_.size() + inbound_spool_relay_recipients_.size();
    return inbound_spool_writer_ && recipients && recipients == context_.recipient_addresses.size() &&
        context_.is_authenticated == (inbound_spool_role_ == SmtpSpoolRole::authenticated_submission) &&
        inbound_spool_->can_admit();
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

    body_storage_shard_ = inbound_spool_ ? 0 : static_cast<std::size_t>(context_.shard_index);
    body_provider_ = inbound_spool_ ? inbound_spool_writer_ : get_server()->m_shardRouter->get_storage(body_storage_shard_);
    const auto cfg = get_server()->typed_config_snapshot();
    // The open key belongs to the writer; mail_->body_path stays empty until commit.
    body_writer_ = storage::MailBodyWriter::open_smtp(body_provider_, mail_->id, cfg->storage.local.mail_path);
    if (body_writer_->failed()) handle_write_failure();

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
void SmtpsSession<ConnectionType>::async_submit_mail(
    InboundAckMode ack_mode, std::chrono::milliseconds timeout, SubmitComplete complete) {
    using Outcome = SmtpSubmissionOutcome;
    if (submitting_mail_id_) throw std::logic_error("SMTP submission is already in progress");
    if (this->is_closed()) {
        discard_current_mail(); // Verification can complete after the connection closes.
        return;
    }
    if (!mail_ || mail_->body_path.empty()) {
        complete({Outcome::refused, mail_ ? mail_->id : 0, "no committed mail body"});
        return;
    }
    finalize_submission_metadata();
    const auto mail_id = mail_->id;
    submitting_mail_id_ = mail_id;
    auto finish = [self = std::static_pointer_cast<SmtpsSession>(this->shared_from_this()),
                   mail_id, complete = std::move(complete)](Outcome outcome, std::string error = {},
                                                            std::shared_ptr<std::atomic<bool>> cancel = {}) {
        if (self->submitting_mail_id_ != mail_id) return;
        if (outcome == Outcome::refused) self->discard_current_mail();
        else self->submitting_mail_id_ = 0;
        if (self->is_closed()) return;
        if (cancel) cancel->store(true, std::memory_order_release);
        complete({outcome, mail_id, std::move(error)});
    };
    if ((ack_mode == InboundAckMode::AFTER_DURABLE_SPOOL) != static_cast<bool>(inbound_spool_)) {
        finish(Outcome::refused, "SMTP ACK policy does not match the session spool");
        return;
    }
    if (inbound_spool_) {
        if (std::exchange(inbound_spool_slot_, false)) inbound_spool_budget_->release();
        if (!inbound_spool_allows_data() || mail_->save_sent_copy) {
            finish(Outcome::refused, "inbound spool cannot admit this transaction");
            return;
        }
        auto executor = this->get_connection().executor();
        auto timer = executor->make_timer();
        auto notified = std::make_shared<bool>(false); // Only touched on the session executor.
        auto notify = [finish, timer, notified](Outcome outcome, std::string error = {}) {
            if (std::exchange(*notified, true)) return;
            try { timer->cancel(); } catch (...) {}
            finish(outcome, std::move(error));
        };
        // Transfer before a callback can arrive. Only an explicit false return
        // proves no stage record took ownership; a timeout/exception does not.
        using repository::InboundSpoolPublication;
        const auto publication = inbound_spool_role_ == SmtpSpoolRole::trusted_relay ? InboundSpoolPublication::relay :
            inbound_spool_role_ == SmtpSpoolRole::authenticated_submission ? InboundSpoolPublication::submission : InboundSpoolPublication::local;
        const auto cfg = get_server()->typed_config_snapshot();
        const persist_storage::InboundSpoolEnvelope envelope{
            publication, inbound_spool_targets_, inbound_spool_relay_recipients_, cfg->outbound_max_attempts};
        auto message = std::shared_ptr<mail>(get_mail_ptr());
        try {
            if (!inbound_spool_->try_stage_envelope(message, envelope, [executor, notify](bool durable) {
                    executor->post([notify, durable] {
                        if (durable) notify(Outcome::journaled);
                        else notify(Outcome::unknown, "inbound spool append not confirmed");
                    });
                })) {
                cleanup_mail_files(message.get());
                notify(Outcome::refused, "inbound spool admission rejected");
                return;
            }
            timer->expires_after(timeout);
            timer->async_wait([notify](const std::error_code& error) {
                if (!error) notify(Outcome::unknown, "inbound spool acknowledgement timed out");
            });
        } catch (...) {
            notify(Outcome::unknown, "inbound spool acknowledgement not confirmed");
        }
        return;
    }
    if (inbound_ack_requires_queue(ack_mode) && !persistent_queue_) {
        finish(Outcome::refused, "SMTP ACK policy requires an ordinary persistence queue");
        return;
    }
    if (ack_mode == InboundAckMode::AFTER_MEMORY_ENQUEUE && body_requires_confirmed_publication_) {
        finish(Outcome::refused, "mail body requires database publication before acknowledgement");
        return;
    }
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    if (durable_spool_) {
        if (inbound_ack_requires_queue(ack_mode)) {
            finish(Outcome::refused, "explicit SMTP ACK policies are not available with the experimental spool");
            return;
        }
        if (!async_submit_durable_spool(timeout, [finish](auto result) {
                using Completion = persist_storage::SmtpSpoolCompletion;
                if (result == Completion::durable) finish(Outcome::journaled);
                else if (result == Completion::unknown) finish(Outcome::unknown, "durable spool result unknown");
                else finish(Outcome::failed, "durable spool append rejected");
            })) finish(Outcome::refused, "durable spool admission rejected");
        return;
    }
#endif
    if (!persistent_queue_) {
        if (body_requires_confirmed_publication_) {
            finish(Outcome::refused, "mail body requires a persistence queue");
            return;
        }
        transfer_mail_ownership_to_outbound();
        finish(Outcome::without_database);
        return;
    }

    auto result = persistent_queue_->submit_owned_mail(get_mail_ptr(), body_storage_shard_, pipeline_trace_,
        ack_mode == InboundAckMode::AFTER_DB_PUBLISH);
    if (!result.accepted) {
        mail_ = std::move(result.rejected_mail);
        finish(Outcome::refused, std::move(result.error));
        return;
    }
    LOG_SESSION_INFO("Submitted mail {} to persistent queue", mail_id);
    if (!body_requires_confirmed_publication_ && inbound_ack_on_enqueue(ack_mode)) {
        finish(Outcome::queued);
        return;
    }
    result.ticket.async_wait(this->get_connection().executor(), timeout,
        [ack_mode, finish = std::move(finish), cancel = result.ticket.cancel_requested](persist_storage::PersistResult persisted) {
            using Publication = persist_storage::PublishConfirmation;
            if (persisted.timed_out) finish(Outcome::timed_out, std::move(persisted.error), cancel);
            else if (persisted.publication == Publication::unknown) finish(Outcome::unknown, std::move(persisted.error));
            else if (persisted.status == persist_storage::PersistStatus::SUCCESS) {
                if (persisted.publication == Publication::confirmed) finish(Outcome::published);
                else if (ack_mode == InboundAckMode::AFTER_DB_PUBLISH)
                    finish(Outcome::failed, "database publication was not confirmed");
                else finish(Outcome::without_database);
            } else finish(Outcome::failed, std::move(persisted.error));
        });
}

#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
template <typename ConnectionType>
bool SmtpsSession<ConnectionType>::async_submit_durable_spool(
    std::chrono::milliseconds timeout, persist_storage::SmtpDurableSpool::Complete complete) {
    using persist_storage::SmtpSpoolCompletion;
    const auto* message = this->get_mail();
    if (!durable_spool_ || !message) return false;
    if (context_.is_authenticated || body_storage_shard_ != 0 || message->to.size() != 1 ||
        message->ids.size() != 1 || !durable_spool_->accepts_recipient(message->to.front()) ||
        message->save_sent_copy || !message->source_message_id.empty() || !message->attachments.empty())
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
    const auto local_domains = get_server()->typed_config_snapshot()->all_local_domains();

    const auto owned = this->get_mail_ptr(); // 转移所有权；域外任务持有拷贝
    if (!owned) return;
    const std::uint64_t mail_id = owned->id;
    size_t handed = 0;
    for (const auto& recipient : owned->to) {
        const auto at = recipient.rfind('@');
        if (at == std::string::npos || at + 1 >= recipient.size()) continue;
        auto domain = recipient.substr(at + 1);
        for (auto& c : domain) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
        bool local = domain.empty();
        for (const auto& d : local_domains) if (d == domain) { local = true; break; }
        if (local) continue;
        auto task = std::make_unique<outbound::MailDeliveryTask>();
        task->mail_id = mail_id;
        task->sender = owned->from;
        task->recipient = recipient;
        task->mail_ptr = std::make_shared<mail>(*owned);
        task->body_storage = body_provider_;
        outbound->submit(std::move(task));
        ++handed;
    }
    if (handed > 0)
        LOG_SESSION_INFO("Mail {} handed to direct outbound relay: {} external recipient(s)",
                         mail_id, handed);
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::discard_current_mail() {
    // An admitted submission no longer has a mail_ for the session to remove.
    if (mail_) cleanup_mail_files(mail_.get());
    reset_mail_state();
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::cleanup_mail_files(mail* mail_ptr) {
    if (!mail_ptr) {
        return;
    }

    // Only an unadmitted, committed body has a locator here. Partial writes
    // are still owned by the stream; its abort handles them on reset.
    if (!mail_ptr->body_path.empty()) {
        if (!storage::can_use_mail_body_provider(body_provider_.get(), mail_ptr->body_path, mail_ptr->id)) {
            LOG_SESSION_WARN("Cannot clean up mail_id={} without its routed storage source", mail_ptr->id);
        } else if (body_provider_) {
            storage::IoError error;
            if (body_provider_->remove_object(mail_ptr->body_path, error)) {
                LOG_SESSION_INFO("Cleaned up mail body: {}", mail_ptr->body_path);
            } else {
                LOG_SESSION_WARN("Failed to clean up mail body: {}, error={}", mail_ptr->body_path, error.message);
            }
        } else if (body_requires_provider_) {
            LOG_SESSION_WARN("Cannot clean up mail_id={} without its storage provider", mail_ptr->id);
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
    body_provider_.reset();
    if (std::exchange(inbound_spool_slot_, false)) inbound_spool_budget_->release();
    body_storage_shard_ = 0;
    body_requires_provider_ = body_requires_confirmed_publication_ = body_skip_unneeded_read_ = false;
    pipeline_trace_.reset();
    body_line_folder_.reset();
    submitting_mail_id_ = 0;

    // 只清本封状态；监听器、认证身份、EHLO 和认证分片随连接保留。
    auto& c = context_;
    c.sender_address.clear();
    c.recipient_addresses.clear();
    inbound_spool_targets_.clear();
    inbound_spool_relay_recipients_.clear();
    c.mail_data.clear();
    c.header_buffer.clear();
    c.header_parsed = false;
    c.parsed_subject.clear();
    c.source_message_id.clear();
    c.text_body_buffer.clear();
    c.line_buffer.clear();
    c.text_body_size = c.buffered_body_size = 0;
    c.body_limit_exceeded = false;
    c.abort_reason.clear();
    c.streaming_enabled = c.multipart = c.has_attachment = false;
    c.boundary.clear();
    c.current_part_headers.clear();
    c.in_part_header = c.current_part_is_attachment = false;
    c.current_part_encoding.clear();
    c.current_part_mime.clear();
    c.current_attachment_filename.clear();
    c.current_attachment_path.clear();
    c.base64_remainder.clear();
    c.current_attachment_size = 0;
    c.streamed_attachments.clear();
    c.verification_run = c.spf_checked = false;
    c.auth_results_header.clear();
    c.spf_result.clear();
    c.spf_reason.clear();
    c.dkim_result.clear();
    c.dmarc_result.clear();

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

namespace {

inline std::string_view smtp_line_content(std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.remove_suffix(1);
    return line;
}

inline std::string smtp_command_word(std::string_view line) {
    const auto start = line.find_first_not_of(" \t\r\n\v\f");
    if (start == std::string_view::npos) return {};
    const auto end = line.find_first_of(" \t\r\n\v\f", start);
    std::string word(line.substr(start, end - start));
    std::transform(word.begin(), word.end(), word.begin(), [](unsigned char c) { return std::toupper(c); });
    return word;
}

} // namespace

template <typename ConnectionType>
bool SmtpsSession<ConnectionType>::awaiting_auth_response() const {
    const auto st = static_cast<SmtpsState>(state_.load(std::memory_order_acquire));
    return st == SmtpsState::WAIT_AUTH_USERNAME || st == SmtpsState::WAIT_AUTH_PASSWORD ||
           (st == SmtpsState::WAIT_AUTH && context_.plain_auth_expected);
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::trace_append_inbound(const std::string& data) {
    using Base = pr::SessionBase<ConnectionType>;
    if (awaiting_auth_response()) {
        Base::trace_append_inbound("<AUTH response redacted>\r\n");
    } else if (static_cast<SmtpsState>(state_.load(std::memory_order_acquire)) == SmtpsState::IN_MESSAGE) {
        // DATA 的最后一块还可能夹带终止符之后的流水线命令。
        Base::trace_append_inbound("<DATA chunk omitted: " + std::to_string(data.size()) + " bytes>\r\n");
    } else {
        const auto word = smtp_command_word(data);
        if (word == "AUTH") {
            Base::trace_append_inbound("AUTH <credentials redacted>\r\n");
        } else if (word == "EHLO" || word == "HELO" || word == "MAIL" || word == "RCPT" ||
                   word == "DATA" || word == "QUIT" || word == "STARTTLS" || word == "RSET") {
            Base::trace_append_inbound(word + "\r\n");
        } else if (!word.empty()) {
            Base::trace_append_inbound("<unrecognized command redacted>\r\n");
        }
    }
}

template <typename ConnectionType>
void SmtpsSession<ConnectionType>::parse_smtp_command(const std::string& data) {
    const auto st = static_cast<SmtpsState>(state_.load(std::memory_order_acquire));
    if (st != SmtpsState::IN_MESSAGE && awaiting_auth_response()) {
        // AUTH 续行只剥去行结束符；空续行和带空格的 Base64 交给 AUTH handler 拒绝。
        ignore_current_command_ = false;
        next_event_ = SmtpsEvent::AUTH;
        last_command_args_ = smtp_line_content(data);
        LOG_SESSION_DEBUG("SMTP AUTH response received");
        return;
    }

    const auto trimmed = algorithm::trim(data);
    if (st == SmtpsState::IN_MESSAGE) {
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
            algorithm::finish_message_data(context_);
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
    if (trimmed.empty()) {
        next_event_ = SmtpsEvent::EMPTY;
        last_command_args_.clear();
        return;
    }

    std::string command = smtp_command_word(trimmed);
    const auto sep = trimmed.find_first_of(" \t");
    last_command_args_ = sep == std::string::npos ? std::string{} : trimmed.substr(sep + 1);
    if (command == "MAIL" || command == "RCPT") {
        std::string prefix = trimmed.substr(0, 9);
        std::transform(prefix.begin(), prefix.end(), prefix.begin(), [](unsigned char c) { return std::toupper(c); });
        if (prefix.compare(0, 9, "MAIL FROM") == 0) command = "MAIL FROM";
        if (prefix.compare(0, 7, "RCPT TO") == 0) command = "RCPT TO";
    }

    if (command == "EHLO" || command == "HELO") {
        next_event_ = SmtpsEvent::EHLO;
    } else if (command == "AUTH") {
        const auto line = smtp_line_content(data);
        const auto start = line.find_first_not_of(" \t\v\f");
        const auto delim = line.find_first_of(" \t", start);
        last_command_args_ = delim == std::string_view::npos ? std::string_view{} : line.substr(delim + 1);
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
    } else if (command == "RSET") {
        next_event_ = SmtpsEvent::RSET;
    } else {
        next_event_ = SmtpsEvent::ERROR;
        last_command_args_.clear();
    }

    if (fsm_) {
        LOG_SESSION_DEBUG("next_event_: {}", fsm_->get_event_name(next_event_));
    }
}

} // namespace mail_system
