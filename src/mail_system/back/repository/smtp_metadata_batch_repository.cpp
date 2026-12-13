#include "mail_system/back/repository/smtp_metadata_batch_repository.h"

#include "mail_system/back/db/sql_queries.h"
#include "mail_system/back/diagnostics/smtp_pipeline_trace.h"
#include "mail_system/back/router/i_shard_router.h"
#include "mail_system/back/storage/mail_body_key.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace mail_system::repository {
namespace {
using Clock = std::chrono::steady_clock;
using diagnostics::SmtpPipelineTrace;
using diagnostics::SmtpStage;
using Complete = IPersistenceRepository::Complete;
constexpr auto kOldestWait = std::chrono::milliseconds(1);
constexpr std::size_t kPendingLimit = 128;
constexpr std::size_t kMaxRecords = 8;
constexpr auto kCancelled = "SMTP metadata batch cancelled before BEGIN";

bool is_local(std::string_view recipient, std::string_view local_domain) {
    const auto at = recipient.find('@');
    if (at == 0 || at == std::string_view::npos || local_domain.empty()) return false;
    recipient.remove_prefix(at + 1);
    if (recipient.size() != local_domain.size()) return false;
    for (std::size_t i = 0; i < recipient.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(recipient[i])) !=
            std::tolower(static_cast<unsigned char>(local_domain[i]))) return false;
    }
    return true;
}

bool eligible(const PersistenceRequest& request) {
    // Startup supplies a raw local storage provider; do not probe storage from
    // this lane. Exclude opaque versioned keys (including pending locators).
    const auto* m = request.message.get();
    return m && m->id != 0 && m->to.size() == 1 && m->ids.size() == 1 && m->ids.front() != 0 &&
           !m->body_path.empty() && !storage::is_versioned_mail_body_key(m->body_path) &&
           m->body_path.find("://") == std::string::npos && m->body_path.rfind("/dev/null/", 0) != 0 &&
           m->source_message_id.empty() && !m->save_sent_copy && m->attachments.empty() &&
           is_local(m->to.front(), request.options.local_domain);
}

struct Pending {
    PersistenceRequest request;
    Complete complete;
    Clock::time_point admitted_at;
    bool eligible = false;
    bool cancelled = false;
};

struct Group {
    Pending* data;
    std::size_t count;
    Pending* begin() const { return data; }
    Pending* end() const { return data + count; }
};

struct Outcome {
    Outcome(PersistenceTransaction transaction = PersistenceTransaction::not_started,
            const char* error = nullptr, bool before_begin_cancelled = false)
        : transaction(transaction), error(error), before_begin_cancelled(before_begin_cancelled) {}

    PersistenceTransaction transaction;
    const char* error;
    std::optional<PersistenceDbFailure> db_failure;
    bool before_begin_cancelled;

    bool retryable() const {
        return transaction == PersistenceTransaction::rolled_back && db_failure &&
               db_failure->error.backend == pr::DBErrorBackend::mysql && db_failure->error.native_code == 1213;
    }
};

void deliver(Complete& complete, PersistenceResult result) noexcept {
    auto callback = std::exchange(complete, {});
    try { if (callback) callback(std::move(result)); }
    catch (...) {} // An observer must not strand the rest of the group or the writer.
}

void publish(Complete& complete, const Outcome& outcome) noexcept {
    PersistenceResult result;
    result.batch_publication = true;
    result.transaction = outcome.transaction;
    if (outcome.transaction == PersistenceTransaction::committed) {
        result.disposition = PersistenceDisposition::committed;
    } else {
        try {
            result.error = outcome.error ? outcome.error : "SMTP metadata batch failed";
            result.db_failure = outcome.db_failure;
        } catch (...) {} // Optional diagnostics must not suppress completion.
    }
    deliver(complete, std::move(result));
}

void snapshot_failure(Outcome& outcome, pr::IDBConnection& conn, const char* stage) noexcept {
    // Only take a snapshot after an explicit failed driver return. A throw may
    // leave a stale driver error; it is not evidence of a retryable deadlock.
    try {
        auto error = conn.last_error_snapshot();
        if (error && error->native_code != 0) outcome.db_failure = PersistenceDbFailure{stage, std::move(*error)};
    } catch (...) {}
}

void disconnect(pr::IDBConnection& conn) noexcept {
    try { conn.disconnect(); } catch (...) {}
}

