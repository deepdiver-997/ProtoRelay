#undef NDEBUG
#include "mail_system/back/repository/smtp_metadata_batch_repository.h"
#include "mail_system/back/diagnostics/smtp_pipeline_trace.h"
#include "mail_system/back/router/static_shard_router.h"
#include "mock_db_pool.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace mail_system;
using namespace mail_system::repository;
using namespace std::chrono_literals;

const pr::DBErrorSnapshot deadlock{pr::DBErrorBackend::mysql, 1213, "40001"};
const pr::DBErrorSnapshot timeout{pr::DBErrorBackend::mysql, 1205, "HY000"};
const pr::DBErrorSnapshot connection_lost{pr::DBErrorBackend::mysql, 2013, "HY000"};
const pr::DBErrorSnapshot unknown_deadlock{pr::DBErrorBackend::unknown, 1213, "40001"};

// One-shot handshake: timing is used only to bound a broken test, not to
// schedule arrivals or guess when a group is in flight.
struct Gate {
    std::promise<void> entered, release;
    std::future<void> seen = entered.get_future(), proceed = release.get_future();
    void hold() {
        entered.set_value();
        assert(proceed.wait_for(5s) == std::future_status::ready);
    }
    void wait() { assert(seen.wait_for(5s) == std::future_status::ready); }
    void open() { release.set_value(); }
};

struct Connection final : test::MockDbConnection {
    struct Transaction {
        std::vector<std::string> writes;
        bool commit = false, rollback = false;
    };
    std::vector<Transaction> transactions;
    std::vector<std::string> outside_transaction, queries;
    std::map<std::pair<std::size_t, std::size_t>, pr::DBErrorSnapshot> fail_write;
    std::pair<std::size_t, std::size_t> throw_write{0, 0};
    std::function<void(std::size_t)> on_commit, on_rollback;
    std::size_t fail_commit = 0, throw_commit = 0, fail_rollback = 0;
    std::size_t disconnects = 0;
    std::optional<pr::DBErrorSnapshot> snapshot;
    bool in_transaction = false;

    Dialect dialect() const override { return Dialect::MySQL; }
    std::optional<pr::DBErrorSnapshot> last_error_snapshot() const override { return snapshot; }
    bool begin_transaction() override {
        assert(!in_transaction);
        in_transaction = true;
        snapshot.reset();
        transactions.emplace_back();
        return true;
    }
    bool execute(const std::string& sql) override {
        if (!in_transaction) {
            outside_transaction.push_back(sql);
            return true;
        }
        auto& writes = transactions.back().writes;
        writes.push_back(sql);
        const auto step = std::make_pair(transactions.size(), writes.size());
        if (step == throw_write) {
            snapshot = deadlock; // Unproven/stale on the thrown operation.
            throw std::runtime_error("write threw");
        }
        const auto it = fail_write.find(step);
        if (it != fail_write.end()) {
            snapshot = it->second;
            if (snapshot->native_code == connection_lost.native_code) MockDbConnection::disconnect();
            return false;
        }
        snapshot.reset();
        return true;
    }
    bool commit() override {
        assert(in_transaction);
        const auto index = transactions.size();
        transactions.back().commit = true;
        if (on_commit) on_commit(index);
        if (throw_commit == index) throw std::runtime_error("missing COMMIT response");
        if (fail_commit == index) {
            snapshot = deadlock; // Even COMMIT errno 1213 must not retry.
            return false;
        }
        in_transaction = false;
        snapshot.reset();
        return true;
    }
    bool rollback() override {
        assert(in_transaction);
        const auto index = transactions.size();
        transactions.back().rollback = true;
        snapshot = connection_lost; // Overwrite the original driver error.
        if (on_rollback) on_rollback(index);
        if (fail_rollback == index) return false;
        in_transaction = false;
        return true;
    }
    void disconnect() override {
        in_transaction = false;
        ++disconnects;
        MockDbConnection::disconnect();
    }

    // The delegated repository may use the regular driver's inline async
    // wrappers; the lane itself must only use the synchronous transaction API.
    void async_begin_transaction(pr::ExecuteCallback cb) override { IDBConnection::async_begin_transaction(std::move(cb)); }
    void async_execute(const std::string& sql, pr::ExecuteCallback cb) override { IDBConnection::async_execute(sql, std::move(cb)); }
    void async_commit(pr::ExecuteCallback cb) override { IDBConnection::async_commit(std::move(cb)); }
    void async_rollback(pr::ExecuteCallback cb) override { IDBConnection::async_rollback(std::move(cb)); }
    void async_query(const std::string& sql, pr::QueryCallback cb) override { IDBConnection::async_query(sql, std::move(cb)); }
    std::shared_ptr<pr::IDBResult> query(const std::string& sql) override {
        queries.push_back(sql);
        if (sql == "SELECT LAST_INSERT_ID() AS id")
            return std::make_shared<test::MockDbResult>(std::vector<std::map<std::string, std::string>>{{{"id", "99"}}});
        return std::make_shared<test::MockDbResult>();
    }
};

