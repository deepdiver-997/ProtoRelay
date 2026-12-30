#undef NDEBUG
#include "mail_system/back/persist_storage/persistent_queue.h"
#if defined(BOOST_VERSION) || defined(MYSQL_VERSION_ID)
#error "PersistentQueue public header must hide backend SDKs and concrete lockfree queues"
#endif
#include "mail_system/back/diagnostics/smtp_pipeline_trace.h"
#include "mail_system/back/repository/persistence_repository.h"
#include "mail_system/back/router/static_shard_router.h"
#include "framework/thread_pool/thread_pool_base.h"
#include "framework/storage/null_storage_provider.h"
#include "mail_system/back/common/logger.h"
#include "mock_db_pool.h"
#include "test_temp_dir.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace mail_system;
using namespace mail_system::persist_storage;
using namespace mail_system::repository;
using diagnostics::SmtpPipelineTrace;
using diagnostics::SmtpStage;
using namespace std::chrono_literals;
class Workers : public pr::ThreadPoolBase {
public:
    void start() override {}
    void stop(bool = true) override {}
    size_t thread_count() const override { return 1; }
    bool is_running() const override { return true; }
    bool wait_tasks(size_t count = 1) {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, 3s, [&] { return tasks.size() >= count; });
    }
    bool run_one() {
        std::function<void()> task;
        { std::lock_guard<std::mutex> lock(mutex); if (tasks.empty()) return false; task = std::move(tasks.front()); tasks.pop_front(); }
        task();
        return true;
    }
    void drain() { while (run_one()) {} }
    bool throw_post = false;