bool is_cancelled(const PersistenceRequest& request) noexcept {
    try { return request.retry_cancelled && request.retry_cancelled(); }
    catch (...) { return true; }
}

// Cancelled requests can be removed before the first BEGIN. Once attempted, a
// retry must replay exactly the same membership or not run at all.
bool should_cancel(Group group, bool retrying) noexcept {
    bool active = false;
    for (auto& record : group) {
        if (record.cancelled) continue;
        if (is_cancelled(record.request)) {
            if (retrying) return true;
            record.cancelled = true;
        } else {
            active = true;
        }
    }
    return !active;
}

void mark(Group group, SmtpStage stage) noexcept {
    for (const auto& record : group)
        if (!record.cancelled && record.request.trace) record.request.trace->mark(stage);
}

template <class Execute>
bool timed_mailbox_write(Group group, const std::string& sql, Execute& execute) {
    if (std::none_of(group.begin(), group.end(), [](const Pending& record) {
            return !record.cancelled && record.request.trace;
        })) return execute(sql);
    struct MailboxTimer {
        Group group;
        std::uint64_t start = SmtpPipelineTrace::now_us();
        ~MailboxTimer() {
            const auto elapsed = SmtpPipelineTrace::now_us() - start;
            for (const auto& record : group)
                if (!record.cancelled && record.request.trace) record.request.trace->add_mailbox_us(elapsed);
        }
    } timer{group};
    return execute(sql);
}

struct BypassCompletion {
    std::atomic<bool> done{false};
    Complete complete;

    void finish(PersistenceResult result) noexcept {
        if (!done.exchange(true)) deliver(complete, std::move(result));
    }
};

class Lane {
public:
    Lane(std::shared_ptr<router::IShardRouter> router, std::size_t max_records, bool multi_row)
        : fallback(make_sql_persistence_repository(router)), router_(std::move(router)),
          single_shard_(router_ && router_->shard_count() == 1), max_records_(max_records), multi_row_(multi_row) {}

    void submit(PersistenceRequest request, Complete complete) {
        const bool selected = single_shard_ && eligible(request);
        const char* error = nullptr;
        {
            std::lock_guard lock(mutex_);
            if (stopping_) error = "SMTP metadata batch writer stopped";
            else if (pending_count_ == kPendingLimit) error = "SMTP metadata batch pending limit reached";
            else {
                pending_[(pending_head_ + pending_count_) % kPendingLimit] =
                    {std::move(request), std::move(complete), Clock::now(), selected};
                ++pending_count_;
            }
        }
        if (error) publish(complete, {PersistenceTransaction::not_started, error});
        else ready_.notify_one();
    }

    void stop() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        ready_.notify_one();
    }

    void run() {
        std::array<Pending, kMaxRecords> selected;
        for (;;) {
            const auto size = take(selected);
            if (!size) break;
            if (selected.front().eligible) process({selected.data(), size});
            else bypass(selected.front());
            // Release callbacks and mail owners outside the queue mutex. A
            // callback may own the last reference to the repository wrapper.
            for (std::size_t i = 0; i < size; ++i) selected[i] = {};
        }
        std::fprintf(stderr, "SMTP_META_BATCH max_records=%zu batches=%zu records=%zu commits=%zu attempts=%zu retries=%zu bypassed=%zu failed=%zu statements=%zu\n",
                     max_records_, batches_, records_, commits_, attempts_, retries_, bypassed_, failed_, statements_);
        std::fflush(stderr);
    }

    const std::shared_ptr<IPersistenceRepository> fallback;

