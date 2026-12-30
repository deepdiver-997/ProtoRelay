#include "mail_system/back/persist_storage/persistent_queue.h"
#include "framework/metrics_server.h"
#include "framework/storage/io_error.h"
#include "mail_system/back/diagnostics/smtp_pipeline_trace.h"
#include "mail_system/back/mailServer/outbound/mx_routing_utils.h"
#include "mail_system/back/mailServer/outbound_server.h"
#include "mail_system/back/repository/persistence_repository.h"
#include "mail_system/back/router/i_shard_router.h"
#include "mail_system/back/storage/routed_mail_body_provider.h"
#include "framework/thread_pool/thread_pool_base.h"
#include "mail_system/back/common/logger.h"
#include <boost/lockfree/queue.hpp>
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <optional>
#ifdef __APPLE__
#include <mach/mach.h>
#endif
#ifdef __linux__
#include <sys/sysinfo.h>
#endif

namespace mail_system {
namespace persist_storage {

using diagnostics::SmtpStage;

// Keep admission capacity and immediate failure identical while hiding Boost.
struct PersistentQueue::QueueItem {
    std::unique_ptr<mail> mail_data;
    PersistSubmissionTicket ticket;
    std::optional<size_t> storage_shard;
    std::shared_ptr<diagnostics::SmtpPipelineTrace> trace;
    bool require_confirmed_commit;
};
struct PersistentQueue::TaskQueue {
    boost::lockfree::queue<QueueItem*, boost::lockfree::capacity<16384>> entries;
    bool push(QueueItem* item) { return entries.push(item); }
    bool pop(QueueItem*& item) { return entries.pop(item); }
};
namespace {
struct InlineFinalizeGate {
    const std::thread::id caller = std::this_thread::get_id();
    // Only the initiating thread can store a result while the call is open.
    std::atomic<bool> open{true};
    std::optional<repository::PersistenceResult> result;
};

bool is_simple_local_mail(const mail& m, const std::vector<std::string>& domains, router::IShardRouter* router) {
    if (!router || router->shard_count() != 1 || !m.id || m.to.size() != 1 || m.ids.size() != 1 || !m.ids.front() ||
        m.body_path.empty() || storage::is_versioned_mail_body_key(m.body_path) ||
        m.body_path.find("://") != std::string::npos || m.body_path.rfind("/dev/null/", 0) == 0 ||
        !m.source_message_id.empty() || m.save_sent_copy || !m.attachments.empty() || domains.empty()) return false;
    const auto& address = m.to.front();
    const auto at = address.find('@');
    if (at == std::string::npos || at == 0 || address.find('@', at + 1) != std::string::npos) return false;
    std::string rcpt_domain;
    for (auto it = address.begin() + at + 1; it != address.end(); ++it)
        rcpt_domain.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*it))));
    bool local = false;
    for (const auto& d : domains) {
        if (std::equal(rcpt_domain.begin(), rcpt_domain.end(), d.begin(), d.end(),
                       [](unsigned char a, unsigned char b) { return a == std::tolower(b); })) { local = true; break; }
    }
    if (!local) return false;
    return router->route(address) == 0;
}

void log_db_failure(const char* scope, std::uint64_t mail_id, int shard,
                    const repository::PersistenceDbFailure& failure) {
    const auto& error = failure.error;
    LOG_PERSISTENT_QUEUE_WARN("Persistence DB failure scope={} mail_id={} shard={} stage={} backend={} errno={} sqlstate={}",
                              scope, mail_id, shard, failure.stage,
                              error.backend == pr::DBErrorBackend::mysql ? "mysql" : "unknown",
                              error.native_code, error.sqlstate.empty() ? "-" : error.sqlstate);
}

std::optional<std::uint64_t> query_available_memory_bytes() {
#ifdef __APPLE__
    mach_port_t host_port = mach_host_self();
    vm_statistics64_data_t vm_stats{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(host_port, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm_stats), &count) != KERN_SUCCESS) {
        return std::nullopt;
    }

    const auto page_size = static_cast<std::uint64_t>(vm_kernel_page_size);
    return static_cast<std::uint64_t>(vm_stats.free_count + vm_stats.inactive_count) * page_size;
#elif defined(__linux__)
    struct sysinfo info {};
    if (sysinfo(&info) != 0) {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(info.freeram) * static_cast<std::uint64_t>(info.mem_unit);
#else
    return std::nullopt;
#endif
}

} // namespace