struct Pool final : pr::DBPool {
    std::shared_ptr<Connection> db = std::make_shared<Connection>();
    std::function<void(std::size_t)> on_checkout;
    std::atomic<std::size_t> active{0}, checkouts{0}, returns{0};
    std::size_t get_pool_size() const override { return 1; }
    std::size_t get_available_connections() const override { return 1 - active.load(); }
    std::size_t get_max_pool_size() const override { return 1; }
    std::size_t get_active_connections() const override { return active.load(); }
    void close() override {}
    std::shared_ptr<pr::IDBConnection> get_connection() override {
        assert(active.fetch_add(1) == 0);
        const auto index = ++checkouts;
        assert(returns == index - 1); // Retry must return the old one-slot lease first.
        if (on_checkout) on_checkout(index);
        if (!db->is_connected()) db->connect();
        return db;
    }
    void release_connection(std::shared_ptr<pr::IDBConnection> connection) override {
        assert(connection == db && !db->in_transaction && active.fetch_sub(1) == 1);
        ++returns;
    }
protected:
    void initialize_pool() override {}
    std::shared_ptr<pr::IDBConnection> create_connection() override { return db; }
};

std::shared_ptr<::mail> mail_for(std::size_t id) {
    auto m = std::make_shared<::mail>();
    m->id = id;
    m->from = "sender@local.test";
    m->to = {"recipient@LOCAL.TEST"};
    m->ids = {1000 + id};
    m->body_path = "/fixture/mail/" + std::to_string(id);
    m->subject = "probe";
    m->send_time = 10;
    return m;
}

struct Reply {
    std::atomic<int> calls{0};
    std::promise<PersistenceResult> promise;
    std::thread::id thread;
};
struct Call {
    std::shared_ptr<Reply> reply;
    std::future<PersistenceResult> future;
    PersistenceResult get() {
        assert(future.wait_for(5s) == std::future_status::ready);
        return future.get();
    }
    void assert_once() const { assert(reply->calls == 1); }
};

struct Fixture {
    std::shared_ptr<Pool> pool = std::make_shared<Pool>();
    std::shared_ptr<Connection> db = pool->db;
    std::shared_ptr<IPersistenceRepository> repo;

    explicit Fixture(std::size_t max_records, bool multi_row = false) {
        auto shard_router = std::make_shared<router::StaticShardRouter>(
            std::vector<std::pair<std::string, int>>{}, 0, std::vector<std::shared_ptr<pr::DBPool>>{pool},
            std::vector<std::shared_ptr<pr::storage::IStorageProvider>>{});
        repo = make_smtp_metadata_batch_repository(std::move(shard_router), max_records, multi_row);
    }
    Call submit(std::shared_ptr<const ::mail> message, std::function<bool()> cancelled = {},
                std::shared_ptr<diagnostics::SmtpPipelineTrace> trace = {},
                bool require_released_lease = true, bool throw_observer = false) {
        auto reply = std::make_shared<Reply>();
        Call call{reply, reply->promise.get_future()};
        repo->persist_async({std::move(message), {{"Local.Test"}, 8, {}, 0}, std::move(cancelled), std::move(trace)},
            [reply, pool = pool, require_released_lease, throw_observer](PersistenceResult result) {
                assert(reply->calls.fetch_add(1) == 0);
                if (require_released_lease) assert(!pool->active && pool->checkouts == pool->returns);
                reply->thread = std::this_thread::get_id();
                reply->promise.set_value(std::move(result));
                if (throw_observer) throw std::runtime_error("test observer threw");
            });
        return call;
    }
    Call seed(Gate& gate) {
        db->on_commit = [&gate](std::size_t index) { if (index == 1) gate.hold(); };
        auto call = submit(mail_for(1));
        gate.wait();
        assert(call.reply->calls == 0);
        return call;
    }
};

void expect(PersistenceResult result, PersistenceTransaction transaction) {
    assert(result.batch_publication && result.source_shard == 0 && result.transaction == transaction);
    assert(result.outbox_records.empty());
    if (transaction == PersistenceTransaction::committed) {
        assert(result.disposition == PersistenceDisposition::committed && result.error.empty() && !result.db_failure);
    } else {
        assert(result.disposition == PersistenceDisposition::failed && !result.error.empty());
    }
}

