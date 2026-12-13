#include "mail_system/back/persist_storage/smtp_spool_publication.h"

#include "framework/db/async_transaction_executor.h"
#include "framework/db/db_pool.h"
#include "framework/db/db_pool_config.h"
#include "mail_system/back/db/mysql_pool.h"
#include "mail_system/back/db/mysql_service.h"
#include "mail_system/back/db/sql_queries.h"
#include "mail_system/back/storage/local_segment_locator.h"
#include "mail_system/back/storage/routed_mail_body_locator.h"

#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <ctime>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace mail_system::persist_storage {
namespace {

namespace sql = db::sql;
using Publication = SmtpSpoolPublication;
using Row = std::map<std::string, std::string>;

constexpr uint32_t kVersion = 1;
constexpr uint32_t kRoutedVersion = 2;
constexpr std::string_view kMagic = "SMTPPUB1";
constexpr std::string_view kRoutedMagic = "SMTPPUB2";
static_assert(kMagic.size() == kRoutedMagic.size());
constexpr std::size_t kMaxAddress = 255;
constexpr std::size_t kMaxNamespace = 1024;
constexpr std::size_t kMaxSubject = 64 * 1024; // Preserve the original; apply DB clipping on publication.
constexpr uint64_t kMaxDbId = std::numeric_limits<int64_t>::max();
constexpr uint64_t kMaxUidNext = std::numeric_limits<uint32_t>::max();
constexpr uint64_t kMaxSendTime = std::numeric_limits<std::time_t>::max();
constexpr std::size_t kMaxLocator = storage::local_segment_locator::kMaxFinalKeyBytes;
constexpr std::size_t kMaxRoutedLocator = storage::kMaxRoutedMailBodyBytes;
constexpr std::size_t kMinPayload = kMagic.size() + 6 * 8 + 5 * 4;

std::size_t max_payload(std::size_t max_locator) {
    return kMinPayload + kMaxNamespace + max_locator + 2 * kMaxAddress + kMaxSubject;
}

bool db_id(uint64_t value) { return value > 0 && value <= kMaxDbId; }
bool uid32(uint64_t value) { return value > 0 && value <= kMaxUidNext; }

bool bounded_address(std::string_view address) {
    return address.size() <= kMaxAddress &&
        address.find_first_of(std::string_view("\0\r\n", 3)) == std::string_view::npos;
}

bool valid_address(std::string_view address) {
    if (!bounded_address(address)) return false;
    const auto at = address.rfind('@');
    return at != std::string_view::npos && at != 0 && at + 1 < address.size();
}

bool valid_target(const SmtpSpoolTarget& target) {
    return valid_address(target.address) && db_id(target.user_id) && db_id(target.mailbox_id) &&
        uid32(target.uidvalidity);
}

bool valid_namespace(std::string_view name) { return !name.empty() && name.size() <= kMaxNamespace; }

bool decimal(std::string_view text, uint64_t& value) {
    if (text.empty() || text.size() > 20 || (text.size() > 1 && text.front() == '0')) return false;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

bool valid_final_key(std::string_view key, uint64_t mail_id) {
    storage::local_segment_locator::Locator loc;
    return storage::local_segment_locator::parse_final(key, loc) && loc.mail_id == mail_id;
}

bool valid_mail(const SmtpSpoolMail& mail, const SmtpSpoolRoutedLocatorPolicy& routed = {}) {
    return db_id(mail.mail_id) && db_id(mail.recipient_id) && mail.send_time > 0 &&
        static_cast<uint64_t>(mail.send_time) <= kMaxSendTime &&
        bounded_address(mail.sender) && mail.subject.size() <= kMaxSubject &&
        accepts_smtp_spool_locator(mail.body_locator, mail.mail_id, routed);
}

[[noreturn]] void invalid_record() {
    throw std::invalid_argument("invalid SMTP spool record or mismatched publication identity");
}

void put_uint(std::string& out, uint64_t value, std::size_t bytes = 8) {
    while (bytes != 0) out.push_back(static_cast<char>((value >> (8 * --bytes)) & 0xff));
}

void put_text(std::string& out, std::string_view text) {
    put_uint(out, text.size(), 4);
    out.append(text);
}

class PayloadReader {
public:
    explicit PayloadReader(std::string_view bytes) : bytes_(bytes) {}

    uint64_t number(std::size_t bytes = 8) {
        uint64_t value = 0;
        for (const unsigned char byte : take(bytes)) value = (value << 8) | byte;
        return value;
    }

    std::string_view text(std::size_t limit) {
        const auto size = number(4);
        if (size > limit) invalid_record();
        return take(static_cast<std::size_t>(size));
    }

    std::string_view take(std::size_t size) {
        if (size > bytes_.size()) invalid_record();
        const auto prefix = bytes_.substr(0, size);
        bytes_.remove_prefix(size);
        return prefix;
    }

    bool empty() const { return bytes_.empty(); }

private:
    std::string_view bytes_;
};

uint64_t number(const Row& row, const char* field) {
    uint64_t value = 0;
    // Missing columns are a failed observation (at() throws), not proof of absence.
    return decimal(row.at(field), value) ? value : 0;
}

std::string hex_literal(std::string_view text) {
    constexpr char digits[] = "0123456789abcdef";
    std::string sql = "X'";
    for (const unsigned char byte : text) {
        sql += digits[byte >> 4];
        sql += digits[byte & 15];
    }
    return sql + "'";
}

struct TargetState {
    uint64_t user_id;
    uint64_t mailbox_id;
    uint64_t uidvalidity;
    uint64_t uidnext;

    bool matches(const SmtpSpoolTarget& target) const {
        return user_id == target.user_id && mailbox_id == target.mailbox_id && uidvalidity == target.uidvalidity;
    }
};

std::string build_target_select(std::string_view address, bool lock) {
    // Keep the indexed lookup and require exact bytes, not a collation match.
    // LEFT JOIN keeps a missing INBOX or generation visible to the row checks.
    const auto literal = hex_literal(address);
    return "SELECT u.id AS user_id, CAST(u.mail_address AS BINARY) AS address, "
           "b.id AS mailbox_id, s.uidvalidity, s.uidnext "
           "FROM users u JOIN imap_uid_schema g ON g.id = 1 AND g.ready = 1 "
           "LEFT JOIN mailboxes b ON b.user_id = u.id AND b.box_type = 1 "
           "LEFT JOIN imap_mailbox_state s ON s.mailbox_id = b.id "
           "WHERE u.status = 1 AND u.mail_address = CONVERT(" + literal +
           " USING utf8mb4) AND CAST(u.mail_address AS BINARY) = " + literal +
           " LIMIT 2" + (lock ? " FOR UPDATE" : "");
}

std::optional<TargetState> read_target(const pr::IDBResult& rows, std::string_view address) {
    if (rows.get_row_count() != 1) return std::nullopt;
    const auto row = rows.get_row(0);
    const TargetState state{number(row, "user_id"), number(row, "mailbox_id"),
                            number(row, "uidvalidity"), number(row, "uidnext")};
    if (row.at("address") != address || !db_id(state.user_id) || !db_id(state.mailbox_id) ||
        !uid32(state.uidvalidity) || !uid32(state.uidnext)) return std::nullopt;
    return state;
}

void disconnect(pr::IDBConnection& conn) noexcept {
    try { conn.disconnect(); } catch (...) {}
}

using ProfileClock = std::chrono::steady_clock;

uint64_t elapsed_us(ProfileClock::time_point start) {
    return std::chrono::duration_cast<std::chrono::microseconds>(ProfileClock::now() - start).count();
}

// Keep failure-path timings without adding any clock calls when profiling is off.
class ProfileTimer {
public:
    explicit ProfileTimer(uint64_t* elapsed)
        : elapsed_(elapsed), start_(elapsed ? ProfileClock::now() : ProfileClock::time_point{}) {}
    ~ProfileTimer() { if (elapsed_) *elapsed_ += elapsed_us(start_); }
    ProfileTimer(const ProfileTimer&) = delete;
    ProfileTimer& operator=(const ProfileTimer&) = delete;

private:
    uint64_t* elapsed_;
    ProfileClock::time_point start_;
};

enum class InsertKind { legacy, batch_receipt, batch_data };

struct StatementFailure {
    Publication result;
    bool receipt_collision = false;
};

class WriterTransaction {
public:
    WriterTransaction(pr::IDBConnection& conn, uint64_t* commit_us) : conn_(conn), commit_us_(commit_us) {}
    ~WriterTransaction() { if (active_) discard(); }
    WriterTransaction(const WriterTransaction&) = delete;
    WriterTransaction& operator=(const WriterTransaction&) = delete;

    void begin() {
        require_connected();
        active_ = true; // A thrown/failed BEGIN need not mean no server transaction.
        if (!conn_.begin_transaction()) lose_session();
    }

    std::shared_ptr<pr::IDBResult> query(const std::string& sql) {
        require_connected();
        auto rows = conn_.query(sql);
        if (!rows) statement_failed(false);
        require_connected();
        return rows;
    }

    void insert(const std::string& sql, InsertKind kind = InsertKind::legacy) {
        require_connected();
        if (!conn_.execute(sql)) statement_failed(true, kind);
        require_connected();
    }

    void insert(const std::string& sql, const std::vector<std::string>& params) {
        require_connected();
        if (!conn_.execute(sql, params)) statement_failed(true);
        require_connected();
    }

    Publication commit() {
        require_connected();
        // Do not roll back or query after an unconfirmed COMMIT, even if the
        // driver's local connected flag is still set. Replay on another lease.
        bool committed;
        {
            ProfileTimer timer(commit_us_);
            committed = conn_.commit();
        }
        if (!committed) lose_session();
        active_ = false;
        return Publication::inserted;
    }

    bool rollback() noexcept {
        if (!active_) return false;
        try {
            if (conn_.is_connected() && conn_.rollback()) {
                active_ = false;
                return true;
            }
        } catch (...) {}
        discard();
        return false;
    }

    Publication finish(Publication result) noexcept {
        return rollback() ? result : Publication::retry;
    }

private:
    void discard() noexcept {
        active_ = false;
        disconnect(conn_);
    }

    [[noreturn]] void lose_session() {
        discard();
        throw StatementFailure{Publication::retry};
    }

    void require_connected() {
        // Some driver operations reconnect internally if called while disconnected.
        if (!conn_.is_connected()) lose_session();
    }

    [[noreturn]] void statement_failed(bool inserting, InsertKind kind = InsertKind::legacy) {
        const auto error = conn_.last_error_snapshot();
        if (!conn_.is_connected() || !error || error->backend != pr::DBErrorBackend::mysql ||
            error->native_code == 0 || (error->native_code >= 2000 && error->native_code < 3000) ||
            error->sqlstate.compare(0, 2, "08") == 0) lose_session();
        if (inserting && error->native_code == 1062) {
            // Only a receipt collision can lead to batch replay proof; a
            // duplicate in a plain data insert is an unreceipted conflict.
            throw StatementFailure{kind == InsertKind::legacy ? Publication::retry : Publication::conflict,
                                   kind == InsertKind::batch_receipt};
        }
        const bool invariant = inserting &&
            (error->sqlstate == "45000" || error->sqlstate.compare(0, 2, "22") == 0 ||
             error->sqlstate.compare(0, 2, "23") == 0);
        throw StatementFailure{invariant ? Publication::conflict : Publication::retry};
    }

    pr::IDBConnection& conn_;
    uint64_t* commit_us_;
    bool active_ = false;
};

std::string build_recipient_select(const SmtpSpoolMail& mail) {
    // Check *all* recipients for this mail and any use of the pinned recipient
    // row ID, even if it belongs to a different mail. SELECT's byte projections
    // bypass collation and IS NOT NULL distinguishes SQL NULL from empty text.
    return "SELECT id, mail_id, CAST(sender AS BINARY) AS sender, "
           "CAST(recipient AS BINARY) AS recipient, status, "
           "(source_message_id IS NOT NULL AND OCTET_LENGTH(source_message_id) = 0) AS source_empty "
           "FROM mail_recipients WHERE mail_id = " + std::to_string(mail.mail_id) +
           " OR id = " + std::to_string(mail.recipient_id) + " LIMIT 2 FOR UPDATE";
}

std::string build_membership_select(uint64_t mail_id) {
    // Join on link identity alone so a mapping to the wrong mailbox is visible.
    return "SELECT l.id AS link_id, l.mail_id, l.mailbox_id, l.user_id, l.is_deleted, "
           "u.mailbox_id AS uid_mailbox_id, u.uid "
           "FROM mail_mailbox l LEFT JOIN imap_mailbox_uid u ON u.mail_mailbox_id = l.id "
           "WHERE l.mail_id = " + std::to_string(mail_id) + " LIMIT 2 FOR UPDATE";
}

enum class Evidence { absent, exact, disagreement };

struct Snapshot {
    Evidence evidence;
    uint64_t uid = 0;
};

Snapshot observe(WriterTransaction& tx, const SmtpSpoolTarget& target, const SmtpSpoolMail& mail,
                 const std::string& subject, uint64_t uidnext) {
    const auto mails = tx.query(sql::build_load_mail_metadata(mail.mail_id) + " FOR UPDATE");
    const auto recipients = tx.query(build_recipient_select(mail));
    const auto memberships = tx.query(build_membership_select(mail.mail_id));
    const auto nm = mails->get_row_count(), nr = recipients->get_row_count(), nl = memberships->get_row_count();
    if (nm == 0 && nr == 0 && nl == 0) return {Evidence::absent};
    if (nm != 1 || nr != 1 || nl != 1) return {Evidence::disagreement};

    const auto m = mails->get_row(0), r = recipients->get_row(0), l = memberships->get_row(0);
    const auto uid = number(l, "uid");
    if (number(m, "id") != mail.mail_id || m.at("subject") != subject || m.at("body_path") != mail.body_locator ||
        number(m, "send_time_epoch") != static_cast<uint64_t>(mail.send_time) ||
        number(r, "id") != mail.recipient_id || number(r, "mail_id") != mail.mail_id ||
        r.at("sender") != mail.sender || r.at("recipient") != target.address || r.at("status") != "1" ||
        r.at("source_empty") != "1" || !db_id(number(l, "link_id")) || number(l, "mail_id") != mail.mail_id ||
        number(l, "mailbox_id") != target.mailbox_id || number(l, "user_id") != target.user_id ||
        l.at("is_deleted") != "0" || number(l, "uid_mailbox_id") != target.mailbox_id || uid == 0 || uid >= uidnext)
        return {Evidence::disagreement};
    return {Evidence::exact, uid};
}

SmtpSpoolTarget pin_smtp_spool_target(pr::IDBConnection& conn, const std::string& address) {
    if (!valid_address(address) || conn.dialect() != pr::IDBConnection::Dialect::MySQL)
        throw std::invalid_argument("SMTP spool pin requires a valid address and a MySQL writer");
    if (!conn.is_connected()) throw std::runtime_error("SMTP spool pin requires a connected writer lease");

    const auto sql = build_target_select(address, false);
    std::shared_ptr<pr::IDBResult> rows;
    try {
        rows = conn.query(sql);
        if (!rows || !conn.is_connected()) throw std::runtime_error("SMTP spool pin SELECT failed");
    } catch (...) {
        disconnect(conn);
        throw;
    }
    const auto state = read_target(*rows, address);
    if (!state) throw std::runtime_error("SMTP spool recipient has no unique active INBOX generation");
    return {address, state->user_id, state->mailbox_id, state->uidvalidity};
}

class SpoolWriterService final : public MySQLService {
public:
    SpoolWriterService(std::filesystem::path datadir, bool use_receipts, bool routed = false)
        : datadir_(std::move(datadir)), use_receipts_(use_receipts), routed_(routed) {}

    std::shared_ptr<pr::IDBConnection> create_connection(const std::string& host, const std::string& user,
                                                        const std::string& password, const std::string& database,
                                                        unsigned int port) override {
        auto conn = MySQLService::create_connection(host, user, password, database, port);
        if (!conn || !conn->connect() || !conn->is_connected()) return {};
        const auto identity = conn->query(routed_
            ? "SELECT DATABASE() AS schema_name, @@port AS port, @@datadir AS data_dir, "
              "@@server_uuid AS instance_id, @@bind_address AS bind_address"
            : "SELECT DATABASE() AS schema_name, @@port AS port, @@datadir AS data_dir, @@server_uuid AS instance_id");
        if (!identity || !conn->is_connected() || identity->get_row_count() != 1 ||
            identity->get_value(0, "schema_name") != database ||
            identity->get_value(0, "port") != std::to_string(port) ||
            (routed_ && identity->get_value(0, "bind_address") != "127.0.0.1") ||
            std::filesystem::canonical(identity->get_value(0, "data_dir")) != datadir_) {
            throw std::runtime_error("SMTP durable spool MySQL instance mismatch");
        }
        const auto id = identity->get_value(0, "instance_id");
        {
            std::lock_guard<std::mutex> lock(identity_mutex_);
            require_identity(id);
        }
        if (!conn->execute("SET SESSION time_zone = '+00:00', SESSION innodb_lock_wait_timeout = 5") ||
            !conn->is_connected()) return {};
        // No truncation or coercion can be treated as a successful batch insert.
        if (use_receipts_ &&
            !conn->execute("SET SESSION sql_mode = IF(FIND_IN_SET('STRICT_ALL_TABLES', @@SESSION.sql_mode), "
                           "@@SESSION.sql_mode, CONCAT_WS(',', NULLIF(@@SESSION.sql_mode, ''), "
                           "'STRICT_ALL_TABLES'))")) return {};
        if (!conn->is_connected()) return {};
        {
            std::lock_guard<std::mutex> lock(identity_mutex_);
            // Pin only after session initialization succeeded. A competing first
            // connection may have pinned its identity while we were outside the lock.
            require_identity(id);
            if (instance_id_.empty()) instance_id_ = id;
        }
        // Common MySQLPool's connect() is idempotent on this already verified session.
        return conn;
    }

    std::string get_service_name() const override { return "smtp-spool-mysql"; }

    std::string namespace_id(const std::string& database) const {
        std::lock_guard<std::mutex> lock(identity_mutex_);
        return instance_id_ + "|" + database;
    }

private:
    void require_identity(const std::string& id) const {
        if (id.empty() || (!instance_id_.empty() && instance_id_ != id))
            throw std::runtime_error("SMTP durable spool MySQL server identity changed");
    }

    const std::filesystem::path datadir_;
    const bool use_receipts_, routed_;
    mutable std::mutex identity_mutex_;
    std::string instance_id_;
};

std::shared_ptr<MySQLPool> open_spool_pool(const pr::DBPoolConfig& db, const std::shared_ptr<SpoolWriterService>& service,
                                          std::size_t concurrency) {
    auto cfg = db;
    cfg.initial_pool_size = cfg.max_pool_size = concurrency;
    cfg.connection_timeout = 0; // Workers own the quota: immediately fill an empty slot after replacement failure.
    cfg.validation_interval = 0; // Hot leases need no checkout query; connection failures invalidate them.
    cfg.initialize_script.clear();
    auto pool = std::make_shared<MySQLPool>(cfg, service);
    if (pool->get_pool_size() != concurrency)
        throw std::runtime_error("SMTP durable spool cannot open isolated MySQL writer pool");
    return pool;
}

Publication publish_smtp_spool_impl(pr::IDBConnection& conn, const SmtpSpoolTarget& target,
                                    const SmtpSpoolMail& mail, uint64_t* commit_us);
SmtpSpoolBatchResult publish_smtp_spool_batch_impl(pr::IDBConnection& conn, const SmtpSpoolTarget& target,
                                                  const std::vector<DurablePublishEntry>& entries,
                                                  const std::string& storage_namespace, uint64_t* commit_us,
                                                  const SmtpSpoolRoutedLocatorPolicy& routed);

SmtpSpoolBatchResult publish_legacy_job(pr::IDBConnection& conn, const SmtpSpoolTarget& target,
                                       const std::vector<DurablePublishEntry>& entries,
                                       const std::string& storage_namespace, uint64_t* commit_us) {
    if (entries.size() != 1) return {Publication::conflict, 0};
    try {
        const auto mail = decode_smtp_spool_record(entries.front().record, target, storage_namespace);
        const auto result = publish_smtp_spool_impl(conn, target, mail, commit_us);
        return {result, result == Publication::inserted || result == Publication::already_committed ? 1u : 0u};
    } catch (const std::invalid_argument&) {
        return {Publication::conflict, 0};
    }
}

SmtpSpoolSubmitBatch make_spool_submit(std::shared_ptr<MySQLPool> pool, bool use_receipts, std::size_t concurrency,
                                      bool profile, SmtpSpoolRoutedLocatorPolicy routed = {}) {
    struct Runtime {
        Runtime(std::shared_ptr<MySQLPool> pool, std::size_t workers)
            : pool(std::move(pool)), executor(workers) {}
        std::shared_ptr<MySQLPool> pool;
        // Reverse destruction order: drain the executor before releasing the pool.
        pr::AsyncTransactionExecutor executor;
    };
    auto runtime = std::make_shared<Runtime>(std::move(pool), concurrency);
    return [runtime = std::move(runtime), use_receipts, profile, routed = std::move(routed)]
           (const SmtpSpoolTarget& target, const std::string& storage_namespace,
            std::vector<DurablePublishEntry> entries, SmtpSpoolPublishCompletion completion) {
        if (!completion) return false;
        try {
            // Jobs retain the pool (including during worker-initiated shutdown)
            // but do not retain the executor owner.
            return runtime->executor.try_submit([
                pool = runtime->pool, storage_namespace, use_receipts, target,
                entries = std::move(entries), completion = std::move(completion), profile, routed,
                queued = profile ? ProfileClock::now() : ProfileClock::time_point{}] {
                SmtpSpoolBatchTiming timing;
                if (profile) timing.executor_us = elapsed_us(queued);
                SmtpSpoolBatchResult result;
                std::shared_ptr<pr::ScopedConnection> lease;
                try {
                    if (MySQLService::prepare_worker_thread()) {
                        bool valid;
                        {
                            ProfileTimer timer(profile ? &timing.checkout_us : nullptr);
                            lease = pool->acquire_connection();
                            valid = lease->is_valid();
                        }
                        if (valid) {
                            ProfileTimer timer(profile ? &timing.transaction_us : nullptr);
                            auto& conn = *lease->operator->();
                            auto* commit_us = profile ? &timing.commit_us : nullptr;
                            result = use_receipts
                                ? publish_smtp_spool_batch_impl(conn, target, entries, storage_namespace, commit_us, routed)
                                : publish_legacy_job(conn, target, entries, storage_namespace, commit_us);
                        }
                    }
                } catch (...) {
                    result = {};
                }
                if (lease && lease->operator->()) {
                    ProfileTimer timer(profile ? &timing.release_us : nullptr);
                    lease.reset();
                }
                result.timing = timing;
                // The transaction guard has unwound and the lease is back in the pool.
                completion(result);
            });
        } catch (...) {
            return false;
        }
    };
}

void require_receipt_table(pr::IDBConnection& conn) {
    constexpr auto fixture_table = " WHERE CAST(TABLE_SCHEMA AS BINARY) = CAST(DATABASE() AS BINARY) "
                                    "AND CAST(TABLE_NAME AS BINARY) = 'smtp_spool_publish_receipt'";
    const auto table = conn.query(std::string("SELECT ENGINE AS engine FROM information_schema.TABLES") +
                                  fixture_table + " AND TABLE_TYPE = 'BASE TABLE'");
    if (!table || !conn.is_connected() || table->get_row_count() != 1 || table->get_value(0, "engine") != "InnoDB")
        throw std::runtime_error("SMTP spool batching requires an InnoDB smtp_spool_publish_receipt fixture table");

    const auto columns = conn.query(std::string("SELECT COLUMN_NAME AS name, DATA_TYPE AS data_type, "
                                                "COLUMN_TYPE AS column_type, IS_NULLABLE AS nullable, "
                                                "COLUMN_KEY AS column_key, CHARACTER_MAXIMUM_LENGTH AS char_length "
                                                "FROM information_schema.COLUMNS") + fixture_table);
    struct Column {
        std::string_view name, type;
        bool unsigned_type = false;
    };
    constexpr std::array<Column, 6> expected{{{"mail_id", "bigint"}, {"sequence", "bigint", true},
                                              {"record_hash", "binary"}, {"mailbox_id", "bigint"},
                                              {"uidvalidity", "int", true}, {"uid", "int", true}}};
    const auto invalid_schema = [] {
        throw std::runtime_error("SMTP spool receipt fixture table has an incompatible schema");
    };
    if (!columns || !conn.is_connected() || columns->get_row_count() != expected.size()) invalid_schema();
    std::set<std::string> seen;
    for (std::size_t i = 0; i < columns->get_row_count(); ++i) {
        const auto row = columns->get_row(i);
        const auto& name = row.at("name");
        const auto column = std::find_if(expected.begin(), expected.end(),
                                         [&](const Column& c) { return c.name == name; });
        const auto& type = row.at("column_type");
        if (column == expected.end() || !seen.insert(name).second || row.at("data_type") != column->type ||
            row.at("nullable") != "NO" || (type.find(" unsigned") != std::string::npos) != column->unsigned_type ||
            (row.at("column_key") == "PRI") != (name == "mail_id") ||
            (name == "record_hash" && number(row, "char_length") != SHA256_DIGEST_LENGTH)) invalid_schema();
    }
}

struct BatchRow {
    uint64_t sequence;
    SmtpSpoolMail mail;
    std::string db_subject;
    std::string hash;
};

struct BatchData {
    std::vector<BatchRow> rows;
    std::map<uint64_t, std::size_t> mail_index;
    std::string mail_ids;
    std::string mails = "INSERT INTO mails (id, subject, body_path, send_time) VALUES ";
    std::string recipients = "INSERT INTO mail_recipients (id, mail_id, sender, recipient, status, source_message_id) VALUES ";
    std::string memberships = "INSERT INTO mail_mailbox (mail_id, mailbox_id, user_id) VALUES ";
};

void append_tuple(std::string& sql, std::size_t index, const std::string& columns) {
    if (index != 0) sql += ", ";
    sql += "(" + columns + ")";
}

BatchData prepare_batch(const SmtpSpoolTarget& target, const std::vector<DurablePublishEntry>& entries,
                        const std::string& storage_namespace, const SmtpSpoolRoutedLocatorPolicy& routed) {
    if (entries.empty()) invalid_record();
    BatchData batch;
    batch.rows.reserve(entries.size());
    uint64_t previous_sequence = 0;
    std::set<uint64_t> recipient_ids;
    const auto recipient = hex_literal(target.address);
    const auto membership = ", " + std::to_string(target.mailbox_id) + ", " + std::to_string(target.user_id);
    for (const auto& entry : entries) {
        auto mail = decode_smtp_spool_record(entry.record, target, storage_namespace, routed);
        const auto index = batch.rows.size();
        if (entry.sequence <= previous_sequence || !batch.mail_index.emplace(mail.mail_id, index).second ||
            !recipient_ids.insert(mail.recipient_id).second) invalid_record();
        previous_sequence = entry.sequence;

        // Decoding validates every field, bound envelope bytes and canonical
        // framing. The fixed-width BE sequence suffix binds the journal order.
        auto hashed = entry.record.metadata;
        put_uint(hashed, entry.sequence);
        unsigned char digest[SHA256_DIGEST_LENGTH];
        if (!SHA256(reinterpret_cast<const unsigned char*>(hashed.data()), hashed.size(), digest))
            throw std::runtime_error("SMTP spool receipt SHA-256 failed");

        const auto mail_id = std::to_string(mail.mail_id);
        auto subject = sql::clip_subject_for_db(mail.subject);
        if (index != 0) batch.mail_ids += ", ";
        batch.mail_ids += mail_id;
        // Same columns and clipping as the strict single-row inserts. Use byte
        // literals for text, independent of connection escape/quote modes.
        append_tuple(batch.mails, index, mail_id + ", " + hex_literal(subject) + ", " +
                     hex_literal(mail.body_locator) + ", FROM_UNIXTIME(" + std::to_string(mail.send_time) + ")");
        append_tuple(batch.recipients, index, std::to_string(mail.recipient_id) + ", " + mail_id + ", " +
                     hex_literal(mail.sender) + ", " + recipient + ", 1, ''");
        // VALUES order, not numeric ID order, is the trigger's FIFO input.
        append_tuple(batch.memberships, index, mail_id + membership);
        batch.rows.push_back({entry.sequence, std::move(mail), std::move(subject),
                              std::string(reinterpret_cast<const char*>(digest), sizeof(digest))});
    }
    return batch;
}

std::optional<TargetState> lock_batch_target(WriterTransaction& tx, const SmtpSpoolTarget& target) {
    // This global schema gate is shared; only the exact INBOX state row needs
    // an exclusive lock. In particular never FOR UPDATE the old gate join.
    const auto gate = tx.query("SELECT ready FROM imap_uid_schema WHERE id = 1 FOR SHARE");
    if (gate->get_row_count() != 1 || gate->get_value(0, "ready") != "1") return std::nullopt;
    const auto rows = tx.query("SELECT u.id AS user_id, CAST(u.mail_address AS BINARY) AS address, "
                               "b.id AS mailbox_id, s.uidvalidity, s.uidnext "
                               "FROM imap_mailbox_state s JOIN mailboxes b ON b.id = s.mailbox_id "
                               "JOIN users u ON u.id = b.user_id WHERE b.box_type = 1 AND u.status = 1 "
                               "AND s.mailbox_id = " + std::to_string(target.mailbox_id) +
                               " AND u.id = " + std::to_string(target.user_id) +
                               " FOR UPDATE OF s FOR SHARE OF u, b");
    auto state = read_target(*rows, target.address);
    return state && state->matches(target) ? state : std::nullopt;
}

std::string build_receipt_insert(const SmtpSpoolTarget& target, const BatchData& batch,
                                 uint64_t first_uid, bool has_capacity) {
    std::string sql = "INSERT INTO smtp_spool_publish_receipt "
                      "(mail_id, sequence, record_hash, mailbox_id, uidvalidity, uid) VALUES ";
    const auto pin = ", " + std::to_string(target.mailbox_id) + ", " + std::to_string(target.uidvalidity) + ", ";
    for (std::size_t i = 0; i < batch.rows.size(); ++i) {
        const auto& row = batch.rows[i];
        // An exhausted INBOX can still replay a committed prefix. Probe receipt
        // collisions with a representable UID; without capacity this transaction
        // can never commit, even when the receipt insert itself succeeds.
        const auto uid = has_capacity ? first_uid + i : 1;
        append_tuple(sql, i, std::to_string(row.mail.mail_id) + ", " + std::to_string(row.sequence) + ", " +
                     hex_literal(row.hash) + pin + std::to_string(uid));
    }
    return sql;
}

bool verify_batch_uids(WriterTransaction& tx, const SmtpSpoolTarget& target, const BatchData& batch,
                       uint64_t first_uid) {
    // Own writes are visible, INBOX state is still exclusively locked, and
    // no other transaction can link an uncommitted new mail. Avoid gap locks.
    const auto rows = tx.query("SELECT l.id AS link_id, l.mail_id, l.mailbox_id, l.user_id, l.is_deleted, "
                               "u.mailbox_id AS uid_mailbox_id, u.uid, s.uidvalidity, s.uidnext "
                               "FROM mail_mailbox l JOIN imap_mailbox_state s ON s.mailbox_id = " +
                               std::to_string(target.mailbox_id) + " LEFT JOIN imap_mailbox_uid u "
                               "ON u.mail_mailbox_id = l.id WHERE l.mail_id IN (" + batch.mail_ids + ")");
    if (rows->get_row_count() != batch.rows.size()) return false;
    const auto uidnext = first_uid + batch.rows.size();
    std::vector<bool> seen(batch.rows.size());
    for (std::size_t i = 0; i < rows->get_row_count(); ++i) {
        const auto row = rows->get_row(i);
        const auto entry = batch.mail_index.find(number(row, "mail_id"));
        if (entry == batch.mail_index.end() || seen[entry->second] || !db_id(number(row, "link_id")) ||
            number(row, "mailbox_id") != target.mailbox_id || number(row, "user_id") != target.user_id ||
            row.at("is_deleted") != "0" || number(row, "uid_mailbox_id") != target.mailbox_id ||
            number(row, "uidvalidity") != target.uidvalidity || number(row, "uidnext") != uidnext ||
            number(row, "uid") != first_uid + entry->second) return false;
        seen[entry->second] = true;
    }
    return true;
}

SmtpSpoolBatchResult confirm_receipt_prefix(WriterTransaction& tx, const SmtpSpoolTarget& target,
                                            const BatchData& batch) {
    const auto conflict = [&] { return SmtpSpoolBatchResult{tx.finish(Publication::conflict), 0}; };
    tx.begin();
    const auto state = lock_batch_target(tx, target);
    if (!state) return conflict();
    const auto receipts = tx.query("SELECT mail_id, sequence, record_hash, mailbox_id, uidvalidity, uid "
                                   "FROM smtp_spool_publish_receipt WHERE mail_id IN (" + batch.mail_ids + ") FOR SHARE");
    const auto prefix = receipts->get_row_count();
    if (prefix == 0 || prefix > batch.rows.size()) return conflict();
    std::vector<uint64_t> uids(prefix);
    for (std::size_t i = 0; i < prefix; ++i) {
        const auto row = receipts->get_row(i);
        const auto entry = batch.mail_index.find(number(row, "mail_id"));
        if (entry == batch.mail_index.end() || entry->second >= prefix || uids[entry->second] != 0) return conflict();
        const auto& expected = batch.rows[entry->second];
        const auto uid = number(row, "uid");
        if (number(row, "sequence") != expected.sequence || row.at("record_hash") != expected.hash ||
            number(row, "mailbox_id") != target.mailbox_id || number(row, "uidvalidity") != target.uidvalidity ||
            uid == 0 || uid >= state->uidnext) return conflict();
        uids[entry->second] = uid;
    }
    // On the exceptional replay path reject any live disagreement or orphaned
    // suffix, not just a mismatched receipt. This transaction performs no inserts.
    uint64_t previous_uid = 0;
    for (std::size_t i = 0; i < batch.rows.size(); ++i) {
        const auto& row = batch.rows[i];
        const auto live = observe(tx, target, row.mail, row.db_subject, state->uidnext);
        if (i < prefix) {
            if (live.evidence != Evidence::exact || live.uid != uids[i] || live.uid <= previous_uid) return conflict();
            previous_uid = live.uid;
        } else if (live.evidence != Evidence::absent) {
            return conflict();
        }
    }
    if (!tx.rollback()) return {};
    return {Publication::already_committed, prefix};
}

} // namespace

SmtpSpoolWriter open_smtp_spool_writer(const pr::DBPoolConfig& db, const std::filesystem::path& datadir,
                                      const std::string& address, bool profile) {
    if (!valid_address(address)) throw std::invalid_argument("SMTP spool requires a valid pinned address");
    auto service = std::make_shared<SpoolWriterService>(datadir, false);
    auto pool = open_spool_pool(db, service, 1);
    auto lease = pool->acquire_connection();
    if (!lease->is_valid()) throw std::runtime_error("SMTP durable spool cannot lease its MySQL writer");
    auto target = pin_smtp_spool_target(*lease->operator->(), address);
    lease.reset();
    auto namespace_id = service->namespace_id(db.database);
    auto submit = make_spool_submit(std::move(pool), false, 1, profile);
    return {std::move(target), std::move(namespace_id), std::move(submit)};
}

SmtpSpoolBatchWriter open_smtp_spool_batch_writer(const pr::DBPoolConfig& db, const std::filesystem::path& datadir,
                                                 const std::vector<std::string>& addresses, std::size_t concurrency,
                                                 bool profile, SmtpSpoolRoutedLocatorPolicy routed) {
    if (concurrency != 1 && concurrency != 2 && concurrency != 4)
        throw std::invalid_argument("SMTP spool batching requires one, two, or four writers");
    if (addresses.empty()) throw std::invalid_argument("SMTP spool batching needs at least one pinned address");
    std::set<std::string> distinct_addresses;
    for (const auto& address : addresses) {
        if (!valid_address(address) || !distinct_addresses.insert(address).second)
            throw std::invalid_argument("SMTP spool batching requires valid distinct addresses");
    }
    auto service = std::make_shared<SpoolWriterService>(datadir, true, static_cast<bool>(routed));
    auto pool = open_spool_pool(db, service, concurrency);
    auto lease = pool->acquire_connection();
    if (!lease->is_valid()) throw std::runtime_error("SMTP durable spool cannot lease its MySQL batch writer");
    auto& conn = *lease->operator->();
    require_receipt_table(conn);
    std::vector<SmtpSpoolTarget> targets;
    targets.reserve(addresses.size());
    std::set<uint64_t> mailboxes;
    for (const auto& address : addresses) {
        auto target = pin_smtp_spool_target(conn, address);
        if (!mailboxes.insert(target.mailbox_id).second)
            throw std::runtime_error("SMTP spool batching cannot pin a mailbox twice");
        targets.push_back(std::move(target));
    }
    lease.reset();
    auto namespace_id = service->namespace_id(db.database);
    auto submit = make_spool_submit(std::move(pool), true, concurrency, profile, std::move(routed));
    return {std::move(targets), std::move(namespace_id), std::move(submit)};
}

bool accepts_smtp_spool_locator(std::string_view locator, uint64_t mail_id,
                                const SmtpSpoolRoutedLocatorPolicy& routed) {
    if (!routed) return valid_final_key(locator, mail_id);
    return locator.size() <= kMaxRoutedLocator && storage::valid_routed_mail_body_locator(locator, mail_id) &&
           (*routed)(locator, mail_id);
}

uint64_t smtp_spool_record_mailbox(const DurablePublishRecord& record,
                                   const SmtpSpoolRoutedLocatorPolicy& routed) {
    const auto max_locator = routed ? kMaxRoutedLocator : kMaxLocator;
    if (record.metadata_version != (routed ? kRoutedVersion : kVersion) || record.metadata.size() < kMinPayload ||
        record.metadata.size() > max_payload(max_locator) || !valid_namespace(record.storage_namespace) ||
        !db_id(record.mail_id) || !accepts_smtp_spool_locator(record.body_locator, record.mail_id, routed)) invalid_record();
    PayloadReader payload(record.metadata);
    if (payload.take(kMagic.size()) != (routed ? kRoutedMagic : kMagic) || payload.number() != record.mail_id)
        invalid_record();
    const auto recipient_id = payload.number();
    const auto send_time = payload.number();
    const auto user_id = payload.number();
    const auto mailbox_id = payload.number();
    const auto epoch = payload.number();
    if (!db_id(recipient_id) || send_time == 0 || send_time > kMaxDbId || send_time > kMaxSendTime ||
        !db_id(user_id) || !db_id(mailbox_id) || !uid32(epoch)) invalid_record();
    return mailbox_id;
}

DurablePublishRecord encode_smtp_spool_record(const SmtpSpoolMail& mail, const SmtpSpoolTarget& target,
                                             const std::string& storage_namespace,
                                             const SmtpSpoolRoutedLocatorPolicy& routed) {
    if (!valid_target(target) || !valid_namespace(storage_namespace) || !valid_mail(mail, routed)) invalid_record();
    // Both profiles encode six unsigned big-endian 64-bit scalars and five
    // length-prefixed byte strings (u32be). The distinct magic is receipt-bound.
    std::string payload(routed ? kRoutedMagic : kMagic);
    put_uint(payload, mail.mail_id);
    put_uint(payload, mail.recipient_id);
    put_uint(payload, static_cast<uint64_t>(mail.send_time));
    put_uint(payload, target.user_id);
    put_uint(payload, target.mailbox_id);
    put_uint(payload, target.uidvalidity);
    put_text(payload, storage_namespace);
    put_text(payload, mail.body_locator);
    put_text(payload, target.address);
    put_text(payload, mail.sender);
    put_text(payload, mail.subject);
    return {mail.mail_id, storage_namespace, mail.body_locator, routed ? kRoutedVersion : kVersion, std::move(payload)};
}

SmtpSpoolMail decode_smtp_spool_record(const DurablePublishRecord& record, const SmtpSpoolTarget& target,
                                       const std::string& storage_namespace,
                                       const SmtpSpoolRoutedLocatorPolicy& routed) {
    const auto max_locator = routed ? kMaxRoutedLocator : kMaxLocator;
    if (record.metadata_version != (routed ? kRoutedVersion : kVersion) ||
        record.metadata.size() > max_payload(max_locator) ||
        !valid_target(target) || !valid_namespace(storage_namespace) || record.storage_namespace != storage_namespace ||
        !db_id(record.mail_id) || !accepts_smtp_spool_locator(record.body_locator, record.mail_id, routed)) invalid_record();

    PayloadReader payload(record.metadata);
    if (payload.take(kMagic.size()) != (routed ? kRoutedMagic : kMagic) || payload.number() != record.mail_id)
        invalid_record();
    const auto recipient_id = payload.number();
    const auto send_time = payload.number();
    if (!db_id(recipient_id) || send_time == 0 || send_time > kMaxDbId || send_time > kMaxSendTime ||
        payload.number() != target.user_id || payload.number() != target.mailbox_id || payload.number() != target.uidvalidity ||
        payload.text(kMaxNamespace) != storage_namespace || payload.text(max_locator) != record.body_locator ||
        payload.text(kMaxAddress) != target.address) invalid_record();
    const auto sender = payload.text(kMaxAddress);
    const auto subject = payload.text(kMaxSubject);
    if (!bounded_address(sender) || !payload.empty()) invalid_record();
    return {record.mail_id, recipient_id, static_cast<int64_t>(send_time), record.body_locator,
            std::string(sender), std::string(subject)};
}

namespace {

Publication publish_smtp_spool_impl(pr::IDBConnection& conn, const SmtpSpoolTarget& target,
                                    const SmtpSpoolMail& mail, uint64_t* commit_us) {
    if (!valid_target(target) || !valid_mail(mail)) return Publication::conflict;
    WriterTransaction tx(conn, commit_us);
    try {
        if (conn.dialect() != pr::IDBConnection::Dialect::MySQL) return Publication::conflict;
        const auto target_sql = build_target_select(target.address, true);
        const auto subject = sql::clip_subject_for_db(mail.subject);
        tx.begin();
        const auto before = read_target(*tx.query(target_sql), target.address);
        if (!before || !before->matches(target)) return tx.finish(Publication::conflict);

        // Current/locking reads under the same transaction and the locked INBOX
        // state. No partial row set is repairable in this no-delete fixture.
        const auto prior = observe(tx, target, mail, subject, before->uidnext);
        if (prior.evidence == Evidence::exact) return tx.finish(Publication::already_committed);
        if (prior.evidence != Evidence::absent || before->uidnext == kMaxUidNext)
            return tx.finish(Publication::conflict);

        tx.insert(sql::build_insert_mail(mail.mail_id, mail.subject, mail.body_locator,
                                        static_cast<std::time_t>(mail.send_time), &conn));
        tx.insert(sql::build_insert_recipient_single(mail.mail_id, mail.recipient_id, mail.sender,
                                                    target.address, 1, "", &conn));
        tx.insert(sql::build_imap_append_mailbox(), {std::to_string(mail.mail_id), std::to_string(target.mailbox_id),
                                                     std::to_string(target.user_id)});

        // A successful execute() alone proves neither the exact stored bytes nor
        // that the real membership trigger allocated the next UID in our epoch.
        const auto after = read_target(*tx.query(target_sql), target.address);
        if (!after || !after->matches(target) || after->uidnext != before->uidnext + 1)
            return tx.finish(Publication::conflict);
        const auto written = observe(tx, target, mail, subject, after->uidnext);
        if (written.evidence != Evidence::exact || written.uid != before->uidnext)
            return tx.finish(Publication::conflict);
        return tx.commit();
    } catch (const StatementFailure& failure) {
        return tx.finish(failure.result);
    } catch (...) {
        // An exception may have interrupted the driver after server execution.
        // The guard closes the session instead of issuing more SQL on it.
        return Publication::retry;
    }
}

SmtpSpoolBatchResult publish_smtp_spool_batch_impl(pr::IDBConnection& conn, const SmtpSpoolTarget& target,
                                                  const std::vector<DurablePublishEntry>& entries,
                                                  const std::string& storage_namespace, uint64_t* commit_us,
                                                  const SmtpSpoolRoutedLocatorPolicy& routed) {
    WriterTransaction tx(conn, commit_us);
    const auto conflict = [&] { return SmtpSpoolBatchResult{tx.finish(Publication::conflict), 0}; };
    try {
        if (conn.dialect() != pr::IDBConnection::Dialect::MySQL) return {Publication::conflict, 0};
        const auto batch = [&]() -> std::optional<BatchData> {
            try { return prepare_batch(target, entries, storage_namespace, routed); }
            catch (const std::invalid_argument&) { return std::nullopt; }
        }();
        if (!batch) return {Publication::conflict, 0};
        tx.begin();
        const auto before = lock_batch_target(tx, target);
        if (!before) return conflict();

        const bool has_capacity = batch->rows.size() <= kMaxUidNext - before->uidnext;
        try {
            tx.insert(build_receipt_insert(target, *batch, before->uidnext, has_capacity), InsertKind::batch_receipt);
        } catch (const StatementFailure& failure) {
            if (!failure.receipt_collision) throw;
            // Do not inspect receipt evidence in the failed transaction, and
            // do not use this lease if rollback could not be confirmed.
            if (!tx.rollback()) return {};
            return confirm_receipt_prefix(tx, target, *batch);
        }
        if (!has_capacity) return conflict();

        tx.insert(batch->mails, InsertKind::batch_data);
        tx.insert(batch->recipients, InsertKind::batch_data);
        tx.insert(batch->memberships, InsertKind::batch_data);
        if (!verify_batch_uids(tx, target, *batch, before->uidnext)) return conflict();
        return {tx.commit(), batch->rows.size()};
    } catch (const StatementFailure& failure) {
        return {tx.finish(failure.result), 0};
    } catch (...) {
        // If a driver operation threw in an active transaction (including
        // COMMIT), the guard discards the lease without sending more SQL.
        return {};
    }
}

} // namespace

SmtpSpoolPublication publish_smtp_spool(pr::IDBConnection& conn, const SmtpSpoolTarget& target,
                                      const SmtpSpoolMail& mail) {
    return publish_smtp_spool_impl(conn, target, mail, nullptr);
}

SmtpSpoolBatchResult publish_smtp_spool_batch(pr::IDBConnection& conn, const SmtpSpoolTarget& target,
                                             const std::vector<DurablePublishEntry>& entries,
                                             const std::string& storage_namespace,
                                             const SmtpSpoolRoutedLocatorPolicy& routed) {
    return publish_smtp_spool_batch_impl(conn, target, entries, storage_namespace, nullptr, routed);
}

} // namespace mail_system::persist_storage