PersistentQueue::PersistentQueue(
    std::shared_ptr<router::IShardRouter> shard_router,
    std::shared_ptr<pr::ThreadPoolBase> worker_pool,
    std::shared_ptr<repository::IPersistenceRepository> persistence_repository,
    bool inline_local_finalizer
) : m_shardRouter(std::move(shard_router)),
    worker_pool_(std::move(worker_pool)),
    inline_local_finalizer_(inline_local_finalizer && !persistence_repository),
    repository_(persistence_repository ? std::move(persistence_repository) : repository::make_sql_persistence_repository(m_shardRouter)),
    task_queue_(std::make_unique<TaskQueue>()),
    shutdown_(false) {
    // 启动工作线程
    worker_thread_ = std::thread(&PersistentQueue::worker_loop, this);
    LOG_PERSISTENT_QUEUE_INFO("PersistentQueue initialized and worker thread started");
}

int PersistentQueue::shard_from_mail(const mail* m) const {
    if (!m_shardRouter || !m) return 0;
    const std::string& key = !m->from.empty() ? m->from :
                             (!m->to.empty() ? m->to.front() : "");
    if (key.empty()) return 0;
    int shard = m_shardRouter->route(key);
    return shard >= 0 ? shard : 0;
}

PersistentQueue::~PersistentQueue() {
    shutdown();
    if (worker_thread_.joinable()) worker_thread_.join();
    std::unique_lock<std::mutex> lock(submission_mutex_);
    drained_.wait(lock, [this] { return inflight_mail_count_.load() == 0; });
}

SubmitOwnedMailResult PersistentQueue::submit_owned_mail(std::unique_ptr<mail> mail_data,
                                                       std::optional<size_t> storage_shard,
                                                       std::shared_ptr<diagnostics::SmtpPipelineTrace> trace,
                                                       bool require_confirmed_commit) {
    SubmitOwnedMailResult result;
    result.rejected_mail = std::move(mail_data);
    if (!result.rejected_mail) {
        result.error = "mail is null";
        LOG_PERSISTENT_QUEUE_ERROR("Cannot submit null mail"); return result;
    }
    {
        std::lock_guard<std::mutex> lock(submission_mutex_);
        if (is_shutdown()) result.error = "persistent queue is shutdown";
        else if (result.rejected_mail->persist_status != PersistStatus::PENDING)
            result.error = "mail is not pending";
        else if (storage::is_pending_local_segment_key(result.rejected_mail->body_path))
            result.error = "local segment locator is not committed";
        else if (storage::is_local_segment_key(result.rejected_mail->body_path) &&
                 outbound::has_external_recipient(*result.rejected_mail, local_domains_))
            result.error = "experimental local segments only support local recipients";
        else if (!storage_shard && storage::is_versioned_mail_body_key(result.rejected_mail->body_path))
            result.error = "missing versioned mail body storage shard";
        else if (storage::is_routed_mail_body_key(result.rejected_mail->body_path)) {
            const auto provider = m_shardRouter ? m_shardRouter->get_storage(*storage_shard) : nullptr;
            if (!storage::can_use_mail_body_provider(provider.get(), result.rejected_mail->body_path,
                                                     result.rejected_mail->id))
                result.error = "invalid routed mail body source";
            else if (outbound::has_external_recipient(*result.rejected_mail, local_domains_))
                result.error = "experimental routed mail bodies only support local recipients";
        }
        if (result.error.empty()) should_reject_submission(*result.rejected_mail, result.error);
        if (!result.error.empty()) {
            LOG_PERSISTENT_QUEUE_WARN("Rejected mail_id={} reason={}", result.rejected_mail->id, result.error);
            return result;
        }
        result.ticket.mail_id = result.rejected_mail->id;
        result.ticket.status = result.rejected_mail->persist_status;
        auto item = std::make_unique<QueueItem>(QueueItem{std::move(result.rejected_mail), result.ticket, storage_shard,
                                                         std::move(trace), require_confirmed_commit});
        // 先预占计数再发布给消费者；满队列直接背压，不自旋等待消费者。
        queued_task_count_.fetch_add(1);
        inflight_mail_count_.fetch_add(1);
        if (item->trace) item->trace->mark(SmtpStage::enqueued);
        if (!task_queue_->push(item.get())) {
            queued_task_count_.fetch_sub(1); inflight_mail_count_.fetch_sub(1);
            result.rejected_mail = std::move(item->mail_data);
            result.error = "persistent queue is full";
            LOG_PERSISTENT_QUEUE_WARN("Rejected mail_id={} reason={}", result.ticket.mail_id, result.error);
            result.ticket = {};
            return result;
        }
        item.release();
    }
    push_queue_metrics();
    available_.notify_one();
    result.accepted = true;
    LOG_PERSISTENT_QUEUE_INFO("Mail admitted mail_id={} queued={} inflight={}",
        result.ticket.mail_id, queue_size(), inflight_count());
    return result;
}