void expect_failure(const PersistenceResult& result, const pr::DBErrorSnapshot& snapshot, const char* stage) {
    assert(result.db_failure && result.db_failure->stage == stage);
    const auto& error = result.db_failure->error;
    assert(error.backend == snapshot.backend && error.native_code == snapshot.native_code && error.sqlstate == snapshot.sqlstate);
}

void assert_member_sql(const std::vector<std::string>& writes, std::size_t offset, std::size_t id) {
    assert(writes.at(offset).find("INSERT INTO mails (id, subject, body_path, send_time) VALUES (" +
        std::to_string(id) + ", 'probe', '/fixture/mail/" + std::to_string(id) + "', FROM_UNIXTIME(10))") == 0);
    assert(writes.at(offset + 1) == "INSERT INTO mail_recipients (id, mail_id, sender, recipient, status, source_message_id) VALUES (" +
        std::to_string(1000 + id) + ", " + std::to_string(id) + ", 'sender@local.test', 'recipient@LOCAL.TEST', 1, '');");
    assert(writes.at(offset + 2).find("SELECT " + std::to_string(id) + ", mb.id, u.id") != std::string::npos);
    assert(writes.at(offset + 2).find("mb.box_type = 1") != std::string::npos);
}

void size_limit_and_oldest_flush() {
    for (const std::size_t max : {1, 4, 8}) {
        Gate gate;
        Fixture f(max);
        auto seed = f.seed(gate); // A single submission must flush without another arrival.
        std::vector<Call> waiting;
        for (std::size_t i = 0; i < 2 * max + 1; ++i) waiting.push_back(f.submit(mail_for(2 + i)));
        gate.open();
        expect(seed.get(), PersistenceTransaction::committed);
        for (auto& call : waiting) {
            expect(call.get(), PersistenceTransaction::committed);
            assert(call.reply->thread == seed.reply->thread && call.reply->thread != std::this_thread::get_id());
        }
        f.repo.reset();
        assert(f.pool->checkouts == 4 && f.pool->returns == 4);
        const std::vector<std::size_t> expected_sizes{1, max, max, 1};
        std::size_t id = 1;
        for (std::size_t i = 0; i < expected_sizes.size(); ++i) {
            const auto& t = f.db->transactions.at(i);
            assert(t.commit && !t.rollback && t.writes.size() == 3 * expected_sizes[i]);
            for (std::size_t j = 0; j < expected_sizes[i]; ++j) assert_member_sql(t.writes, j * 3, id++);
        }
        seed.assert_once();
        for (const auto& call : waiting) call.assert_once();
    }
    for (const std::size_t invalid : {0, 2, 9}) {
        try {
            (void)make_smtp_metadata_batch_repository({}, invalid);
            assert(false);
        } catch (const std::invalid_argument&) {}
    }
}

void bounded_queue_and_shutdown_drain() {
    Gate gate;
    Fixture f(8);
    auto seed = f.seed(gate);
    std::vector<Call> waiting;
    constexpr std::size_t pending_limit = 128;
    for (std::size_t i = 0; i < pending_limit; ++i)
        waiting.push_back(f.submit(mail_for(2 + i), {}, {}, true, i == 0));
    auto overflow = f.submit(mail_for(2 + pending_limit), {}, {}, false);
    const auto overflow_result = overflow.get();
    expect(overflow_result, PersistenceTransaction::not_started);
    assert(overflow_result.error.find("pending limit") != std::string::npos);
    assert(overflow.reply->thread == std::this_thread::get_id());
    for (const auto& call : waiting) assert(call.reply->calls == 0);
    gate.open();
    f.repo.reset(); // Join while work is still pending, without relying on observers to drive it.
    expect(seed.get(), PersistenceTransaction::committed);
    for (auto& call : waiting) { expect(call.get(), PersistenceTransaction::committed); call.assert_once(); }
    assert(f.db->transactions.size() == 1 + pending_limit / 8);
    overflow.assert_once();
    seed.assert_once();
}