private:
    std::size_t eligible_prefix() const {
        std::size_t size = 0;
        while (size < pending_count_ && size < max_records_ && pending_[(pending_head_ + size) % kPendingLimit].eligible)
            ++size;
        return size;
    }

    std::size_t take(std::array<Pending, kMaxRecords>& selected) {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [&] { return stopping_ || pending_count_ != 0; });
        if (pending_count_ == 0) return 0;
        std::size_t size = 1;
        if (pending_[pending_head_].eligible) {
            const auto deadline = pending_[pending_head_].admitted_at + kOldestWait;
            ready_.wait_until(lock, deadline, [&] {
                const auto prefix = eligible_prefix();
                // A bypass is an ordering boundary, not a group member.
                return stopping_ || prefix == max_records_ || prefix < pending_count_;
            });
            size = eligible_prefix();
        }
        for (std::size_t i = 0; i < size; ++i) {
            selected[i] = std::exchange(pending_[pending_head_], {});
            pending_head_ = (pending_head_ + 1) % kPendingLimit;
        }
        pending_count_ -= size;
        return size;
    }

    Outcome attempt(Group group, bool retrying) {
        if (should_cancel(group, retrying)) return {PersistenceTransaction::not_started, kCancelled, true};
        std::shared_ptr<pr::DBPool> pool;
        std::shared_ptr<pr::ScopedConnection> lease;
        try {
            pool = router_->get_db_pool(0);
            mark(group, SmtpStage::checkout_start);
            if (pool) lease = pool->acquire_connection();
            mark(group, SmtpStage::checkout_end);
            if (!lease || !lease->is_valid()) return {PersistenceTransaction::not_started, "SMTP metadata batch DB unavailable"};
        } catch (...) {
            mark(group, SmtpStage::checkout_end);
            return {PersistenceTransaction::not_started, "SMTP metadata batch checkout failed"};
        }
        // Checkout can block. Check again before BEGIN, but do not read the
        // cancellation predicates once the transaction has been started.
        if (should_cancel(group, retrying)) return {PersistenceTransaction::not_started, kCancelled, true};
        auto& conn = *lease->operator->();
        ++attempts_;
        if (retrying) {
            ++retries_;
            for (const auto& record : group)
                if (!record.cancelled && record.request.trace) record.request.trace->note_retry();
        }

        Outcome outcome;
        auto step = [&](const char* stage, const char* error, auto operation) {
            outcome.error = error;
            if (operation()) return true;
            snapshot_failure(outcome, conn, stage);
            return false;
        };
        auto rollback = [&]() {
            // Even a failed BEGIN can leave the session state uncertain. Do
            // not count a driver's auto-reconnect and fresh-session ROLLBACK
            // as confirmation about the original transaction.
            bool ok = false;
            try { ok = conn.is_connected() && conn.rollback(); } catch (...) {}
            if (!ok) disconnect(conn);
            outcome.transaction = ok ? PersistenceTransaction::rolled_back : PersistenceTransaction::rollback_failed;
            return std::move(outcome);
        };
        auto execute = [&](const std::string& sql) {
            ++statements_;
            return conn.execute(sql);
        };
        try {
            mark(group, SmtpStage::begin);
            if (!step("begin_transaction", "Failed to begin SMTP metadata batch", [&] { return conn.begin_transaction(); }))
                return rollback();
            if (multi_row_) {
                std::vector<db::sql::SmtpBatchMail> rows;
                rows.reserve(group.count);
                for (const auto& record : group) {
                    if (!record.cancelled)
                        rows.push_back({*record.request.message, record.request.options.local_domain});
                }
                if (!step("insert_mail_metadata", "Failed to insert batch mail metadata", [&] {
                        return execute(db::sql::build_insert_batch_mails(rows, &conn));
                    }) || !step("insert_mail_recipients", "Failed to insert batch mail recipients", [&] {
                        return execute(db::sql::build_insert_batch_recipients(rows, &conn));
                    }) || !step("insert_recipient_mailbox", "Failed to insert batch recipient mailbox", [&] {
                        return timed_mailbox_write(group, db::sql::build_insert_batch_inboxes(rows, &conn), execute);
                    })) return rollback();
            } else {
                for (auto& record : group) {
                    if (record.cancelled) continue;
                    const auto& request = record.request;
                    const auto& m = *request.message;
                    if (!step("insert_mail_metadata", "Failed to insert batch mail metadata", [&] {
                            return execute(db::sql::build_insert_mail(m.id, m.subject, m.body_path, m.send_time, &conn));
                        }) || !step("insert_mail_recipients", "Failed to insert batch mail recipients", [&] {
                            return execute(db::sql::build_insert_recipients(m, request.options.local_domain, &conn));
                        }) || !step("insert_recipient_mailbox", "Failed to insert batch recipient mailbox", [&] {
                            return timed_mailbox_write({&record, 1},
                                db::sql::build_insert_mailbox_for_recipient(m.id, m.to.front(), &conn), execute);
                        })) return rollback();
                }
            }
        } catch (...) { return rollback(); }

        // Raw keys are not unique commit witnesses. Neither a subsequent
        // ROLLBACK nor an ID-only read can resolve a missing acknowledgement.
        mark(group, SmtpStage::db_commit_start);
        try {
            if (step("commit", "SMTP metadata batch COMMIT could not be confirmed", [&] { return conn.commit(); })) {
                ++commits_;
                return {PersistenceTransaction::committed};
            }
        } catch (...) {}
        outcome.transaction = PersistenceTransaction::commit_uncertain;
        disconnect(conn);
        return outcome;
    } // The lease returns before retry checkout or any callback.

    void process(Group group) {
        ++batches_;
        records_ += group.count;
        auto outcome = attempt(group, false);
        if (outcome.retryable()) {
            auto retry = attempt(group, true);
            if (!retry.before_begin_cancelled) outcome = std::move(retry);
        }
        for (auto& record : group) {
            if (record.cancelled || outcome.transaction != PersistenceTransaction::committed) ++failed_;
            if (record.cancelled) publish(record.complete, {PersistenceTransaction::not_started, kCancelled});
            else publish(record.complete, outcome);
        }
    }

    void bypass(Pending& record) {
        ++bypassed_;
        std::shared_ptr<BypassCompletion> completion;
        try {
            completion = std::make_shared<BypassCompletion>();
            completion->complete = std::move(record.complete);
            fallback->persist_async(std::move(record.request), [completion](PersistenceResult result) {
                completion->finish(std::move(result)); // Keep the regular publication semantics.
            });
        } catch (...) {
            if (!completion) {
                publish(record.complete, {PersistenceTransaction::not_started, "SMTP metadata bypass unavailable"});
            } else if (!completion->done.exchange(true)) {
                publish(completion->complete, {PersistenceTransaction::commit_uncertain, "SMTP metadata bypass failed"});
            }
        }
    }

    const std::shared_ptr<router::IShardRouter> router_;
    const bool single_shard_;
    const std::size_t max_records_;
    const bool multi_row_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::array<Pending, kPendingLimit> pending_;
    std::size_t pending_head_ = 0, pending_count_ = 0;
    bool stopping_ = false;
    // Writer-only counters. Full-queue rejections are not selected records.
    std::size_t batches_ = 0, records_ = 0, commits_ = 0, attempts_ = 0, retries_ = 0, bypassed_ = 0, failed_ = 0;
    std::size_t statements_ = 0;
};