bool PersistentQueue::submit_mails(std::vector<mail*>& mail_list) {
    LOG_PERSISTENT_QUEUE_WARN("submit_mails(raw pointers) is deprecated and disabled for ownership safety");
    return false;
}

void PersistentQueue::delete_task(const mail& mail_data) {
    // Versioned bodies are cleaned by their provider; an ID-only erase cannot
    // tell whether that ID belongs to a committed row from an older attempt.
    if (storage::is_versioned_mail_body_key(mail_data.body_path)) return;
    // 调用线程快照分片与 id：投递后的工作阶段只持有仓库句柄和普通值，
    // 不解引用调用方（session）的 mail，消除 mail 先释放、任务后执行的竞态。
    const int shard = shard_from_mail(&mail_data);
    const auto mail_id = mail_data.id;
    std::shared_ptr<repository::IPersistenceRepository> persistence_repository;
    { std::lock_guard<std::mutex> lock(submission_mutex_); persistence_repository = repository_; }
    auto erase_metadata = [persistence_repository, shard, mail_id]() {
        try {
            const auto result = persistence_repository->erase_metadata({shard, {mail_id}, false});
            if (!result.ok) LOG_PERSISTENT_QUEUE_WARN("Metadata delete failed mail_id={}: {}", mail_id, result.error);
        } catch (const std::exception& error) {
            LOG_PERSISTENT_QUEUE_ERROR("Metadata delete exception mail_id={}: {}", mail_id, error.what());
        }
    };
    try {
        if (!worker_pool_) throw std::runtime_error("Persistence Worker is unavailable");
        worker_pool_->post(std::move(erase_metadata));
    } catch (const std::exception& error) {
        LOG_PERSISTENT_QUEUE_WARN("Deferred metadata delete not scheduled mail_id={}: {}", mail_id, error.what());
    }
}

void PersistentQueue::delete_multi_tasks(std::vector<mail*>& mail_list) {
    if (mail_list.empty()) return;
    repository::PersistenceEraseRequest request;
    request.shard = shard_from_mail(mail_list.front());
    for (const auto* message : mail_list)
        if (message && !storage::is_versioned_mail_body_key(message->body_path)) request.mail_ids.push_back(message->id);
    if (request.mail_ids.empty()) return;
    std::shared_ptr<repository::IPersistenceRepository> persistence_repository;
    { std::lock_guard<std::mutex> lock(submission_mutex_); persistence_repository = repository_; }
    try {
        const auto result = persistence_repository->erase_metadata(request);
        if (!result.ok) LOG_PERSISTENT_QUEUE_WARN("Batch metadata delete failed: {}", result.error);
    } catch (const std::exception& error) { LOG_PERSISTENT_QUEUE_ERROR("Batch metadata delete exception: {}", error.what()); }
}

size_t PersistentQueue::queue_size() const {
    return queued_task_count_.load(std::memory_order_relaxed);
}

void PersistentQueue::set_outbound_server(std::shared_ptr<mail_system::outbound::OutboundServer> server) {
    std::lock_guard<std::mutex> lock(submission_mutex_);
    outbound_server_ = std::move(server);
}

void PersistentQueue::set_local_domains(std::vector<std::string> local_domains) {
    std::lock_guard<std::mutex> lock(submission_mutex_);
    if (!local_domains.empty()) {
        local_domains_ = std::move(local_domains);
    }
}

void PersistentQueue::set_pressure_config(PersistentQueuePressureConfig config) {
    std::lock_guard<std::mutex> lock(submission_mutex_);
    pressure_config_ = config;
}

void PersistentQueue::set_max_attempts(size_t max_attempts) {
    std::lock_guard<std::mutex> lock(submission_mutex_);
    max_attempts_ = max_attempts;
}

void PersistentQueue::set_batch_pop_size(size_t batch_size) {
    batch_pop_size_.store(batch_size);
}
void PersistentQueue::set_persistence_repository(std::shared_ptr<repository::IPersistenceRepository> persistence_repository) {
    if (!persistence_repository) throw std::invalid_argument("Persistence repository is required");
    std::lock_guard<std::mutex> lock(submission_mutex_);
    inline_local_finalizer_ = false;
    repository_ = std::move(persistence_repository);
}

