#undef NDEBUG
#include "mail_system/back/repository/persistence_repository.h"
#if defined(BOOST_VERSION) || defined(MYSQL_VERSION_ID)
#error "Persistence contracts must not expose concrete queue/database SDK headers"
#endif
#include "mail_system/back/diagnostics/smtp_pipeline_trace.h"
#include "mail_system/back/router/static_shard_router.h"
#include "mock_db_pool.h"
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace mail_system;
using namespace mail_system::repository;
const pr::DBErrorSnapshot deadlock{pr::DBErrorBackend::mysql, 1213, "40001"};
const pr::DBErrorSnapshot lock_wait_timeout{pr::DBErrorBackend::mysql, 1205, "HY000"};
const pr::DBErrorSnapshot connection_lost{pr::DBErrorBackend::mysql, 2013, "HY000"};
void expect_db_failure(const std::optional<PersistenceDbFailure>& failure, const char* stage,
                       const pr::DBErrorSnapshot& expected) {
    assert(failure && failure->stage == stage && failure->error.backend == expected.backend);
    assert(failure->error.native_code == expected.native_code && failure->error.sqlstate == expected.sqlstate);
}
std::shared_ptr<test::MockDbResult> rows(std::vector<std::map<std::string, std::string>> value = {}) {
    return std::make_shared<test::MockDbResult>(std::move(value));
}
struct ControlledConnection final : test::MockDbConnection {
    pr::ExecuteCallback begin_callback, commit_callback, rollback_callback;
    int begins = 0, commits = 0, rollbacks = 0, connects = 0, disconnects = 0, sync_writes = 0;
    int fail_sync_write = 0, fail_sync_write_again = 0, throw_sync_write = 0;
    bool throw_query = false, throw_write = false, throw_rollback = false, sync_commit_ok = true, sync_rollback_ok = true;
    bool inline_transactions = false, throw_commit = false, throw_after_commit = false, reconnect_ok = true;
    bool use_inline_driver = false, defer_rollback = false, inline_rollback_active = false;
    std::function<void()> after_inline_rollback;
    std::optional<pr::DBErrorSnapshot> snapshot, sync_write_failure, sync_commit_failure, rollback_snapshot;
    std::vector<std::string> executed, queried;
    bool pending() const { return begin_callback || commit_callback || rollback_callback || has_pending_query() || has_pending_execute(); }
    Dialect dialect() const override { return Dialect::MySQL; }
    std::optional<pr::DBErrorSnapshot> last_error_snapshot() const override { return snapshot; }
    void async_begin_transaction(pr::ExecuteCallback cb) override {
        assert(!pending());
        if (use_inline_driver) { IDBConnection::async_begin_transaction(std::move(cb)); return; }
        ++begins;
        if (inline_transactions) cb(true); else begin_callback = std::move(cb);
    }
    void async_commit(pr::ExecuteCallback cb) override {
        assert(!pending());
        if (use_inline_driver) { IDBConnection::async_commit(std::move(cb)); return; }
        ++commits;
        if (throw_commit) throw std::runtime_error("commit status was lost");
        if (inline_transactions) { cb(true); if (throw_after_commit) throw std::runtime_error("commit driver threw after completion"); }
        else commit_callback = std::move(cb);
    }
    void async_rollback(pr::ExecuteCallback cb) override {
        assert(!pending());
        if (use_inline_driver && !defer_rollback) {
            assert(!inline_rollback_active);
            inline_rollback_active = true;
            IDBConnection::async_rollback(std::move(cb));
            if (after_inline_rollback) after_inline_rollback();
            inline_rollback_active = false;
            return;
        }
        ++rollbacks; snapshot = rollback_snapshot;
        if (throw_rollback) throw std::runtime_error("rollback start failed");
        rollback_callback = std::move(cb);
    }
    void async_query(const std::string& sql, pr::QueryCallback cb) override {
        assert(!pending()); if (throw_query) throw std::runtime_error("query start failed");
        if (use_inline_driver) IDBConnection::async_query(sql, std::move(cb));
        else MockDbConnection::async_query(sql, std::move(cb));
    }
    void async_query(const std::string& sql, const std::vector<std::string>& params, pr::QueryCallback cb) override {
        assert(!pending()); if (throw_query) throw std::runtime_error("query start failed");
        if (use_inline_driver) IDBConnection::async_query(sql, params, std::move(cb));
        else MockDbConnection::async_query(sql, params, std::move(cb));
    }
    void async_execute(const std::string& sql, pr::ExecuteCallback cb) override {
        assert(!pending()); if (throw_write) throw std::runtime_error("write start failed");
        if (use_inline_driver) IDBConnection::async_execute(sql, std::move(cb));
        else MockDbConnection::async_execute(sql, std::move(cb));
    }
    void async_execute(const std::string& sql, const std::vector<std::string>& params, pr::ExecuteCallback cb) override {
        assert(!pending()); if (throw_write) throw std::runtime_error("write start failed");
        if (use_inline_driver) IDBConnection::async_execute(sql, params, std::move(cb));
        else MockDbConnection::async_execute(sql, params, std::move(cb));
    }
    // A moved-from std::function can retain its small callable in libc++.
    // Clear the pending slot before a continuation starts its next operation.
    void fire_begin(bool ok = true) {
        auto cb = std::exchange(begin_callback, pr::ExecuteCallback{});
        snapshot.reset(); assert(cb && !pending()); cb(ok);
    }
    void fire_commit(bool ok = true, std::optional<pr::DBErrorSnapshot> error = {}) {
        auto cb = std::exchange(commit_callback, pr::ExecuteCallback{});
        snapshot = std::move(error); assert(cb && !pending()); cb(ok);
    }
    void fire_execute(bool ok, std::optional<pr::DBErrorSnapshot> error = {}) {
        snapshot = std::move(error); MockDbConnection::fire_execute(ok);
    }
    void fire_query(std::shared_ptr<pr::IDBResult> result, std::optional<pr::DBErrorSnapshot> error = {}) {
        snapshot = std::move(error); MockDbConnection::fire_query(std::move(result));
    }
    void fire_rollback(bool ok = true) {
        auto cb = std::exchange(rollback_callback, pr::ExecuteCallback{});
        assert(cb && !pending()); cb(ok);
    }
    std::shared_ptr<pr::IDBResult> query(const std::string& sql) override {
        if (use_inline_driver) { queried.push_back(sql); snapshot.reset(); }
        return MockDbConnection::query(sql);
    }
    std::shared_ptr<pr::IDBResult> query(const std::string& sql, const std::vector<std::string>& params) override {
        if (use_inline_driver) { queried.push_back(sql); snapshot.reset(); }
        return MockDbConnection::query(sql, params);
    }
    bool execute(const std::string& sql) override {
        assert(!pending()); executed.push_back(sql); ++sync_writes;
        if (throw_sync_write == sync_writes) throw std::runtime_error("sync write failed");
        if (fail_sync_write == sync_writes || fail_sync_write_again == sync_writes) {
            snapshot = sync_write_failure;
            return false;
        }
        snapshot.reset(); return true;
    }
    bool execute(const std::string& sql, const std::vector<std::string>& params) override {
        return use_inline_driver ? execute(sql) : MockDbConnection::execute(sql, params);
    }
    bool begin_transaction() override { ++begins; snapshot.reset(); return true; }
    bool commit() override {
        ++commits; snapshot = sync_commit_ok ? std::nullopt : sync_commit_failure;
        return sync_commit_ok;
    }
    bool rollback() override {
        ++rollbacks; snapshot = rollback_snapshot;
        if (throw_rollback) throw std::runtime_error("sync rollback failed");
        return sync_rollback_ok;
    }
    bool connect() override { assert(!is_connected()); ++connects; return reconnect_ok && MockDbConnection::connect(); }
    void disconnect() override { ++disconnects; snapshot.reset(); MockDbConnection::disconnect(); }
};
struct Pool final : pr::DBPool {
    std::shared_ptr<ControlledConnection> db = std::make_shared<ControlledConnection>();
    std::shared_ptr<std::vector<std::string>> events;
    int active = 0, checkouts = 0, returns = 0;
    explicit Pool(std::shared_ptr<std::vector<std::string>> value = std::make_shared<std::vector<std::string>>()) : events(std::move(value)) {}
    ~Pool() override { events->push_back("destroy"); }
    size_t get_pool_size() const override { return 1; }
    size_t get_available_connections() const override { return active ? 0 : 1; }
    size_t get_max_pool_size() const override { return 1; }
    size_t get_active_connections() const override { return static_cast<size_t>(active); }
    void close() override {}
    std::shared_ptr<pr::IDBConnection> get_connection() override {
        assert(!active && !db->inline_rollback_active);
        ++active; ++checkouts; return db;
    }
    void release_connection(std::shared_ptr<pr::IDBConnection>) override {
        assert(active == 1 && !db->pending() && !db->inline_rollback_active);
        --active; ++returns; events->push_back("return");
    }
protected:
    void initialize_pool() override {}
    std::shared_ptr<pr::IDBConnection> create_connection() override { return db; }
};
std::shared_ptr<router::StaticShardRouter> router_for(std::vector<std::shared_ptr<pr::DBPool>> pools) {
    return std::make_shared<router::StaticShardRouter>(std::vector<std::pair<std::string, int>>{{"local.test", 1}}, 0,
        std::move(pools), std::vector<std::shared_ptr<pr::storage::IStorageProvider>>{});
}
std::shared_ptr<::mail> message() {
    auto value = std::make_shared<::mail>(); value->id = 51; value->from = "sender@origin.test";
    value->to = {"recipient@remote.test"}; value->ids = {91}; value->subject = "probe";
    value->send_time = 10; value->body_path = "opaque/body/51"; return value;
}
struct Fixture {
    std::shared_ptr<Pool> pool = std::make_shared<Pool>();
    std::shared_ptr<ControlledConnection> db = pool->db;
    std::shared_ptr<router::StaticShardRouter> router = router_for({pool});
    std::shared_ptr<IPersistenceRepository> repository = make_sql_persistence_repository(router);
    std::shared_ptr<::mail> mail = message();
    PersistenceRequest request{mail, {{"local.test"}, 13, {}, 0}};
    PersistenceResult output;
    int callbacks = 0;
    void start(bool require_active_lease = true) {
        repository->persist_async(request, [this, require_active_lease](PersistenceResult result) {
            output = std::move(result); ++callbacks;
            if (require_active_lease) assert(pool->active == 1);
        });
    }
    void metadata() { db->fire_begin(); db->fire_execute(true); db->fire_execute(true); }
    void outbox(uint64_t id = 501) { db->fire_execute(true); db->fire_query(rows({{{"id", std::to_string(id)}}})); }
};
void success_snapshots_and_commit_boundary() {
    Fixture f; f.mail->attachments.push_back({}); f.mail->attachments[0].filename = "probe.bin";
    f.mail->attachments[0].filepath = "opaque/attachment"; f.start();
    f.request.options.local_domains = {"changed.test"}; f.request.options.max_attempts = 99;
    f.metadata(); assert(f.db->last_query_sql().find("INSERT INTO attachments") == 0);
    f.db->fire_execute(true); assert(f.db->last_query_sql().find("INSERT INTO mail_outbox") == 0);
    assert(f.db->last_query_sql().find(", 0, 0, 13, NOW()") != std::string::npos);
    f.outbox(); assert(f.db->commit_callback && !f.callbacks && f.pool->active == 1);
    f.db->fire_commit();
    assert(f.callbacks == 1 && f.output.disposition == PersistenceDisposition::committed && f.output.transaction == PersistenceTransaction::committed);
    assert(!f.output.db_failure);
    assert(f.output.outbox_records.size() == 1 && f.output.outbox_records[0].id == 501 && f.output.outbox_records[0].max_attempts == 13);
    assert(f.output.outbox_records[0].body_path == "opaque/body/51" && f.pool->returns == 1);
}
void async_inbox_holds_lease_and_blocks_continuation_until_callback() {
    for (bool ok : {false, true}) {
        Fixture f;
        f.repository = make_sql_persistence_repository(f.router, true);
        f.request.trace = std::make_shared<diagnostics::SmtpPipelineTrace>();
        f.mail->to = {"recip'ient@local.test"};
        f.mail->attachments.push_back({});
        f.db->rollback_snapshot = connection_lost;
        f.start(); f.metadata();
        assert(f.db->has_pending_execute() && !f.db->sync_writes && !f.db->commits && !f.callbacks);
        assert(f.pool->active == 1 && f.pool->checkouts == 1);
        assert(f.db->last_query_sql() == "INSERT INTO mail_mailbox (mail_id, mailbox_id, user_id) "
            "SELECT ?, mb.id, u.id FROM users u JOIN mailboxes mb ON mb.user_id = u.id AND mb.box_type = 1 "
            "WHERE u.mail_address = ? ON DUPLICATE KEY UPDATE id = mail_mailbox.id");
        assert((f.db->last_query_params() == std::vector<std::string>{"51", f.mail->to.front()}));
        // Release on the dispatching thread, but after async_execute returned.
        if (ok) {
            f.db->fire_execute(true);
            assert(f.db->last_query_sql().find("INSERT INTO attachments") == 0 && !f.db->commits && !f.callbacks);
            f.db->fire_execute(true);
            assert(f.db->commit_callback && !f.callbacks && f.pool->active == 1);
            f.db->fire_commit();
            assert(f.output.transaction == PersistenceTransaction::committed);
        } else {
            f.db->fire_execute(false, deadlock);
            assert(f.db->rollback_callback && !f.db->commits && !f.callbacks);
            f.db->fire_rollback();
            assert(f.output.transaction == PersistenceTransaction::rolled_back);
            expect_db_failure(f.output.db_failure, "insert_recipient_mailbox", deadlock);
        }
        assert(f.callbacks == 1 && f.pool->checkouts == 1 && f.pool->returns == 1);
        assert(f.request.trace->finish_line().find(" deferred_mailbox=1") != std::string::npos);
    }
}
void async_inbox_inline_deadlock_retries_without_deferred_evidence() {
    Fixture f;
    f.repository = make_sql_persistence_repository(f.router, true);
    f.request.trace = std::make_shared<diagnostics::SmtpPipelineTrace>();
    f.mail->to = {"recipient@local.test"};
    f.db->use_inline_driver = true;
    f.db->fail_sync_write = 3; // Metadata, recipients, inbox.
    f.db->sync_write_failure = deadlock;
    f.db->rollback_snapshot = connection_lost;
    f.start();
    assert(f.callbacks == 1 && f.output.success());
    assert(f.pool->checkouts == 2 && f.pool->returns == 2 && f.db->rollbacks == 1 && f.db->commits == 1);
    const auto line = f.request.trace->finish_line();
    assert(line.find(" retry=1 ") != std::string::npos && line.find(" deferred_mailbox=0") != std::string::npos);
}
void reserved_rows_describe_the_legacy_database_values() {
    Fixture f; f.request.options.reserve_owner = "local-worker"; f.request.options.reserve_lease_seconds = 90;
    f.start(); f.metadata();
    assert(f.db->last_query_sql().find("0, 1, 8, NOW()") != std::string::npos);
    assert(f.db->last_query_sql().find("local-worker") != std::string::npos);
    f.outbox(); f.db->fire_commit();
    assert(f.output.outbox_records.size() == 1 && f.output.outbox_records[0].attempt_count == 1 && f.output.outbox_records[0].max_attempts == 8);
}
void rollback_completion_and_connection_quarantine() {
    for (int failure = 0; failure != 4; ++failure) {
        Fixture f; f.start(); f.db->fire_begin();
        f.db->throw_rollback = failure == 2;
        if (failure == 1 || failure == 2) f.db->rollback_snapshot = connection_lost;
        if (failure < 2) f.db->fire_execute(false, deadlock);
        else f.db->fire_execute(false);
        if (failure != 2) {
            assert(!f.callbacks && f.db->rollback_callback && f.pool->active == 1);
            f.db->fire_rollback(failure != 1);
        }
        assert(f.callbacks == 1 && !f.output.success() && f.output.outbox_records.empty());
        if (failure < 2) expect_db_failure(f.output.db_failure, "insert_mail_metadata", deadlock);
        else assert(!f.output.db_failure);
        const bool rollback_ok = failure != 1 && failure != 2;
        assert(f.output.transaction == (rollback_ok ? PersistenceTransaction::rolled_back : PersistenceTransaction::rollback_failed));
        assert(f.db->disconnects == (rollback_ok ? 0 : 1) && f.pool->checkouts == 1 && f.pool->returns == 1);
    }
    Fixture commit; commit.start(); commit.metadata(); commit.outbox(); commit.db->fire_commit(false, connection_lost);
    assert(!commit.callbacks && commit.db->rollback_callback); commit.db->fire_rollback(true);
    assert(commit.callbacks == 1 && !commit.output.success() && commit.output.outbox_records.empty());
    expect_db_failure(commit.output.db_failure, "commit", connection_lost);
    Fixture begin; begin.start(); begin.db->fire_begin(false);
    assert(begin.callbacks == 1 && begin.db->rollbacks == 0 && begin.output.transaction == PersistenceTransaction::not_started);
}
void inline_deadlock_retries_with_a_fresh_lease_and_attempt() {
    Fixture f;
    auto other_pool = std::make_shared<Pool>();
    f.repository = make_sql_persistence_repository(router_for({other_pool, f.pool}));
    f.mail->from = "sender@local.test";
    f.mail->source_message_id = "<retry@test>";
    f.mail->body_path = "mail-split-v1/51/this-attempt";
    f.mail->to.push_back("second@remote.test"); f.mail->ids.push_back(92);
    f.db->use_inline_driver = true;
    f.db->fail_sync_write = 4; // Second outbox INSERT, after the first ID was recorded.
    f.db->sync_write_failure = deadlock;
    f.db->rollback_snapshot = connection_lost;
    f.db->after_inline_rollback = [&] {
        // The rollback continuation has run, but its driver's call is still on
        // the stack. Even in a single-slot pool, the old lease must still be held.
        assert(f.pool->active == 1 && f.pool->checkouts == 1 && !f.pool->returns && !f.callbacks);
    };
    f.db->push_sync_result(rows()); // First dedup miss.
    f.db->push_sync_result(rows({{{"id", "501"}}}));
    f.db->push_sync_result(rows()); // Retry dedup miss.
    f.db->push_sync_result(rows({{{"id", "601"}}}));
    f.db->push_sync_result(rows({{{"id", "602"}}}));
    f.start(false);
    assert(f.pool->checkouts == 2 && f.pool->returns == 2 && !f.pool->active && !other_pool->checkouts);
    assert(f.db->begins == 2 && f.db->rollbacks == 1 && f.db->commits == 1 && !f.db->disconnects);
    const auto& queries = f.db->queried;
    assert(queries.size() == 5 && queries[0] == queries[2] && queries[0].find("<retry@test>") != std::string::npos);
    assert(queries[1] == "SELECT LAST_INSERT_ID() AS id" && queries[1] == queries[3] && queries[1] == queries[4]);
    const auto& writes = f.db->executed;
    assert(writes.size() == 8 && writes[0].find("VALUES (51, 'probe', 'mail-split-v1/51/this-attempt'") != std::string::npos);
    for (size_t i = 0; i < 4; ++i) assert(writes[i] == writes[i + 4]);
    assert(f.callbacks == 1 && f.output.disposition == PersistenceDisposition::committed);
    assert(f.output.transaction == PersistenceTransaction::committed && f.output.source_shard == 1 && !f.output.db_failure);
    const auto& outbox = f.output.outbox_records;
    assert(outbox.size() == 2 && outbox[0].id == 601 && outbox[1].id == 602);
    for (size_t i = 0; i < outbox.size(); ++i) {
        assert(outbox[i].mail_id == f.mail->id && outbox[i].body_path == f.mail->body_path);
        assert(outbox[i].recipient == f.mail->to[i]);
    }
}
void inline_retry_is_bounded_and_respects_cancellation() {
    Fixture twice;
    twice.db->use_inline_driver = true;
    twice.db->fail_sync_write = 1; twice.db->fail_sync_write_again = 3;
    twice.db->sync_write_failure = deadlock; twice.db->rollback_snapshot = connection_lost;
    twice.start(false);
    assert(twice.pool->checkouts == 2 && twice.pool->returns == 2);
    assert(twice.db->begins == 2 && twice.db->rollbacks == 2 && !twice.db->commits && !twice.db->disconnects);
    assert(twice.callbacks == 1 && twice.output.transaction == PersistenceTransaction::rolled_back);
    assert(!twice.output.success() && twice.output.outbox_records.empty());
    expect_db_failure(twice.output.db_failure, "insert_mail_recipients", deadlock);

    Fixture cancelled;
    bool cancel_retry = false;
    cancelled.request.retry_cancelled = [&] { return cancel_retry; };
    cancelled.db->use_inline_driver = true;
    cancelled.db->fail_sync_write = 1;
    cancelled.db->sync_write_failure = deadlock; cancelled.db->rollback_snapshot = connection_lost;
    cancelled.db->after_inline_rollback = [&] { cancel_retry = true; };
    cancelled.start(false);
    assert(cancelled.pool->checkouts == 1 && cancelled.pool->returns == 1);
    assert(cancelled.db->begins == 1 && cancelled.db->rollbacks == 1 && !cancelled.db->commits);
    assert(cancelled.callbacks == 1 && !cancelled.output.success() && cancelled.output.outbox_records.empty());
    assert(cancelled.output.transaction == PersistenceTransaction::rolled_back);
    expect_db_failure(cancelled.output.db_failure, "insert_mail_metadata", deadlock);
}
void non_retryable_inline_failures_preserve_the_original_snapshot() {
    for (bool rollback_ok : {false, true}) {
        Fixture f;
        const auto& error = rollback_ok ? lock_wait_timeout : deadlock;
        f.db->use_inline_driver = true; f.db->fail_sync_write = 1;
        f.db->sync_write_failure = error; f.db->rollback_snapshot = connection_lost; f.db->sync_rollback_ok = rollback_ok;
        f.start();
        assert(f.pool->checkouts == 1 && f.pool->returns == 1 && f.db->rollbacks == 1 && !f.db->commits);
        assert(f.callbacks == 1 && !f.output.success() && f.output.outbox_records.empty());
        assert(f.output.transaction == (rollback_ok ? PersistenceTransaction::rolled_back : PersistenceTransaction::rollback_failed));
        assert(f.db->disconnects == (rollback_ok ? 0 : 1));
        expect_db_failure(f.output.db_failure, "insert_mail_metadata", error);
    }
    for (int mode : {0, 1, 2}) {
        Fixture f;
        const bool split = mode == 1;
        if (split) f.mail->body_path = "mail-split-v1/51/this-attempt";
        f.request.options.require_confirmed_commit = mode == 2;
        f.db->use_inline_driver = true; f.db->sync_commit_ok = false;
        f.db->sync_commit_failure = deadlock; f.db->rollback_snapshot = connection_lost;
        f.db->push_sync_result(rows({{{"id", "501"}}}));
        f.start();
        assert(f.pool->checkouts == 1 && f.pool->returns == 1 && f.db->commits == 1);
        assert(f.callbacks == 1 && !f.output.success() && f.output.outbox_records.empty());
        assert(f.output.transaction == (mode ? PersistenceTransaction::commit_uncertain : PersistenceTransaction::rolled_back));
        assert(f.db->rollbacks == (mode ? 0 : 1));
        if (split) assert(f.db->queried.back() == "SELECT id, body_path FROM mails WHERE id = ?");
        if (mode == 2) assert(f.db->disconnects == 1 && f.db->connects == 0);
        expect_db_failure(f.output.db_failure, "commit", deadlock);
    }
}
void inline_deadlock_with_deferred_rollback_does_not_retry() {
    Fixture f;
    f.db->use_inline_driver = true; f.db->defer_rollback = true;
    f.db->fail_sync_write = 1; f.db->sync_write_failure = deadlock; f.db->rollback_snapshot = connection_lost;
    f.start();
    assert(f.db->rollback_callback && !f.callbacks && f.pool->active == 1 && !f.pool->returns);
    f.db->fire_rollback();
    assert(f.callbacks == 1 && !f.output.success() && f.output.transaction == PersistenceTransaction::rolled_back);
    assert(f.pool->checkouts == 1 && f.pool->returns == 1 && !f.db->commits);
    expect_db_failure(f.output.db_failure, "insert_mail_metadata", deadlock);
}
void split_commit_failure_requires_a_fresh_exact_database_match() {
    for (int scenario = 0; scenario != 7; ++scenario) {
        Fixture f;
        f.mail->body_path = "mail-split-v1/51/this-attempt";
        f.db->throw_commit = scenario == 1;
        f.db->reconnect_ok = scenario != 6;
        f.start(); f.metadata(); f.outbox();
        if (!f.db->throw_commit) {
            assert(!f.callbacks && f.db->commit_callback);
            f.db->fire_commit(false, connection_lost);
        }
        assert(f.db->disconnects == 1 && f.db->connects == 1 && f.db->rollbacks == 0);
        if (f.db->reconnect_ok) {
            assert(!f.callbacks && f.db->has_pending_query() && f.pool->checkouts == 1);
            assert(f.db->last_query_sql() == "SELECT id, body_path FROM mails WHERE id = ?");
            assert(f.db->last_query_params() == std::vector<std::string>{"51"});
            if (scenario == 4) f.db->fire_query(rows());
            else if (scenario == 5) f.db->fire_query(nullptr, deadlock);
            else f.db->fire_query(rows({{{"id", scenario == 2 ? "52" : "51"},
                                        {"body_path", scenario == 3 ? "mail-split-v1/51/old-attempt" : f.mail->body_path}}}));
        }
        const bool committed = scenario < 2;
        assert(f.callbacks == 1 && f.pool->returns == 1 && f.output.success() == committed);
        assert(f.output.transaction == (committed ? PersistenceTransaction::committed : PersistenceTransaction::commit_uncertain));
        if (committed) {
            assert(f.output.outbox_records.size() == 1 && f.output.outbox_records[0].body_path == f.mail->body_path);
            assert(!f.output.db_failure);
        } else {
            assert(f.output.outbox_records.empty() && !f.output.error.empty());
            expect_db_failure(f.output.db_failure, "commit", connection_lost);
        }
    }
    Fixture known_failure;
    known_failure.mail->body_path = "mail-split-v1/51/this-attempt";
    known_failure.start(); known_failure.db->fire_begin(); known_failure.db->fire_execute(false);
    assert(known_failure.db->rollbacks == 1 && !known_failure.db->commits);
    known_failure.db->fire_rollback();
    assert(!known_failure.output.success() && known_failure.output.transaction == PersistenceTransaction::rolled_back);
}
void dedup_and_file_only_are_distinct_successes() {
    Fixture f; f.mail->source_message_id = "<source@test>"; f.mail->to.push_back("second@remote.test"); f.mail->ids.push_back(92); f.start();
    assert(f.db->last_query_sql().find("source_message_id") != std::string::npos && !f.db->begin_callback);
    f.db->fire_query(rows({{{"mail_id", "old"}}})); assert(!f.callbacks && f.db->has_pending_query());
    f.db->fire_query(rows({{{"mail_id", "old"}}}));
    assert(f.callbacks == 1 && f.output.disposition == PersistenceDisposition::deduplicated && f.db->begins == 0 && f.output.outbox_records.empty());
    Fixture miss; miss.mail->source_message_id = "<new@test>"; miss.start(); miss.db->fire_query(nullptr, deadlock);
    assert(miss.db->begin_callback); miss.db->fire_begin(false); assert(!miss.output.success() && !miss.output.db_failure);
    auto repository = make_sql_persistence_repository({}); int calls = 0;
    repository->persist_async({message(), {}}, [&](PersistenceResult result) { assert(result.disposition == PersistenceDisposition::file_only && result.outbox_records.empty()); ++calls; });
    repository->persist_async({}, [&](PersistenceResult result) { assert(!result.success()); ++calls; });
    assert(calls == 2);
}
void spool_never_accepts_file_only_or_mock_mysql() {
    Fixture f;
    f.mail->to = {"recipient@local.test"};
    int verifies = 0;
    f.request.inbound_spool = InboundSpoolReplay{std::string(32, 'a'), 1, std::string(64, 'b'),
        {{f.mail->to.front(), 41, 7, 8}}, [&] { ++verifies; return true; }};
    const InboundSpoolWriterIdentity claimed{"test", "00000000-0000-4000-8000-0123456789ab"};
    int callbacks = 0;
    for (const auto& repository : {make_sql_persistence_repository({}, false, claimed), f.repository,
                                   make_sql_persistence_repository(f.router, false, claimed)}) {
        repository->persist_async(f.request, [&](PersistenceResult result) {
            ++callbacks;
            assert(!result.success() && result.inbound_spool == InboundSpoolDisposition::retry);
            assert(!result.spool_replayed && result.transaction == PersistenceTransaction::not_started);
            assert(result.outbox_records.empty());
        });
        assert(repository->persist_recipient_copies(f.request, -1).empty());
    }
    bool rejected = false;
    try { (void)check_inbound_spool_database(*f.pool, claimed.schema_name); }
    catch (const std::runtime_error&) { rejected = true; }
    assert(rejected && callbacks == 3 && verifies == 0 && f.pool->checkouts == 0 && !f.db->pending());
}
void sent_and_mapping_failures_rollback() {
    for (int failure = 0; failure != 3; ++failure) {
        Fixture f; f.mail->save_sent_copy = true; f.start(); f.metadata();
        assert((f.db->last_query_params() == std::vector<std::string>{"sender@origin.test"}));
        if (failure == 1) f.db->fire_query(nullptr, deadlock);
        else {
            f.db->fire_query(rows({{{"mailbox_id", "7"}, {"user_id", "41"}}}));
            assert((f.db->last_query_params() == std::vector<std::string>{"51", "7", "41"}));
            f.db->fire_execute(failure != 2);
        }
        if (failure) { assert(f.db->rollback_callback && !f.callbacks); f.db->fire_rollback(); assert(!f.output.success()); }
        else { f.outbox(); f.db->fire_commit(); assert(f.output.success()); }
        if (failure == 1) expect_db_failure(f.output.db_failure, "select_sent_mailbox", deadlock);
        else assert(!f.output.db_failure);
    }
    for (const auto& invalid : std::vector<std::shared_ptr<pr::IDBResult>>{nullptr, rows(), rows({{{"id", "junk"}}})}) {
        Fixture f; f.start(); f.metadata(); f.db->fire_execute(true); f.db->fire_query(invalid, deadlock);
        assert(f.db->rollback_callback && !f.callbacks); f.db->fire_rollback(); assert(!f.output.success());
        // Only a failed query, not an existing result with unusable data, can
        // make the connection snapshot the cause of this failure.
        if (!invalid) expect_db_failure(f.output.db_failure, "select_last_insert_id", deadlock);
        else assert(!f.output.db_failure);
    }
    Fixture throwing; throwing.start(); throwing.db->fire_begin(); throwing.db->throw_write = true;
    throwing.db->fire_execute(true); assert(throwing.db->rollback_callback);
    throwing.db->fire_rollback(); assert(!throwing.output.success() && throwing.callbacks == 1);
}
class ThrowingResult final : public test::MockDbResult {
public:
    size_t get_row_count() const override { throw std::runtime_error("mapping failed"); }
};
void delayed_driver_and_mapping_exceptions_finish_once() {
    {
        Fixture f; f.start(); f.metadata(); f.db->throw_query = true; f.db->fire_execute(true);
        assert(f.db->rollback_callback && !f.callbacks); f.db->fire_rollback();
        assert(f.callbacks == 1 && !f.output.success());
    }
    for (bool sent : {false, true}) {
        Fixture f; f.mail->save_sent_copy = sent; f.start(); f.metadata();
        if (!sent) f.db->fire_execute(true);
        f.db->fire_query(std::make_shared<ThrowingResult>(), deadlock);
        assert(f.db->rollback_callback && !f.callbacks); f.db->fire_rollback();
        assert(f.callbacks == 1 && !f.output.success() && !f.output.db_failure);
    }
    {
        Fixture f; f.mail->ids.clear(); f.start(); f.db->fire_begin();
        assert(f.db->rollback_callback && !f.db->has_pending_execute()); f.db->fire_rollback();
        assert(!f.output.success());
    }
    {
        Fixture f; f.mail->to = {"recipient@local.test"}; f.db->fail_sync_write = 1; f.db->sync_write_failure = deadlock;
        f.start(); f.metadata();
        assert(f.db->sync_writes == 1 && f.db->rollback_callback && !f.db->commit_callback && !f.callbacks);
        f.db->fire_rollback();
        assert(f.callbacks == 1 && !f.output.success() && f.output.transaction == PersistenceTransaction::rolled_back);
        expect_db_failure(f.output.db_failure, "insert_recipient_mailbox", deadlock);
    }
    {
        Fixture f; f.db->set_deferred(false); f.db->inline_transactions = true; f.db->throw_after_commit = true;
        f.db->push_sync_result(rows({{{"id", "401"}}})); f.start();
        assert(f.callbacks == 1 && f.output.disposition == PersistenceDisposition::committed && f.pool->returns == 1 && !f.db->rollbacks);
    }
}
void mail_pool_and_repository_survive_delayed_commit() {
    auto events = std::make_shared<std::vector<std::string>>(); auto pool = std::make_shared<Pool>(events); auto db = pool->db;
    std::weak_ptr<Pool> weak_pool = pool; auto value = message(); std::weak_ptr<::mail> weak_mail = value;
    auto router = router_for({pool}); auto repository = make_sql_persistence_repository(router); int calls = 0;
    repository->persist_async({value, {}}, [&](PersistenceResult result) {
        assert(result.success() && !weak_pool.expired() && !weak_mail.expired() && events->empty()); ++calls;
    });
    pool.reset(); value.reset(); router.reset(); repository.reset();
    db->fire_begin(); db->fire_execute(true); db->fire_execute(true); db->fire_execute(true);
    db->fire_query(rows({{{"id", "301"}}})); assert(!weak_pool.expired() && !calls);
    db->fire_commit();
    assert(calls == 1 && weak_pool.expired() && weak_mail.expired());
    assert((*events == std::vector<std::string>{"return", "destroy"}));
}
void split_recipient_copy_verifies_lost_commit_without_rolling_back_primary() {
    for (bool found : {false, true}) {
        auto source = std::make_shared<Pool>(); auto recipient = std::make_shared<Pool>();
        auto repository = make_sql_persistence_repository(router_for({source, recipient}));
        auto value = message(); value->to = {"recipient@local.test"}; value->body_path = "mail-split-v1/51/this-attempt";
        recipient->db->sync_commit_ok = false;
        recipient->db->sync_commit_failure = connection_lost;
        if (found) recipient->db->push_sync_result(rows({{{"id", "51"}, {"body_path", value->body_path}}}));
        const auto results = repository->persist_recipient_copies({value, {{"local.test"}, 8, {}, 0}}, 0);
        assert(results.size() == 1 && results[0].ok == found && results[0].shard == 1);
        assert(results[0].transaction == (found ? PersistenceTransaction::committed : PersistenceTransaction::commit_uncertain));
        if (found) assert(!results[0].db_failure);
        else expect_db_failure(results[0].db_failure, "commit", connection_lost);
        assert(!source->checkouts && recipient->returns == 1 && !recipient->db->rollbacks);
        assert(recipient->db->disconnects == 1 && recipient->db->connects == 1);
    }
}
void recipient_transactions_are_independent_and_cleanup_is_typed() {
    for (int failure = 0; failure != 6; ++failure) {
        auto source = std::make_shared<Pool>(); auto recipient = std::make_shared<Pool>(); auto router = router_for({source, recipient});
        auto repository = make_sql_persistence_repository(router); auto value = message(); value->to = {"recipient@local.test"};
        recipient->db->fail_sync_write = failure >= 1 && failure <= 3 ? failure : 0;
        recipient->db->sync_write_failure = deadlock;
        recipient->db->sync_commit_ok = failure != 4;
        recipient->db->sync_commit_failure = connection_lost;
        recipient->db->throw_sync_write = failure == 5 ? 2 : 0;
        recipient->db->sync_rollback_ok = failure != 5;
        if (!recipient->db->sync_rollback_ok) recipient->db->rollback_snapshot = connection_lost;
        const auto results = repository->persist_recipient_copies({value, {{"local.test"}, 8, {}, 0}}, 0);
        assert(results.size() == 1 && results[0].ok == !failure && results[0].shard == 1);
        const char* write_stages[] = {"insert_recipient_mail", "insert_recipient_relation", "insert_recipient_mailbox"};
        if (failure >= 1 && failure <= 3) expect_db_failure(results[0].db_failure, write_stages[failure - 1], deadlock);
        else if (failure == 4) expect_db_failure(results[0].db_failure, "commit", connection_lost);
        else assert(!results[0].db_failure);
        assert(source->checkouts == 0 && recipient->returns == 1);
        assert(recipient->db->rollbacks == (failure ? 1 : 0));
        if (failure == 5) assert(recipient->db->disconnects == 1 && results[0].transaction == PersistenceTransaction::rollback_failed);
    }
    auto pool = std::make_shared<Pool>(); auto repository = make_sql_persistence_repository(router_for({pool}));
    assert(repository->erase_metadata({0, {}, true}).ok && !pool->checkouts);
    pool->db->fail_sync_write = 1;
    const auto result = repository->erase_metadata({0, {51, 52}, true});
    assert(!result.ok && pool->db->executed.size() == 4 && pool->returns == 1);
    assert(pool->db->executed[2].find("51,52") != std::string::npos && pool->db->executed[3].find("51,52") != std::string::npos);
}
} // namespace
int main() {
    success_snapshots_and_commit_boundary(); reserved_rows_describe_the_legacy_database_values(); rollback_completion_and_connection_quarantine();
    inline_deadlock_retries_with_a_fresh_lease_and_attempt(); inline_retry_is_bounded_and_respects_cancellation();
    non_retryable_inline_failures_preserve_the_original_snapshot(); inline_deadlock_with_deferred_rollback_does_not_retry();
    split_commit_failure_requires_a_fresh_exact_database_match(); dedup_and_file_only_are_distinct_successes();
    spool_never_accepts_file_only_or_mock_mysql(); sent_and_mapping_failures_rollback();
    delayed_driver_and_mapping_exceptions_finish_once();
    async_inbox_holds_lease_and_blocks_continuation_until_callback();
    async_inbox_inline_deadlock_retries_without_deferred_evidence();
    mail_pool_and_repository_survive_delayed_commit(); split_recipient_copy_verifies_lost_commit_without_rolling_back_primary();
    recipient_transactions_are_independent_and_cleanup_is_typed();
    std::cout << "Persistence repository contracts passed\n";
}
