#include "mail_system/back/repository/persistence_repository.h"
#include "mail_system/back/common/safe_parse.h"
#include "mail_system/back/common/logger.h"
#include "mail_system/back/db/sql_queries.h"
#include "mail_system/back/diagnostics/smtp_pipeline_trace.h"
#include "mail_system/back/router/i_shard_router.h"
#include "mail_system/back/storage/mail_body_key.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace mail_system::repository {
namespace {
std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}
std::string domain(const std::string& address) {
    auto at = address.find('@');
    return at == std::string::npos ? std::string{} : lower(address.substr(at + 1));
}
int source_shard(const std::shared_ptr<router::IShardRouter>& router, const ::mail& message) {
    const auto& key = !message.from.empty() ? message.from : !message.to.empty() ? message.to.front() : std::string{};
    const auto shard = router && !key.empty() ? router->route(key) : 0;
    return shard < 0 ? 0 : shard;
}
using diagnostics::SmtpPipelineTrace;
using diagnostics::SmtpStage;

struct DatabaseOwner {
    std::shared_ptr<pr::DBPool> pool;
    std::shared_ptr<pr::ScopedConnection> lease;
    explicit DatabaseOwner(std::shared_ptr<pr::DBPool> value, SmtpPipelineTrace* trace = nullptr)
        : pool(std::move(value)) {
        if (!pool) return;
        if (trace) trace->mark(SmtpStage::checkout_start);
        lease = pool->acquire_connection();
        if (trace) trace->mark(SmtpStage::checkout_end);
    }
    bool valid() const { return lease && lease->is_valid(); }
    pr::IDBConnection* connection() const { return lease ? lease->operator->() : nullptr; }
};
bool insert_recipient_mailbox(pr::IDBConnection& conn, uint64_t mail_id, const std::string& recipient,
                              SmtpPipelineTrace* trace) {
    const auto sql = db::sql::build_insert_mailbox_for_recipient(mail_id, recipient, &conn);
    if (!trace) return conn.execute(sql);
    struct RecordMailboxTime {
        SmtpPipelineTrace& trace;
        const std::uint64_t start = SmtpPipelineTrace::now_us();
        ~RecordMailboxTime() { trace.add_mailbox_us(SmtpPipelineTrace::now_us() - start); }
    } timer{*trace};
    return conn.execute(sql);
}
void disconnect(const std::shared_ptr<DatabaseOwner>& database) noexcept {
    try { if (database && database->connection()) database->connection()->disconnect(); } catch (...) {}
}
constexpr auto kReadCommittedMail = "SELECT id, body_path FROM mails WHERE id = ?";
constexpr auto kUncertainCommit = "Versioned mail body commit could not be confirmed";
constexpr auto kCommitStage = "commit";
constexpr unsigned int kMySQLDeadlock = 1213;
bool is_mysql_deadlock(const std::optional<PersistenceDbFailure>& failure) {
    return failure && failure->error.backend == pr::DBErrorBackend::mysql &&
           failure->error.native_code == kMySQLDeadlock;
}
bool retry_cancelled(const PersistenceRequest& request) noexcept {
    try { return request.retry_cancelled && request.retry_cancelled(); }
    catch (...) { return true; }
}
// Read only on the driver operation's explicit failure, before another call
// can clear or replace its diagnostic. Diagnostics must not change the outcome.
std::optional<PersistenceDbFailure> capture_db_failure(pr::IDBConnection& connection, const char* stage) noexcept {
    try {
        auto error = connection.last_error_snapshot();
        if (error && error->native_code != 0) return PersistenceDbFailure{stage, std::move(*error)};
    } catch (...) {}
    return std::nullopt;
}
bool committed_row_matches(const ::mail& message, const std::shared_ptr<pr::IDBResult>& rows) {
    uint64_t id = 0;
    return rows && rows->get_row_count() == 1 && parse_uint(rows->get_value(0, "id"), id) &&
           id == message.id && rows->get_value(0, "body_path") == message.body_path;
}
bool reopen_for_commit_check(pr::IDBConnection& connection) {
    // The same lease reconnects to the write endpoint even for a round-robin
    // pool. Close the original session first: it can see its own uncommitted row.
    connection.disconnect();
    return connection.connect();
}
struct PrimaryOperation : std::enable_shared_from_this<PrimaryOperation> {
    std::shared_ptr<router::IShardRouter> router;
    PersistenceRequest request;
    IPersistenceRepository::Complete complete;
    std::shared_ptr<DatabaseOwner> database;
    PersistenceResult result;
    std::atomic<bool> done{false}, rolling_back{false}, verifying_commit{false};
    bool transaction = false;
    bool commit_started = false;
    bool async_mailbox = false;
    const std::thread::id start_thread = std::this_thread::get_id();
    // Only the start thread reads/writes these flags; a deferred callback
    // cannot borrow a second connection from inside the rollback callback.
    bool inline_retry_open = false;
    bool retry_pending = false;
    size_t dedup_index = 0, mailbox_index = 0, outbox_index = 0;
    pr::IDBConnection* connection() const { return database->connection(); }
    template <typename Task> void guard(Task task) {
        if (done.load() || rolling_back.load() || verifying_commit.load()) return;
        try { task(); }
        catch (const std::exception& error) { fail(error.what()); }
        catch (...) { fail("Persistence continuation failed"); }
    }
    void finish(PersistenceDisposition disposition, std::string error = {}) {
        if (done.exchange(true)) return;
        result.disposition = disposition; result.error = std::move(error);
        if (disposition != PersistenceDisposition::committed) result.outbox_records.clear();
        if (result.success()) result.db_failure.reset();
        auto callback = std::move(complete);
        if (callback) callback(std::move(result));
    }
    void fail(std::string error, const char* stage = nullptr) {
        if (done.load() || rolling_back.exchange(true)) return;
        if (stage) result.db_failure = capture_db_failure(*connection(), stage);
        if (!transaction) { finish(PersistenceDisposition::failed, std::move(error)); return; }
        transaction = false;
        auto self = shared_from_this();
        auto rollback = [self, error = std::move(error)](bool ok) mutable {
            if (self->done.load()) return;
            if (!ok) disconnect(self->database);
            self->result.transaction = ok ? PersistenceTransaction::rolled_back : PersistenceTransaction::rollback_failed;
            if (ok && std::this_thread::get_id() == self->start_thread && self->inline_retry_open &&
                !self->commit_started && is_mysql_deadlock(self->result.db_failure)) {
                if (!self->done.exchange(true)) {
                    self->result.disposition = PersistenceDisposition::failed;
                    self->result.error = std::move(error);
                    self->result.outbox_records.clear();
                    self->retry_pending = true;
                }
                return;
            }
            self->finish(PersistenceDisposition::failed, std::move(error));
        };
        try { connection()->async_rollback(rollback); }
        catch (...) { rollback(false); }
    }
    void start(bool allow_retry, std::shared_ptr<pr::DBPool> pool, int shard) {
        auto self = shared_from_this();
        inline_retry_open = allow_retry;
        guard([self, pool = std::move(pool), shard]() mutable {
            if (!self->request.message) { self->fail("Mail data is null"); return; }
            if (storage::is_pending_local_segment_key(self->request.message->body_path)) {
                self->fail("Local segment locator is not committed");
                return;
            }
            if (pool) self->result.source_shard = shard;
            else {
                const auto& message = *self->request.message;
                const auto local_domain = lower(self->request.options.local_domain);
                const bool has_outbox = std::any_of(message.to.begin(), message.to.end(), [&](const auto& recipient) {
                    const auto recipient_domain = domain(recipient);
                    return !recipient_domain.empty() && recipient_domain != local_domain;
                });
                // A cold outbox consumer must find the body on the same shard as its row.
                self->result.source_shard = has_outbox && self->request.body_storage_shard
                    ? static_cast<int>(*self->request.body_storage_shard) : source_shard(self->router, message);
                if (self->router) pool = self->router->get_db_pool(static_cast<size_t>(self->result.source_shard));
            }
            if (!pool) { self->finish(PersistenceDisposition::file_only); return; }
            self->database = std::make_shared<DatabaseOwner>(std::move(pool), self->request.trace.get());
            if (!self->database->valid()) { self->fail("Failed to get database connection"); return; }
            self->deduplicate_next();
        });
        inline_retry_open = false;
    }
    void deduplicate_next() {
        const auto& message = *request.message;
        if (message.source_message_id.empty() || message.to.empty()) { begin(); return; }
        if (dedup_index == message.to.size()) { finish(PersistenceDisposition::deduplicated); return; }
        const auto sql = db::sql::build_dedup_by_message_id(message.from, message.to[dedup_index++], message.source_message_id, connection());
        auto self = shared_from_this();
        connection()->async_query(sql, [self](std::shared_ptr<pr::IDBResult> rows) {
            self->guard([self, rows] {
                // Preserve established Message-ID semantics: a null/empty lookup
                // is a miss; no subject/Bloom fallback is activated here.
                if (!rows || !rows->get_row_count()) self->begin();
                else self->deduplicate_next();
            });
        });
    }
    void begin() {
        auto self = shared_from_this();
        transaction = true; // A throwing begin has an uncertain transaction state.
        if (request.trace) request.trace->mark(SmtpStage::begin);
        connection()->async_begin_transaction([self](bool ok) {
            self->guard([self, ok] {
                if (!ok) { self->transaction = false; self->fail("Failed to begin transaction", "begin_transaction"); return; }
                self->insert_metadata();
            });
        });
    }
    void insert_metadata() {
        const auto& message = *request.message;
        if (message.to.empty() || message.ids.size() < message.to.size()) { fail("Invalid mail recipient metadata"); return; }
        const auto sql = db::sql::build_insert_mail(message.id, message.subject, message.body_path, message.send_time, connection());
        auto self = shared_from_this();
        connection()->async_execute(sql, [self](bool ok) {
            self->guard([self, ok] {
                if (!ok) { self->fail("Failed to insert mail metadata", "insert_mail_metadata"); return; }
                const auto sql = db::sql::build_insert_recipients(*self->request.message, self->request.options.local_domain, self->connection());
                self->connection()->async_execute(sql, [self](bool ok) {
                    self->guard([self, ok] {
                        if (!ok) self->fail("Failed to insert mail recipients", "insert_mail_recipients");
                        else self->sent_copy();
                    });
                });
            });
        });
    }
    void sent_copy() {
        if (!request.message->save_sent_copy) { local_mailboxes_next(); return; }
        auto self = shared_from_this();
        connection()->async_query(
            "SELECT mb.id AS mailbox_id,mb.user_id FROM mailboxes mb JOIN users u ON u.id=mb.user_id "
            "WHERE u.mail_address=? AND u.status=1 AND mb.box_type=2 ORDER BY mb.id LIMIT 1", {request.message->from},
            [self](std::shared_ptr<pr::IDBResult> boxes) {
                self->guard([self, boxes] {
                    if (!boxes) { self->fail("Sent mailbox unavailable", "select_sent_mailbox"); return; }
                    if (!boxes->get_row_count()) { self->fail("Sent mailbox unavailable"); return; }
                    const std::vector<std::string> params{std::to_string(self->request.message->id), boxes->get_value(0, "mailbox_id"), boxes->get_value(0, "user_id")};
                    self->connection()->async_execute("INSERT INTO mail_mailbox (mail_id,mailbox_id,user_id) VALUES (?,?,?)", params,
                        [self](bool ok) { self->guard([self, ok] {
                            if (!ok) self->fail("Sent relation insert failed", "insert_sent_relation");
                            else self->local_mailboxes_next();
                        }); });
                });
            });
    }
    void local_mailboxes_next() {
        const auto& message = *request.message;
        while (mailbox_index < message.to.size()) {
            const auto recipient = message.to[mailbox_index++];
            const auto recipient_domain = domain(recipient);
            if (recipient_domain.empty() || recipient_domain != lower(request.options.local_domain)) continue;
            // A zero-row insert is valid for a recipient owned by another shard;
            // an actual insert error must roll back the mail and its UID allocation.
            // The experiment only dispatches for a single local envelope recipient.
            // Multi-recipient mail keeps the legacy loop, without inline callback recursion.
            if (async_mailbox && message.to.size() == 1) {
                insert_inbox_async(recipient);
                return;
            }
            if (!insert_recipient_mailbox(*connection(), message.id, recipient, request.trace.get())) {
                fail("Failed to insert recipient mailbox", "insert_recipient_mailbox");
                return;
            }
        }
        insert_attachments();
    }
    void insert_inbox_async(const std::string& recipient) {
        // Mirror build_insert_mailbox_for_recipient, with a stable SQL shape
        // so MariaDB can reuse its prepared statement across messages.
        static const std::string sql =
            "INSERT INTO mail_mailbox (mail_id, mailbox_id, user_id) "
            "SELECT ?, mb.id, u.id "
            "FROM users u "
            "JOIN mailboxes mb ON mb.user_id = u.id AND mb.box_type = 1 "
            "WHERE u.mail_address = ? ON DUPLICATE KEY UPDATE id = mail_mailbox.id";
        enum class Dispatch { calling, returned, completed };
        const std::vector<std::string> params{std::to_string(request.message->id), recipient};
        const auto trace = request.trace;
        auto dispatch = trace ? std::make_shared<std::atomic<Dispatch>>(Dispatch::calling) : nullptr;
        const auto started = trace ? SmtpPipelineTrace::now_us() : 0;
        auto self = shared_from_this();
        try {
            connection()->async_execute(sql, params, [self, dispatch, started](bool ok) {
                if (dispatch) {
                    const auto state = dispatch->exchange(Dispatch::completed);
                    if (state != Dispatch::completed) {
                        self->request.trace->add_mailbox_us(SmtpPipelineTrace::now_us() - started);
                        if (state == Dispatch::returned) self->request.trace->note_deferred_mailbox();
                    }
                }
                self->guard([self, ok] {
                    // Capture the INSERT failure before rollback can replace it.
                    if (!ok) self->fail("Failed to insert recipient mailbox", "insert_recipient_mailbox");
                    else self->insert_attachments();
                });
            });
            // An event-loop callback can be deferred even on this same thread.
            if (dispatch) {
                auto expected = Dispatch::calling;
                dispatch->compare_exchange_strong(expected, Dispatch::returned);
            }
        } catch (...) {
            if (dispatch && dispatch->exchange(Dispatch::completed) != Dispatch::completed)
                trace->add_mailbox_us(SmtpPipelineTrace::now_us() - started);
            throw;
        }
    }
    void insert_attachments() {
        if (request.message->attachments.empty()) { outbox_next(); return; }
        auto self = shared_from_this();
        connection()->async_execute(db::sql::build_insert_attachments(request.message->id, request.message->attachments, connection()),
            [self](bool ok) { self->guard([self, ok] {
                if (!ok) self->fail("Failed to insert attachment metadata", "insert_attachment_metadata");
                else self->outbox_next();
            }); });
    }
    void outbox_next() {
        const auto& message = *request.message;
        while (outbox_index < message.to.size()) {
            const auto recipient = message.to[outbox_index++];
            const auto recipient_domain = domain(recipient);
            if (recipient_domain.empty() || recipient_domain == lower(request.options.local_domain)) continue;
            const bool reserved = !request.options.reserve_owner.empty() && request.options.reserve_lease_seconds > 0;
            const auto sql = reserved
                ? db::sql::build_insert_outbox_reserved(message.id, message.from, recipient, request.options.reserve_owner, request.options.reserve_lease_seconds, connection())
                : db::sql::build_insert_outbox_pending(message.id, message.from, recipient, static_cast<int>(request.options.max_attempts), connection());
            auto self = shared_from_this();
            connection()->async_execute(sql, [self, recipient, reserved](bool ok) {
                self->guard([self, recipient, reserved, ok] {
                    if (!ok) { self->fail("Failed to insert outbox row", "insert_outbox"); return; }
                    self->connection()->async_query(db::sql::build_select_last_insert_id(), [self, recipient, reserved](std::shared_ptr<pr::IDBResult> rows) {
                        self->guard([self, rows, recipient, reserved] {
                            if (!rows) { self->fail("Failed to fetch LAST_INSERT_ID", "select_last_insert_id"); return; }
                            uint64_t id = 0;
                            if (!rows->get_row_count() || !parse_uint(rows->get_value(0, "id"), id) || !id) {
                                self->fail("Failed to fetch LAST_INSERT_ID"); return;
                            }
                            const auto& message = *self->request.message;
                            self->result.outbox_records.push_back({id, message.id, message.from, recipient, message.body_path,
                                reserved ? 1 : 0, reserved ? 8 : static_cast<int>(self->request.options.max_attempts)});
                            self->outbox_next();
                        });
                    });
                });
            });
            return;
        }
        commit();
    }
    void commit() {
        commit_started = true;
        const bool versioned = storage::is_versioned_mail_body_key(request.message->body_path);
        auto self = shared_from_this();
        try {
            if (request.trace) request.trace->mark(SmtpStage::db_commit_start);
            connection()->async_commit([self, versioned](bool ok) {
                self->guard([self, versioned, ok] {
                    if (ok) self->confirm_commit();
                    else if (versioned) {
                        self->result.db_failure = capture_db_failure(*self->connection(), kCommitStage);
                        self->verify_versioned_commit();
                    } else self->fail("Failed to commit transaction", kCommitStage);
                });
            });
        } catch (...) {
            if (!versioned) throw;
            verify_versioned_commit();
        }
    }
    void confirm_commit() {
        transaction = false;
        result.transaction = PersistenceTransaction::committed;
        finish(PersistenceDisposition::committed);
    }
    void verify_versioned_commit() {
        if (done.load() || verifying_commit.exchange(true)) return;
        transaction = false;
        result.transaction = PersistenceTransaction::commit_uncertain;
        auto self = shared_from_this();
        try {
            // Do not read the old transaction's snapshot or treat ROLLBACK OK
            // as evidence that a failed COMMIT acknowledgement did not commit.
            if (!connection()->async_in_flight() && reopen_for_commit_check(*connection())) {
                connection()->async_query(kReadCommittedMail, {std::to_string(request.message->id)}, [self](std::shared_ptr<pr::IDBResult> rows) {
                    if (self->done.load()) return;
                    try {
                        if (committed_row_matches(*self->request.message, rows)) { self->confirm_commit(); return; }
                    } catch (...) {}
                    self->finish(PersistenceDisposition::failed, kUncertainCommit);
                });
                return;
            }
        } catch (...) {}
        finish(PersistenceDisposition::failed, kUncertainCommit);
    }
};
class SqlPersistenceRepository final : public IPersistenceRepository {
    std::shared_ptr<router::IShardRouter> router_;
    const bool async_mailbox_;
public:
    SqlPersistenceRepository(std::shared_ptr<router::IShardRouter> router, bool async_mailbox)
        : router_(std::move(router)), async_mailbox_(async_mailbox) {}
    void persist_async(PersistenceRequest request, Complete complete) override {
        std::shared_ptr<pr::DBPool> retry_pool;
        int retry_shard = 0;
        for (bool allow_retry = true;; allow_retry = false) {
            auto operation = std::make_shared<PrimaryOperation>();
            operation->router = router_;
            operation->async_mailbox = async_mailbox_;
            operation->request = std::move(request);
            operation->complete = std::move(complete);
            operation->start(allow_retry, std::move(retry_pool), retry_shard);
            if (!operation->retry_pending) return;

            // MySQL's inline rollback callback has unwound. Return the old lease
            // before attempting another checkout, including with a one-slot pool.
            retry_pool = operation->database->pool;
            retry_shard = operation->result.source_shard;
            auto failure = std::move(operation->result);
            request = std::move(operation->request);
            complete = std::move(operation->complete);
            operation->database->lease.reset();
            operation.reset();
            if (retry_cancelled(request)) {
                if (complete) complete(std::move(failure));
                return;
            }
            LOG_PERSISTENT_QUEUE_WARN("Retrying primary transaction after MySQL deadlock mail_id={} shard={} stage={} errno={} sqlstate={}",
                                      request.message->id, retry_shard, failure.db_failure->stage,
                                      failure.db_failure->error.native_code, failure.db_failure->error.sqlstate);
            if (request.trace) request.trace->note_retry();
        }
    }
    std::vector<RecipientPersistenceResult> persist_recipient_copies(const PersistenceRequest& request, int sender_shard) override {
        std::vector<RecipientPersistenceResult> results;
        if (!request.message || !router_) return results;
        const auto& message = *request.message;
        for (size_t i = 0; i < message.to.size(); ++i) {
            const auto& recipient = message.to[i];
            if (domain(recipient).empty() || domain(recipient) != lower(request.options.local_domain)) continue;
            RecipientPersistenceResult result; result.recipient = recipient;
            std::shared_ptr<DatabaseOwner> database;
            bool transaction = false;
            auto rollback = [&] {
                if (!transaction) return;
                transaction = false; bool ok = false;
                try { ok = database->connection()->rollback(); } catch (...) {}
                if (!ok) disconnect(database);
                result.transaction = ok ? PersistenceTransaction::rolled_back : PersistenceTransaction::rollback_failed;
            };
            try {
                result.shard = router_->route(recipient);
                if (result.shard < 0 || result.shard == sender_shard) continue;
                database = std::make_shared<DatabaseOwner>(router_->get_db_pool(static_cast<size_t>(result.shard)));
                if (!database->valid()) throw std::runtime_error("Recipient shard database unavailable");
                auto* conn = database->connection();
                auto require_db_success = [&](bool ok, const char* stage, const char* error) {
                    if (ok) return;
                    result.db_failure = capture_db_failure(*conn, stage);
                    throw std::runtime_error(error);
                };
                transaction = true;
                if (!conn->begin_transaction()) {
                    transaction = false;
                    require_db_success(false, "begin_transaction", "Failed to begin recipient transaction");
                }
                require_db_success(conn->execute(db::sql::build_insert_mail(message.id, message.subject, message.body_path, message.send_time, conn)),
                    "insert_recipient_mail", "Failed to insert recipient mail");
                const auto row_id = i < message.ids.size() ? message.ids[i] : 0;
                require_db_success(conn->execute(db::sql::build_insert_recipient_single(message.id, row_id, message.from, recipient, 1, message.source_message_id, conn)),
                    "insert_recipient_relation", "Failed to insert recipient relation");
                require_db_success(insert_recipient_mailbox(*conn, message.id, recipient, request.trace.get()),
                    "insert_recipient_mailbox", "Failed to insert recipient mailbox");
                if (storage::is_versioned_mail_body_key(message.body_path)) {
                    bool commit_ok = false;
                    try {
                        commit_ok = conn->commit();
                        if (!commit_ok) result.db_failure = capture_db_failure(*conn, kCommitStage);
                    } catch (...) {}
                    if (!commit_ok) {
                        transaction = false;
                        result.transaction = PersistenceTransaction::commit_uncertain;
                        try {
                            if (reopen_for_commit_check(*conn))
                                commit_ok = committed_row_matches(message, conn->query(kReadCommittedMail, {std::to_string(message.id)}));
                        } catch (...) {}
                        if (!commit_ok) throw std::runtime_error(kUncertainCommit);
                    }
                } else {
                    require_db_success(conn->commit(), kCommitStage, "Failed to commit recipient transaction");
                }
                transaction = false; result.ok = true; result.transaction = PersistenceTransaction::committed;
                result.db_failure.reset();
            } catch (const std::exception& error) { rollback(); result.error = error.what(); }
            catch (...) { rollback(); result.error = "Recipient persistence failed"; }
            results.push_back(std::move(result));
        }
        return results;
    }
    PersistenceEraseResult erase_metadata(const PersistenceEraseRequest& request) override {
        PersistenceEraseResult result;
        if (request.mail_ids.empty()) return result;
        try {
            auto pool = router_ ? router_->get_db_pool(static_cast<size_t>(request.shard)) : nullptr;
            if (!pool) return result;
            auto database = std::make_shared<DatabaseOwner>(std::move(pool));
            if (!database->valid()) return {false, "Cleanup database unavailable"};
            auto* conn = database->connection();
            auto erase = [&](const std::string& sql) {
                try { if (!conn->execute(sql)) result.ok = false; }
                catch (...) { result.ok = false; }
            };
            if (request.delete_attachment_metadata)
                for (auto id : request.mail_ids) erase(db::sql::build_delete_attachments_by_mail(id));
            std::string ids;
            for (auto id : request.mail_ids) { if (!ids.empty()) ids += ','; ids += std::to_string(id); }
            erase(db::sql::build_delete_mail_recipients_by_id_list(ids));
            erase(db::sql::build_delete_mails_by_id_list(ids));
            if (!result.ok) result.error = "Metadata cleanup incomplete";
        } catch (const std::exception& error) { result = {false, error.what()}; }
        catch (...) { result = {false, "Metadata cleanup failed"}; }
        return result;
    }
};
} // namespace
std::shared_ptr<IPersistenceRepository> make_sql_persistence_repository(std::shared_ptr<router::IShardRouter> router,
                                                                      bool async_mailbox) {
    return std::make_shared<SqlPersistenceRepository>(std::move(router), async_mailbox);
}
} // namespace mail_system::repository