void PersistentQueue::shutdown() {
    { std::lock_guard<std::mutex> lock(submission_mutex_); shutdown_.store(true, std::memory_order_release); }
    available_.notify_all();
}

void PersistentQueue::finish_task() {
    std::lock_guard<std::mutex> lock(submission_mutex_);
    inflight_mail_count_.fetch_sub(1);
    push_queue_metrics();
    // 析构等待者拿到锁之后，本函数不再访问 queue 的成员。
    drained_.notify_all();
}

bool PersistentQueue::process_task() {
    QueueItem* raw = nullptr;
    std::shared_ptr<repository::IPersistenceRepository> persistence_repository;
    std::shared_ptr<outbound::OutboundServer> outbound_snapshot;
    repository::PersistenceOptions options;
    bool allow_inline = false;
    {
        std::unique_lock<std::mutex> lock(submission_mutex_);
        available_.wait(lock, [this] { return is_shutdown() || queued_task_count_.load() > 0; });
        if (!task_queue_->pop(raw)) return false;
        if (raw->trace) raw->trace->mark(SmtpStage::dequeued);
        queued_task_count_.fetch_sub(1);
        persistence_repository = repository_; outbound_snapshot = outbound_server_;
        options.local_domains = local_domains_; options.max_attempts = max_attempts_;
        options.require_confirmed_commit = raw->require_confirmed_commit;
        allow_inline = inline_local_finalizer_ && !outbound_snapshot;
    }
    std::unique_ptr<QueueItem> item(raw);
    auto ticket = item->ticket;
    auto message = std::shared_ptr<mail>(std::move(item->mail_data));
    const bool versioned = message && storage::is_versioned_mail_body_key(message->body_path);
    const size_t storage_shard = item->storage_shard.value_or(0);
    push_queue_metrics();
    auto once = std::make_shared<std::atomic<bool>>(false);
    auto finish = [this, ticket, message, once, trace = item->trace](
        PersistStatus status, std::string error = {}, PublishConfirmation publication = PublishConfirmation::none) {
        if (once->exchange(true)) return;
        if (trace) trace->mark(SmtpStage::ticket_done);
        try { ticket.complete(status, std::move(error), message && message->deduplicated_inbound, publication); }
        catch (...) { LOG_PERSISTENT_QUEUE_ERROR("Cannot notify persistence observer mail_id={}", ticket.mail_id); }
        finish_task(); // No further queue access: its destructor may now proceed.
    };
    auto remove_files = [this, message, storage_shard] {
        try { if (message) cleanup_mail_files(*message, storage_shard); }
        catch (...) { LOG_PERSISTENT_QUEUE_WARN("File cleanup exception mail_id={}", message ? message->id : 0); }
    };
    if (!message || is_shutdown()) {
        remove_files(); finish(PersistStatus::CANCELLED, "queue shutdown before persistence started"); return true;
    }
    const repository::PersistenceRequest request{message, std::move(options), [this, ticket] {
        return ticket.is_cancel_requested() || is_shutdown();
    }, std::move(item->trace), item->storage_shard};
    auto received = std::make_shared<std::atomic<bool>>(false);
        auto publish_result = [this, request, message, persistence_repository, outbound_snapshot, finish, remove_files,
                           versioned](repository::PersistenceResult result, bool inline_local) {
        if (versioned && result.disposition == repository::PersistenceDisposition::file_only) {
            result.disposition = repository::PersistenceDisposition::failed;
            result.error = "Versioned mail body persistence requires a database";
        }
        const bool success = result.success();
        const bool duplicate = result.disposition == repository::PersistenceDisposition::deduplicated;
        const bool uncertain = result.transaction == repository::PersistenceTransaction::commit_uncertain ||
                               result.transaction == repository::PersistenceTransaction::rollback_failed;
        const bool preserve = (versioned || result.batch_publication || request.options.require_confirmed_commit) && uncertain;
        auto publication = PublishConfirmation::none;
        if (!success && uncertain) publication = PublishConfirmation::unknown;
        else if (success && result.disposition != repository::PersistenceDisposition::file_only)
            publication = PublishConfirmation::confirmed;
        message->deduplicated_inbound = duplicate;
        if (!success && result.db_failure)
            log_db_failure("primary", message->id, result.source_shard, *result.db_failure);
        if (!success && preserve) {
            // No deferred or fallback cleanup when DB references may survive.
            LOG_PERSISTENT_QUEUE_WARN("Retaining mail_id={} after unconfirmed transaction: {}",
                                      message->id, result.error);
            finish(PersistStatus::FAILED, std::move(result.error), publication);
            return;
        }
        try {
            auto finalize = [this, request, message, persistence_repository, outbound_snapshot, result = std::move(result),
                             finish, remove_files, versioned, inline_local, publication]() mutable {
                if (request.trace) request.trace->mark_finalizer(inline_local);
                if (!result.success()) {
                    // The transaction was never started or rolled back; an ID-only
                    // DELETE could target an older row, not this exclusive key.
                    if (!versioned && !result.batch_publication)
                        cleanup_failed_metadata(*message, result.source_shard, persistence_repository);
                    remove_files();
                    finish(PersistStatus::FAILED, std::move(result.error), publication);
                    return;
                }
                // Post-commit failures cannot trigger failed-mail cleanup, revoke a
                // successful ticket, or delete files retained by committed rows.
                try {
                    if (result.disposition == repository::PersistenceDisposition::deduplicated) remove_files();
                    else if (result.disposition == repository::PersistenceDisposition::committed) {
                        try {
                            for (const auto& copy : persistence_repository->persist_recipient_copies(request, result.source_shard)) {
                                if (copy.ok) continue;
                                if (copy.db_failure) log_db_failure("recipient_copy", message->id, copy.shard, *copy.db_failure);
                                else LOG_PERSISTENT_QUEUE_WARN("Recipient copy failed mail_id={} recipient={}: {}", message->id, copy.recipient, copy.error);
                            }
                        } catch (...) { LOG_PERSISTENT_QUEUE_WARN("Post-commit recipient copies failed mail_id={}", message->id); }
                        // A committed row is not a lease: only the poller may dispatch it.
                        if (outbound_snapshot && outbound::has_external_recipient(*message, request.options.local_domains))
                            outbound_snapshot->notify_outbox_ready();
                    }
                } catch (...) { LOG_PERSISTENT_QUEUE_WARN("Post-commit handoff failed mail_id={}", message->id); }
                finish(PersistStatus::SUCCESS, {}, publication);
            };
            if (inline_local) {
                finalize(); // Only after the stock inline repository has unwound.
            } else {
                // Do not run cleanup/recipient work on the repository callback stack.
                worker_pool_->post(std::move(finalize));
            }
        } catch (...) {
            if (!success || duplicate) remove_files();
            finish(success ? PersistStatus::SUCCESS : PersistStatus::FAILED,
                   success ? "" : "Cannot schedule persistence cleanup", publication);
        }
    };
    try {
        if (!worker_pool_) throw std::runtime_error("Persistence Worker is unavailable");
        worker_pool_->post([this, ticket, request, message, persistence_repository, publish_result,
                            finish, remove_files, received, versioned, allow_inline]() {
            if (request.trace) request.trace->mark(SmtpStage::worker_start);
            if (ticket.is_cancel_requested() || is_shutdown()) {
                remove_files(); finish(PersistStatus::CANCELLED, "cancelled before persistence started"); return;
            }
            message->persist_status = PersistStatus::PROCESSING;
            std::shared_ptr<InlineFinalizeGate> gate;
            if (allow_inline) {
                try {
                    if (is_simple_local_mail(*message, request.options.local_domains, m_shardRouter.get()))
                        gate = std::make_shared<InlineFinalizeGate>();
                } catch (...) {} // Unproven routing uses the ordinary finalizer.
            }
            auto complete = [gate, trace = request.trace, received, publish_result](repository::PersistenceResult result) {
                if (received->exchange(true)) return;
                if (trace) trace->mark(SmtpStage::db_done);
                if (gate && gate->caller == std::this_thread::get_id() && gate->open &&
                    result.disposition == repository::PersistenceDisposition::committed &&
                    result.transaction == repository::PersistenceTransaction::committed &&
                    !result.batch_publication && result.source_shard == 0 && result.outbox_records.empty()) {
                    gate->result.emplace(std::move(result));
                    return;
                }
                publish_result(std::move(result), false);
            };
            auto on_exception = [&](std::string error) {
                repository::PersistenceResult result;
                result.error = std::move(error);
                if (versioned || request.options.require_confirmed_commit)
                    result.transaction = repository::PersistenceTransaction::commit_uncertain;
                complete(std::move(result));
            };
            try {
                persistence_repository->persist_async(request, complete);
                if (request.trace) request.trace->note_primary_return();
            } catch (const std::exception& error) { on_exception(error.what()); }
              catch (...) { on_exception("Persistence repository exception"); }
            if (gate) {
                gate->open = false;
                // The inline MySQL operation (and its connection lease) is gone.
                // A result already received wins even if the call then threw.
                if (gate->result) publish_result(std::move(*gate->result), true);
            }
        });
    } catch (...) { remove_files(); finish(PersistStatus::FAILED, "Cannot schedule persistence"); }
    return true;
}