protected:
    void post_impl(std::function<void()> task) override {
        if (throw_post) throw std::runtime_error("Worker scheduling failed");
        { std::lock_guard<std::mutex> lock(mutex); tasks.push_back(std::move(task)); }
        changed.notify_all();
    }
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::function<void()>> tasks;
};
struct SingleSlotPool final : test::MockDbPool {
    bool active = false;
    int checkouts = 0, returns = 0;
    std::shared_ptr<pr::IDBConnection> connection;
    std::function<void()> before_return;
    std::shared_ptr<pr::IDBConnection> get_connection() override {
        assert(!active && "A completion must unwind before its next checkout");
        active = true; ++checkouts; return connection ? connection : mock_conn();
    }
    void release_connection(std::shared_ptr<pr::IDBConnection>) override {
        assert(active);
        if (before_return) before_return();
        active = false;
        ++returns;
    }
};
class TraceDbConnection final : public test::MockDbConnection {
public:
    bool deadlock_first_mailbox = false;
    bool defer_commit = false;
    unsigned mailbox_writes = 0;
    pr::ExecuteCallback waiting_commit;
    void async_commit(pr::ExecuteCallback cb) override {
        if (defer_commit) waiting_commit = std::move(cb);
        else MockDbConnection::async_commit(std::move(cb));
    }
    bool execute(const std::string& sql) override {
        if (sql.find("INSERT INTO mail_mailbox") != 0) return MockDbConnection::execute(sql);
        ++mailbox_writes;
        return !(deadlock_first_mailbox && mailbox_writes == 1);
    }
    std::optional<pr::DBErrorSnapshot> last_error_snapshot() const override {
        if (deadlock_first_mailbox && mailbox_writes == 1)
            return pr::DBErrorSnapshot{pr::DBErrorBackend::mysql, 1213, "40001"};
        return std::nullopt;
    }
};
class FakeRepository final : public IPersistenceRepository {
public:
    PersistenceRequest request;
    PersistenceEraseRequest erased;
    Complete pending;
    std::shared_ptr<SingleSlotPool> pool = std::make_shared<SingleSlotPool>();
    int persists = 0, copies = 0, erases = 0;
    bool throw_persist = false, throw_copies = false, throw_erase = false;
    void persist_async(PersistenceRequest value, Complete complete) override {
        ++persists; request = std::move(value);
        if (throw_persist) throw std::runtime_error("persist failed");
        struct Owner { std::shared_ptr<pr::DBPool> pool; std::shared_ptr<pr::ScopedConnection> lease; };
        auto owner = std::make_shared<Owner>(); owner->pool = pool; owner->lease = pool->acquire_connection();
        pending = [owner, complete = std::move(complete)](PersistenceResult result) mutable { complete(std::move(result)); };
    }
    std::vector<RecipientPersistenceResult> persist_recipient_copies(const PersistenceRequest& value, int shard) override {
        assert(!pool->active); ++copies;
        assert(value.message && shard == 0);
        auto lease = pool->acquire_connection();
        if (throw_copies) throw std::runtime_error("postcommit copy failed");
        return {};
    }
    PersistenceEraseResult erase_metadata(const PersistenceEraseRequest& value) override {
        assert(!pool->active); ++erases; erased = value;
        auto lease = pool->acquire_connection();
        if (throw_erase) throw std::runtime_error("cleanup failed");
        return {};
    }
    void complete(PersistenceDisposition disposition, PersistenceTransaction transaction = PersistenceTransaction::not_started,
                  std::optional<PersistenceDbFailure> db_failure = std::nullopt, bool batch_publication = false) {
        auto callback = std::move(pending); assert(callback);
        PersistenceResult result; result.disposition = disposition; result.transaction = transaction;
        if (!result.success()) result.error = "primary failed";
        result.db_failure = std::move(db_failure);
        result.batch_publication = batch_publication;
        callback(std::move(result));
        // The callback cannot synchronously borrow this still-held single slot.
        assert(pool->active);
    }
};
class RecordingStorage final : public pr::storage::NullStorageProvider {
public:
    std::vector<std::string> removed;
    bool remove_object(const std::string& key, pr::IoError&) override { removed.push_back(key); return true; }
};
struct Fixture {
    std::shared_ptr<Workers> workers = std::make_shared<Workers>();
    std::shared_ptr<FakeRepository> repository = std::make_shared<FakeRepository>();
    std::shared_ptr<router::StaticShardRouter> router;
    std::unique_ptr<PersistentQueue> queue;
    static inline uint64_t serial = 1000;
    explicit Fixture(std::vector<std::shared_ptr<pr::storage::IStorageProvider>> providers = {})
        : router(std::make_shared<router::StaticShardRouter>(
            std::vector<std::pair<std::string, int>>{}, 0, std::vector<std::shared_ptr<pr::DBPool>>{}, std::move(providers))),
          queue(std::make_unique<PersistentQueue>(router, workers, repository)) {
        queue->set_pressure_config({0, 0, 0}); queue->set_local_domains({"local.test"}); queue->set_max_attempts(17);
    }
    ~Fixture() { queue->shutdown(); workers->drain(); queue.reset(); }
    std::unique_ptr<::mail> message(bool body = true) {
        auto value = std::make_unique<::mail>(); value->id = ++serial; value->from = "sender@local.test";
        value->to = {"recipient@remote.test"}; value->ids = {value->id + 10000}; value->send_time = 10;
        if (body) {
            value->body_path = test_support::temp_path("queue-contract-" + std::to_string(value->id));
            std::ofstream out(value->body_path); out << "body";
        }
        return value;
    }
    std::unique_ptr<::mail> split_message() {
        auto value = message(false);
        value->body_path = "mail-split-v1/" + std::to_string(value->id) + "/attempt";
        value->attachments.push_back({});
        value->attachments.back().filepath = "legacy/unowned-attachment";
        return value;
    }
    SubmitOwnedMailResult submit(std::unique_ptr<::mail> value, std::optional<size_t> storage_shard = std::nullopt) {
        auto result = queue->submit_owned_mail(std::move(value), storage_shard); assert(result.accepted);
        assert(workers->wait_tasks()); workers->drain(); assert(repository->pending); return result;
    }
    SubmitOwnedMailResult submit() { return submit(message()); }
    void finalize() { assert(workers->wait_tasks()); workers->drain(); }
};
void trace_reports_missing_marks_and_finishes_once() {
    SmtpPipelineTrace trace;
    trace.mark(SmtpStage::data_end);
    trace.mark(SmtpStage::storage_done);
    trace.add_write_us(3);
    trace.add_write_us(4);
    trace.add_mailbox_us(11);
    trace.add_mailbox_us(2);
    const auto line = trace.finish_line();
    assert(line.find("SMTP_PIPE complete=0 retry=0 data_write_us=7 end_to_ack_us=-1 ") == 0);
    assert(line.find(" commit_us=-1 ") == std::string::npos);
    assert(line.find(" queue_us=-1 ") != std::string::npos);
    assert(line.find(" mailbox_us=13 ") != std::string::npos);
    assert(trace.finish_line().empty());
}
void trace_reaches_sql_repository_and_classifies_retry() {
    struct Case { bool inline_local, retry, deferred, raw_body; };
    for (const auto [inline_local, retry, deferred, raw_body] : {
            Case{false, false, false, true}, Case{false, true, false, true},
            Case{true, false, false, true}, Case{true, true, false, true},
            Case{true, false, true, true}, Case{true, false, false, false}}) {
        auto workers = std::make_shared<Workers>();
        auto db = std::make_shared<TraceDbConnection>();
        db->set_deferred(false);
        db->deadlock_first_mailbox = retry;
        db->defer_commit = deferred;
        auto pool = std::make_shared<SingleSlotPool>();
        pool->connection = db;
        auto router = std::make_shared<router::StaticShardRouter>(
            std::vector<std::pair<std::string, int>>{}, 0, std::vector<std::shared_ptr<pr::DBPool>>{pool},
            std::vector<std::shared_ptr<pr::storage::IStorageProvider>>{});
        PersistentQueue queue(router, workers, {}, inline_local);
        queue.set_pressure_config({0, 0, 0});
        queue.set_local_domains({"local.test"});
        auto message = std::make_unique<::mail>();
        message->id = 501;
        message->from = "sender@local.test";
        message->to = {"recipient@local.test"};
        message->ids = {502};
        if (raw_body) message->body_path = "/fixture/local/501";
        auto trace = std::make_shared<SmtpPipelineTrace>();
        for (auto stage : {SmtpStage::data_end, SmtpStage::storage_done, SmtpStage::storage_owner,
                           SmtpStage::read_start, SmtpStage::read_end}) trace->mark(stage);
        const std::weak_ptr<SmtpPipelineTrace> weak = trace;
        auto submission = queue.submit_owned_mail(std::move(message), std::nullopt, std::move(trace));
        assert(submission.accepted && workers->wait_tasks());
        // The caller surrendered its strong reference before the queue-to-worker handoff.
        trace = weak.lock();
        assert(trace);
        pool->before_return = [ticket = submission.ticket] { assert(!ticket.completion->result()); };
        assert(workers->run_one());
        if (deferred) {
            // A callback can arrive on exactly the same thread after the call returned.
            assert(pool->active && db->waiting_commit && !submission.ticket.completion->result());
            assert(!workers->run_one());
            submission.ticket.request_cancel(); // An already-started commit is not revoked.
            auto callback = std::exchange(db->waiting_commit, {});
            callback(true);
        }
        const bool used_inline = inline_local && !deferred && raw_body;
        assert(!pool->active);
        if (!used_inline) {
            assert(!submission.ticket.completion->result());
            assert(workers->run_one());
        }
        const auto result = submission.ticket.completion->result();
        assert(result && result->status == PersistStatus::SUCCESS);
        assert(!workers->run_one() && queue.inflight_count() == 0);
        assert(pool->checkouts == (retry ? 2 : 1) && pool->checkouts == pool->returns);
        assert(db->mailbox_writes == (retry ? 2u : 1u));
        trace->mark(SmtpStage::ack_ready);
        const auto line = trace->finish_line();
        assert(line.find(retry ? "SMTP_PIPE complete=1 retry=1 " : "SMTP_PIPE complete=1 retry=0 ") == 0);
        assert(line.find(used_inline ? " finalize_inline=1 " : " finalize_inline=0 ") != std::string::npos);
        assert(line.find("=-1") == std::string::npos);
    }
}
void committed_result_survives_cancel_shutdown_and_postcommit_exception() {
    for (bool shutdown : {false, true}) {
        Fixture f; auto submission = f.submit(); const auto body = f.repository->request.message->body_path;
        f.repository->throw_copies = true;
        if (shutdown) f.queue->shutdown(); else submission.ticket.request_cancel();
        f.repository->complete(PersistenceDisposition::committed, PersistenceTransaction::committed);
        assert(!submission.ticket.completion->result() && f.repository->copies == 0);
        f.finalize(); auto result = submission.ticket.completion->result();
        assert(result && result->status == PersistStatus::SUCCESS && !result->deduplicated);
        assert(result->publication == PublishConfirmation::confirmed);
        assert(f.repository->copies == 1 && f.repository->erases == 0 && std::filesystem::exists(body));
        assert(!f.queue->inflight_count() && f.repository->pool->returns == 2);
        std::filesystem::remove(body);
    }
}
void cleanup_is_deferred_and_keeps_distinct_terminal_outcomes() {
    for (auto disposition : {PersistenceDisposition::failed, PersistenceDisposition::deduplicated, PersistenceDisposition::file_only}) {
        Fixture f; auto submission = f.submit(); const auto body = f.repository->request.message->body_path;
        f.repository->throw_erase = true;
        f.repository->complete(disposition);
        assert(f.repository->erases == 0 && std::filesystem::exists(body));
        f.finalize(); const auto result = submission.ticket.completion->result(); assert(result);
        const bool failed = disposition == PersistenceDisposition::failed;
        assert(result->status == (failed ? PersistStatus::FAILED : PersistStatus::SUCCESS));
        assert(result->deduplicated == (disposition == PersistenceDisposition::deduplicated));
        assert(result->publication == (result->deduplicated ? PublishConfirmation::confirmed : PublishConfirmation::none));
        assert(f.repository->copies == 0 && f.repository->erases == (failed ? 1 : 0));
        assert(std::filesystem::exists(body) == (disposition == PersistenceDisposition::file_only));
        assert(!f.queue->inflight_count()); std::filesystem::remove(body);
    }
}
void split_cleanup_uses_only_the_exclusive_root_on_the_write_shard() {
    for (bool rejected_post : {false, true}) {
        for (auto disposition : {PersistenceDisposition::failed, PersistenceDisposition::deduplicated, PersistenceDisposition::file_only}) {
            auto shard_zero = std::make_shared<RecordingStorage>();
            auto written = std::make_shared<RecordingStorage>();
            Fixture f({shard_zero, written});
            auto submission = f.submit(f.split_message(), 1);
            const auto root = f.repository->request.message->body_path;
            f.workers->throw_post = rejected_post;
            f.repository->complete(disposition, disposition == PersistenceDisposition::failed ?
                PersistenceTransaction::rolled_back : PersistenceTransaction::not_started);
            if (!rejected_post) f.finalize();
            const auto result = submission.ticket.completion->result();
            const bool duplicate = disposition == PersistenceDisposition::deduplicated;
            assert(result && result->status == (duplicate ? PersistStatus::SUCCESS : PersistStatus::FAILED));
            assert(result->deduplicated == duplicate);
            if (!rejected_post && disposition == PersistenceDisposition::file_only)
                assert(result->error == "Versioned mail body persistence requires a database");
            assert(shard_zero->removed.empty() && written->removed == std::vector<std::string>{root});
            assert(!f.repository->erases && !f.repository->copies && !f.queue->inflight_count());
        }
    }
    auto written = std::make_shared<RecordingStorage>();
    Fixture f({nullptr, written});
    auto pending = f.message(false);
    pending->body_path = "local-segment-v1/pending/1/attempt";
    const auto not_committed = f.queue->submit_owned_mail(std::move(pending), 1);
    assert(!not_committed.accepted && not_committed.rejected_mail && !f.repository->persists);
    auto rejected = f.queue->submit_owned_mail(f.split_message());
    assert(!rejected.accepted && rejected.rejected_mail && written->removed.empty());
    const auto root = rejected.rejected_mail->body_path;
    auto accepted = f.queue->submit_owned_mail(std::move(rejected.rejected_mail), 1);
    assert(accepted.accepted && f.workers->wait_tasks());
    accepted.ticket.request_cancel(); f.workers->drain();
    assert(accepted.ticket.status == PersistStatus::CANCELLED && written->removed == std::vector<std::string>{root});
    assert(!f.repository->persists && !f.repository->erases);
}
void uncertain_split_commit_never_erases_objects_or_rows() {
    for (auto transaction : {PersistenceTransaction::commit_uncertain, PersistenceTransaction::rollback_failed,
                             PersistenceTransaction::committed}) {
        auto shard_zero = std::make_shared<RecordingStorage>();
        auto written = std::make_shared<RecordingStorage>();
        Fixture f({shard_zero, written});
        auto submission = f.submit(f.split_message(), 1);
        const bool committed = transaction == PersistenceTransaction::committed;
        submission.ticket.request_cancel();
        f.workers->throw_post = !committed;
        std::optional<PersistenceDbFailure> diagnostic;
        if (!committed) {
            diagnostic = PersistenceDbFailure{"commit", {pr::DBErrorBackend::mysql, 2013, "HY000"}};
        }
        f.repository->complete(committed ? PersistenceDisposition::committed : PersistenceDisposition::failed,
                               transaction, std::move(diagnostic));
        if (committed) f.finalize();
        f.workers->throw_post = false;
        auto message = std::make_unique<mail>(*f.repository->request.message);
        f.queue->delete_task(*message);
        std::vector<mail*> mails{message.get()}; f.queue->delete_multi_tasks(mails);
        f.workers->drain();
        const auto result = submission.ticket.completion->result();
        assert(result && result->status == (committed ? PersistStatus::SUCCESS : PersistStatus::FAILED));
        assert(result->publication == (committed ? PublishConfirmation::confirmed : PublishConfirmation::unknown));
        if (!committed) assert(result->error == "primary failed");
        assert(shard_zero->removed.empty() && written->removed.empty() && !f.repository->erases);
        assert(f.repository->copies == (committed ? 1 : 0) && !f.queue->inflight_count());
    }
}
void batch_failure_does_not_erase_by_id_and_retains_uncertain_bodies() {
    for (const auto state : {PersistenceTransaction::rolled_back, PersistenceTransaction::rollback_failed,
                             PersistenceTransaction::commit_uncertain}) {
        Fixture f;
        auto submission = f.submit();
        const auto body = f.repository->request.message->body_path;
        f.repository->complete(PersistenceDisposition::failed, state, std::nullopt, true);
        const bool retain = state != PersistenceTransaction::rolled_back;
        if (!retain) f.finalize();
        const auto result = submission.ticket.completion->result();
        assert(result && result->status == PersistStatus::FAILED && !f.repository->erases);
        assert(std::filesystem::exists(body) == retain);
        if (retain) std::filesystem::remove(body);
    }
}
void snapshots_and_repository_replacement_do_not_change_inflight_work() {
    Fixture f; auto message = f.message(); const auto body = message->body_path;
    auto submission = f.queue->submit_owned_mail(std::move(message)); assert(submission.accepted && f.workers->wait_tasks());
    // The queue worker captured immutable options/repository before publishing
    // this Worker job. Later setters affect subsequent work only.
    auto replacement = std::make_shared<FakeRepository>();
    f.queue->set_local_domains({"changed.test"}); f.queue->set_max_attempts(99); f.queue->set_persistence_repository(replacement);
    f.workers->drain();
    assert(f.repository->request.options.local_domains == std::vector<std::string>{"local.test"} && f.repository->request.options.max_attempts == 17);
    assert(!replacement->persists);
    f.repository->complete(PersistenceDisposition::committed, PersistenceTransaction::committed); f.finalize();
    assert(f.repository->copies == 1 && !replacement->copies && submission.ticket.status == PersistStatus::SUCCESS);
    std::filesystem::remove(body);
    bool rejected = false;
    try { f.queue->set_persistence_repository({}); } catch (const std::invalid_argument&) { rejected = true; }
    assert(rejected);
}
void cancellation_pressure_and_scheduling_exceptions_finish_once() {
    {
        Fixture f; f.queue->set_pressure_config({1, 0, 0});
        auto first_mail = f.message(); const auto body = first_mail->body_path;
        auto submission = f.queue->submit_owned_mail(std::move(first_mail)); assert(submission.accepted && f.workers->wait_tasks());
        auto second = f.queue->submit_owned_mail(f.message(false)); assert(!second.accepted && second.rejected_mail);
        // 背压语义的恢复半边：在途数降回上限之下后，入队必须恢复接收。
        submission.ticket.request_cancel(); f.workers->drain();
        assert(submission.ticket.status == PersistStatus::CANCELLED && !f.repository->persists && !std::filesystem::exists(body));
        assert(!f.queue->inflight_count());
        auto third = f.queue->submit_owned_mail(f.message(false));
        assert(third.accepted && f.workers->wait_tasks());
        third.ticket.request_cancel(); f.workers->drain();
        assert(third.ticket.status == PersistStatus::CANCELLED && !f.queue->inflight_count());
    }
    for (bool fail_after_primary : {false, true}) {
        Fixture f;
        if (fail_after_primary) {
            auto submission = f.submit(); const auto body = f.repository->request.message->body_path;
            f.workers->throw_post = true;
            f.repository->complete(PersistenceDisposition::committed, PersistenceTransaction::committed);
            assert(submission.ticket.status == PersistStatus::SUCCESS && std::filesystem::exists(body) && !f.queue->inflight_count());
            assert(!f.repository->erases); std::filesystem::remove(body);
        } else {
            f.repository->throw_persist = true;
            auto value = f.message(); const auto body = value->body_path;
            auto submission = f.queue->submit_owned_mail(std::move(value)); assert(submission.accepted && f.workers->wait_tasks());
            f.workers->drain();
            assert(submission.ticket.status == PersistStatus::FAILED && !std::filesystem::exists(body) && !f.queue->inflight_count());
        }
    }
}
class BlockingAdmissionWorkers final : public Workers {
public:
    std::mutex gate_mutex;
    std::condition_variable gate_changed;
    bool entered = false, released = false;
    bool wait_entered() { std::unique_lock<std::mutex> lock(gate_mutex); return gate_changed.wait_for(lock, 3s, [&] { return entered; }); }
    void release() { { std::lock_guard<std::mutex> lock(gate_mutex); released = true; } gate_changed.notify_all(); }
protected:
    void post_impl(std::function<void()> task) override {
        { std::unique_lock<std::mutex> lock(gate_mutex); entered = true; gate_changed.notify_all(); gate_changed.wait(lock, [&] { return released; }); }
        Workers::post_impl(std::move(task));
    }
};
void fixed_capacity_admission_fails_without_waiting_for_consumer() {
    auto workers = std::make_shared<BlockingAdmissionWorkers>();
    auto repository = std::make_shared<FakeRepository>();
    auto router = std::make_shared<router::StaticShardRouter>(std::vector<std::pair<std::string, int>>{}, 0,
        std::vector<std::shared_ptr<pr::DBPool>>{}, std::vector<std::shared_ptr<pr::storage::IStorageProvider>>{});
    auto queue = std::make_unique<PersistentQueue>(router, workers, repository); queue->set_pressure_config({0, 0, 0});
    auto make = [](uint64_t id) { auto value = std::make_unique<::mail>(); value->id = id; return value; };
    auto first = queue->submit_owned_mail(make(1)); assert(first.accepted && workers->wait_entered());
    for (uint64_t id = 2; id < 16386; ++id) assert(queue->submit_owned_mail(make(id)).accepted);
    assert(queue->queue_size() == 16384 && queue->inflight_count() == 16385);
    const auto started = std::chrono::steady_clock::now(); auto rejected = queue->submit_owned_mail(make(20000));
    assert(!rejected.accepted && rejected.rejected_mail && rejected.error == "persistent queue is full");
    assert(std::chrono::steady_clock::now() - started < 1s && queue->queue_size() == 16384);
    queue->shutdown(); workers->release(); assert(workers->wait_tasks()); workers->drain(); queue.reset();
    assert(first.ticket.status == PersistStatus::CANCELLED && !repository->persists);
}
} // namespace
int main() {
    Logger::get_instance().set_handler({});
    trace_reports_missing_marks_and_finishes_once(); trace_reaches_sql_repository_and_classifies_retry();
    batch_failure_does_not_erase_by_id_and_retains_uncertain_bodies();
    committed_result_survives_cancel_shutdown_and_postcommit_exception(); cleanup_is_deferred_and_keeps_distinct_terminal_outcomes();
    split_cleanup_uses_only_the_exclusive_root_on_the_write_shard(); uncertain_split_commit_never_erases_objects_or_rows();
    snapshots_and_repository_replacement_do_not_change_inflight_work(); cancellation_pressure_and_scheduling_exceptions_finish_once();
    fixed_capacity_admission_fails_without_waiting_for_consumer();
    std::cout << "PersistentQueue contracts passed\n";
}