void cancellation_at_transaction_boundary() {
    Gate checkout;
    Fixture f(1);
    std::atomic<bool> cancel{false};
    f.pool->on_checkout = [&checkout](std::size_t index) { if (index == 1) checkout.hold(); };
    auto before_begin = f.submit(mail_for(1), [&] { return cancel.load(); });
    checkout.wait();
    cancel = true;
    checkout.open();
    expect(before_begin.get(), PersistenceTransaction::not_started);
    auto already_cancelled = f.submit(mail_for(2), [] { return true; });
    expect(already_cancelled.get(), PersistenceTransaction::not_started);
    f.repo.reset();
    assert(f.pool->checkouts == 1 && f.pool->returns == 1 && f.db->transactions.empty());
    before_begin.assert_once();
    already_cancelled.assert_once();

    Gate commit;
    Fixture g(1);
    g.db->on_commit = [&commit](std::size_t) { commit.hold(); };
    cancel = false;
    auto after_begin = g.submit(mail_for(3), [&] { return cancel.load(); });
    commit.wait();
    cancel = true;
    assert(after_begin.reply->calls == 0);
    commit.open();
    expect(after_begin.get(), PersistenceTransaction::committed);
    g.repo.reset();
    after_begin.assert_once();
}

void multi_row_shape_and_cancellation() {
    Gate gate;
    Fixture f(4, true);
    auto seed = f.seed(gate);
    auto m = mail_for(19);
    m->to = {"Other@local.test"};
    auto first = f.submit(m);
    auto removed = f.submit(mail_for(99), [] { return true; });
    auto second = f.submit(mail_for(7));
    auto third = f.submit(mail_for(12));
    gate.open();
    for (auto* call : {&seed, &first, &second, &third}) {
        expect(call->get(), PersistenceTransaction::committed);
        call->assert_once();
    }
    expect(removed.get(), PersistenceTransaction::not_started);
    removed.assert_once();
    f.repo.reset();
    assert(f.db->transactions.size() == 2);
    const auto& t = f.db->transactions.at(1);
    assert(t.commit && !t.rollback && t.writes.size() == 3);
    assert(t.writes[0] == "INSERT INTO mails (id, subject, body_path, send_time) VALUES "
        "(19, 'probe', '/fixture/mail/19', FROM_UNIXTIME(10)), "
        "(7, 'probe', '/fixture/mail/7', FROM_UNIXTIME(10)), "
        "(12, 'probe', '/fixture/mail/12', FROM_UNIXTIME(10))");
    assert(t.writes[1] == "INSERT INTO mail_recipients (id, mail_id, sender, recipient, status, source_message_id) VALUES "
        "(1019, 19, 'sender@local.test', 'Other@local.test', 1, ''), "
        "(1007, 7, 'sender@local.test', 'recipient@LOCAL.TEST', 1, ''), "
        "(1012, 12, 'sender@local.test', 'recipient@LOCAL.TEST', 1, '');");
    const auto& inbox = t.writes[2];
    auto pos = inbox.find("SELECT 0 AS ord, 19 AS mail_id");
    assert(pos != std::string::npos);
    pos = inbox.find("WHERE u.mail_address = 'Other@local.test' UNION ALL SELECT 1 AS ord, 7 AS mail_id", pos);
    assert(pos != std::string::npos);
    pos = inbox.find("WHERE u.mail_address = 'recipient@LOCAL.TEST' UNION ALL SELECT 2 AS ord, 12 AS mail_id", pos);
    assert(pos != std::string::npos && inbox.find("99 AS mail_id") == std::string::npos);
    assert(inbox.find("ORDER BY q.ord, q.mailbox_id ON DUPLICATE KEY UPDATE id = mail_mailbox.id", pos) != std::string::npos);
}