void PersistentQueue::worker_loop() {
    while (process_task()) {}
}

void PersistentQueue::cleanup_mail_files(const mail& mail_data, size_t storage_shard) {
    const auto provider = m_shardRouter ? m_shardRouter->get_storage(storage_shard) : nullptr;
    const bool versioned = storage::is_versioned_mail_body_key(mail_data.body_path);
    if ((versioned && !provider) || !storage::can_use_mail_body_provider(provider.get(), mail_data.body_path, mail_data.id)) {
        LOG_PERSISTENT_QUEUE_WARN("Cannot clean up versioned mail_id={} without its storage on shard {}", mail_data.id, storage_shard);
        return;
    }
    auto remove = [&](const std::string& key) {
        if (key.empty()) return;
        if (provider) {
            pr::IoError error;
            if (!provider->remove_object(key, error))
                LOG_PERSISTENT_QUEUE_WARN("Failed to delete mail object: {}, error={}", key, error.message);
        } else if (std::remove(key.c_str()) != 0) {
            LOG_PERSISTENT_QUEUE_WARN("Failed to delete mail file: {}", key);
        }
    };
    remove(mail_data.body_path);
    // The provider owns the manifest and its children. Attachment metadata may
    // contain references that are not owned by this attempt; do not follow them.
    if (!versioned) for (const auto& attachment : mail_data.attachments) remove(attachment.filepath);
}