class SmtpMetadataBatchRepository final : public IPersistenceRepository {
public:
    SmtpMetadataBatchRepository(std::shared_ptr<router::IShardRouter> router, std::size_t max_records, bool multi_row)
        : lane_(std::make_shared<Lane>(std::move(router), max_records, multi_row)),
          worker_([lane = lane_] { lane->run(); }) {}

    ~SmtpMetadataBatchRepository() override {
        lane_->stop();
        // The last owner may be a callback dispatched on this writer. The
        // worker owns the lane separately, so it can finish draining safely.
        if (worker_.get_id() == std::this_thread::get_id()) worker_.detach();
        else worker_.join();
    }

    void persist_async(PersistenceRequest request, Complete complete) override {
        // Retain the lane through an inline overload callback that drops this
        // repository's last owner.
        auto lane = lane_;
        lane->submit(std::move(request), std::move(complete));
    }

    std::vector<RecipientPersistenceResult> persist_recipient_copies(const PersistenceRequest& request, int shard) override {
        return lane_->fallback->persist_recipient_copies(request, shard);
    }

    PersistenceEraseResult erase_metadata(const PersistenceEraseRequest& request) override {
        return lane_->fallback->erase_metadata(request);
    }

private:
    std::shared_ptr<Lane> lane_;
    std::thread worker_;
};
} // namespace

std::shared_ptr<IPersistenceRepository> make_smtp_metadata_batch_repository(
    std::shared_ptr<router::IShardRouter> router, std::size_t max_records, bool multi_row) {
    if (max_records != 1 && max_records != 4 && max_records != 8)
        throw std::invalid_argument("SMTP metadata batch size must be 1, 4 or 8");
    if (multi_row && max_records != 4)
        throw std::invalid_argument("SMTP metadata multi-row experiment requires batch size 4");
    return std::make_shared<SmtpMetadataBatchRepository>(std::move(router), max_records, multi_row);
}

} // namespace mail_system::repository