void rollback_and_bounded_whole_group_retry(bool multi_row) {
    for (int scenario = 0; scenario < 8; ++scenario) {
        Gate gate;
        Fixture f(4, multi_row);
        const std::size_t first_write = multi_row ? 2 : 5;
        const std::size_t retry_write = multi_row ? 1 : 7;
        std::atomic<bool> cancel{false};
        const auto& error = scenario == 2 ? timeout : scenario == 5 ? unknown_deadlock
                                                            : scenario == 7 ? connection_lost : deadlock;
        if (scenario == 6) f.db->throw_write = {2, first_write};
        else f.db->fail_write[{2, first_write}] = error;
        if (scenario == 1) f.db->fail_write[{3, retry_write}] = deadlock;
        if (scenario == 3) f.db->fail_rollback = 2;
        if (scenario == 4) f.db->on_rollback = [&cancel](std::size_t index) { if (index == 2) cancel = true; };
        auto seed = f.seed(gate);
        std::vector<Call> waiting;
        auto trace = std::make_shared<diagnostics::SmtpPipelineTrace>();
        waiting.push_back(f.submit(mail_for(2), [&] { return cancel.load(); }, trace));
        for (std::size_t id = 3; id <= 5; ++id) waiting.push_back(f.submit(mail_for(id)));
        gate.open();
        expect(seed.get(), PersistenceTransaction::committed);
        const bool rollback_unconfirmed = scenario == 3 || scenario == 7;
        const auto transaction = scenario == 0 ? PersistenceTransaction::committed
            : rollback_unconfirmed ? PersistenceTransaction::rollback_failed : PersistenceTransaction::rolled_back;
        for (auto& call : waiting) {
            auto result = call.get();
            expect(result, transaction);
            if (scenario == 6) assert(!result.db_failure);
            else if (scenario != 0) expect_failure(result, error, scenario == 1 ? "insert_mail_metadata" : "insert_mail_recipients");
        }
        f.repo.reset();
        const bool retried = scenario == 0 || scenario == 1;
        assert(trace->finish_line().find(retried ? " retry=1 " : " retry=0 ") != std::string::npos);
        assert(f.pool->checkouts == (retried ? 3 : 2) && f.pool->checkouts == f.pool->returns);
        assert(f.db->disconnects == (rollback_unconfirmed ? 1 : 0));
        const auto& first = f.db->transactions.at(1);
        assert(first.writes.size() == first_write && first.rollback == (scenario != 7) && !first.commit);
        if (retried) {
            const auto& retry = f.db->transactions.at(2);
            assert(retry.writes.size() == (scenario == 0 ? (multi_row ? 3 : 12) : retry_write));
            assert(retry.commit == (scenario == 0) && retry.rollback == (scenario == 1));
            for (std::size_t i = 0; i < std::min(first.writes.size(), retry.writes.size()); ++i)
                assert(first.writes[i] == retry.writes[i]);
            if (scenario == 0 && !multi_row)
                for (std::size_t i = 0; i < 4; ++i) assert_member_sql(retry.writes, 3 * i, 2 + i);
        }
        seed.assert_once();
        for (const auto& call : waiting) call.assert_once();
    }
}

void uncertain_commit_never_publishes_or_retries(bool multi_row) {
    for (const bool throws : {false, true}) {
        Gate gate;
        Fixture f(4, multi_row);
        if (throws) f.db->throw_commit = 2;
        else f.db->fail_commit = 2;
        auto seed = f.seed(gate);
        std::vector<Call> waiting;
        for (std::size_t id = 2; id <= 5; ++id) waiting.push_back(f.submit(mail_for(id)));
        gate.open();
        expect(seed.get(), PersistenceTransaction::committed);
        for (auto& call : waiting) {
            const auto result = call.get();
            expect(result, PersistenceTransaction::commit_uncertain);
            if (throws) assert(!result.db_failure);
            else expect_failure(result, deadlock, "commit");
        }
        f.repo.reset();
        assert(f.pool->checkouts == 2 && f.pool->returns == 2 && f.db->disconnects == 1);
        const auto& uncertain = f.db->transactions.at(1);
        assert(uncertain.writes.size() == (multi_row ? 3 : 12) && uncertain.commit && !uncertain.rollback);
        assert(f.db->queries.empty() && f.db->outside_transaction.empty());
        for (const auto& call : waiting) call.assert_once();
    }
}

void bypass_keeps_regular_results_and_delegates_erase() {
    Fixture f(8);
    auto m = mail_for(1);
    m->to = {"recipient@remote.test"};
    auto call = f.submit(m, {}, {}, false);
    auto result = call.get();
    assert(!result.batch_publication && result.transaction == PersistenceTransaction::committed);
    assert(result.outbox_records.size() == 1 && result.outbox_records.front().id == 99);
    auto pending = mail_for(2);
    pending->body_path = "local-segment-v1/pending/2";
    auto other = f.submit(pending, {}, {}, false);
    result = other.get();
    assert(!result.batch_publication && result.disposition == PersistenceDisposition::failed);
    // The later callback also establishes that the preceding bypass lease has returned.
    assert(f.repo->erase_metadata({0, {1}, false}).ok);
    f.repo.reset();
    assert(f.db->transactions.size() == 1 && f.db->transactions.front().writes.size() == 3);
    assert(f.db->transactions.front().writes.back().find("INSERT INTO mail_outbox") == 0);
    assert(f.db->outside_transaction.size() == 2);
    assert(f.db->outside_transaction.back().find("DELETE FROM mails") == 0);
    call.assert_once();
    other.assert_once();
}
} // namespace

int main() {
    size_limit_and_oldest_flush();
    bounded_queue_and_shutdown_drain();
    cancellation_at_transaction_boundary();
    multi_row_shape_and_cancellation();
    for (const bool multi_row : {false, true}) {
        rollback_and_bounded_whole_group_retry(multi_row);
        uncertain_commit_never_publishes_or_retries(multi_row);
    }
    bypass_keeps_regular_results_and_delegates_erase();
    std::cout << "smtp_metadata_batch_repository_test passed\n";
}