void PersistentQueue::cleanup_failed_metadata(const mail& mail_data, int shard, const std::shared_ptr<repository::IPersistenceRepository>& persistence_repository) {
    try {
        const auto result = persistence_repository->erase_metadata({shard, {mail_data.id}, !mail_data.attachments.empty()});
        if (!result.ok) LOG_PERSISTENT_QUEUE_WARN("Failed metadata cleanup mail_id={}: {}", mail_data.id, result.error);
    } catch (...) { LOG_PERSISTENT_QUEUE_WARN("Metadata cleanup exception mail_id={}", mail_data.id); }
}

bool PersistentQueue::should_reject_submission(const mail& mail_data, std::string& reason) {
    (void)mail_data;
    if (pressure_config_.max_inflight_mails > 0 &&
        inflight_mail_count_.load(std::memory_order_relaxed) >= pressure_config_.max_inflight_mails) {
        reason = "persist inflight limit reached";
        return true;
    }

    if (is_db_under_pressure(reason)) {
        return true;
    }

    if (is_memory_under_pressure(reason)) {
        return true;
    }

    return false;
}

bool PersistentQueue::is_db_under_pressure(std::string& reason) const {
    if (pressure_config_.min_db_available_connections == 0) return false;
    auto db = m_shardRouter ? m_shardRouter->get_db_pool(0) : nullptr;
    if (!db) return false;

    const auto available = db->get_available_connections();
    if (available >= pressure_config_.min_db_available_connections) {
        return false;
    }

    reason = "database available connections below threshold";
    return true;
}

bool PersistentQueue::is_memory_under_pressure(std::string& reason) const {
    if (pressure_config_.min_available_memory_mb == 0) {
        return false;
    }

    const auto available_bytes = query_available_memory_bytes();
    if (!available_bytes.has_value()) {
        return false;
    }

    const auto threshold_bytes = static_cast<std::uint64_t>(pressure_config_.min_available_memory_mb) * 1024ULL * 1024ULL;
    if (available_bytes.value() >= threshold_bytes) {
        return false;
    }

    reason = "available memory below threshold";
    return true;
}

void PersistentQueue::push_queue_metrics() {
    if (auto m = metrics_.lock()) {
        m->set_gauge("protorelay_queue_inflight", {}, inflight_mail_count_.load());
        m->set_gauge("protorelay_queue_depth", {}, queued_task_count_.load());
    }
}

} // namespace persist_storage
} // namespace mail_system
