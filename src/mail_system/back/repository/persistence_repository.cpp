#include "mail_system/back/repository/persistence_repository.h"
#include "mail_system/back/common/safe_parse.h"
#include "mail_system/back/common/logger.h"
#include "mail_system/back/db/mariadb_pool.h"
#include "mail_system/back/db/mysql_pool.h"
#include "mail_system/back/db/mysql_service.h"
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
#include <limits>
#include <memory>
#include <set>
#include <optional>
#include <string>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace mail_system::repository {

bool inbound_spool_queueable_recipient(std::string_view address) noexcept {
    const auto at = address.find('@');
    if (address.size() > 255 || at == std::string_view::npos || !at || at > 64 || at + 1 == address.size()) return false;
    const auto alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
    constexpr std::string_view atext = "!#$%&'*+-/=?^_`{|}~";
    bool after_dot = true;
    for (const auto c : address.substr(0, at)) {
        if (c == '.') {
            if (after_dot) return false;
        } else if (!alnum(c) && atext.find(c) == std::string_view::npos) {
            return false;
        }
        after_dot = c == '.';
    }
    if (after_dot) return false;
    const auto host = address.substr(at + 1);
    for (size_t begin = 0;;) {
        const auto end = host.find('.', begin);
        const auto label = host.substr(begin, end == std::string_view::npos ? end : end - begin);
        if (label.empty() || label.size() > 63 || !alnum(label.front()) || !alnum(label.back()) ||
            !std::all_of(label.begin(), label.end(), [&](char c) { return alnum(c) || c == '-'; })) return false;
        if (end == std::string_view::npos) return true;
        begin = end + 1;
    }
}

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
using SpoolDisposition = InboundSpoolDisposition;
constexpr auto kSpoolReceipt = "SELECT mail_id, record_digest, outcome FROM smtp_inbound_spool_receipts "
                               "WHERE journal_uuid=? AND `sequence`=CAST(? AS UNSIGNED)";
constexpr auto kInsertSpoolReceipt = "INSERT INTO smtp_inbound_spool_receipts "
                                     "(journal_uuid, `sequence`, mail_id, record_digest, outcome) VALUES (?,?,?,?,?)";
constexpr auto kSpoolDuplicateKey = 1062u;
constexpr auto kSpoolUidLimit = std::numeric_limits<uint32_t>::max();
constexpr auto kSpoolIdLimit = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());

bool hex_identity(const std::string& value, size_t length) {
    return value.size() == length && std::all_of(value.begin(), value.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
bool spool_db_id(uint64_t id) { return id && id <= kSpoolIdLimit; }
bool spool_writer_generation(const std::string& value) {
    return hex_identity(value, 32) && value.find_first_not_of('0') != std::string::npos;
}

bool spool_server_uuid(const std::string& value) {
    if (value.size() != 36) return false;
    bool nonzero = false;
    for (size_t i = 0; i < value.size(); ++i) {
        const auto c = value[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
            if (c != '0') nonzero = true;
        }
    }
    return nonzero;
}

using SpoolBackend = InboundSpoolWriterBackend;
using SpoolPublication = InboundSpoolPublication;

bool spool_connection_matches(pr::IDBConnection& conn, SpoolBackend backend) {
    if (backend == SpoolBackend::mysql) return dynamic_cast<MySQLConnection*>(&conn) != nullptr;
#ifdef HAVE_MARIADB
    return backend == SpoolBackend::mariadb && is_mariadb_connection(conn);
#else
    return false;
#endif
}

std::optional<InboundSpoolWriterIdentity> read_spool_writer(pr::IDBConnection& connection,
                                                           const std::string& expected_schema,
                                                           const std::string* maria_relay_uuid = nullptr) {
    if (expected_schema.empty() || expected_schema.size() > 256 || expected_schema.find('\0') != std::string::npos ||
        !connection.is_connected()) return std::nullopt;
    if (maria_relay_uuid) {
        if (!spool_writer_generation(*maria_relay_uuid)) return std::nullopt;
        // MariaDB does not expose the Oracle MySQL server_uuid. The marker is
        // scoped to this DB generation and held stable through a replay transaction.
        const auto rows = connection.query(
            "SELECT DATABASE() AS schema_name, VERSION() AS version, @@GLOBAL.read_only AS ro, "
            "@@GLOBAL.innodb_flush_log_at_trx_commit AS flush_on_commit, @@GLOBAL.log_bin AS binlog, "
            "@@GLOBAL.sync_binlog AS sync_binlog, @@SESSION.check_constraint_checks AS check_constraints "
            "FROM DUAL", {});
        if (!rows || rows->get_row_count() != 1 || rows->get_value(0, "schema_name") != expected_schema ||
            rows->get_value(0, "version").find("MariaDB") == std::string::npos || rows->get_value(0, "ro") != "0" ||
            rows->get_value(0, "flush_on_commit") != "1" || rows->get_value(0, "check_constraints") != "1") return std::nullopt;
        const auto binlog = rows->get_value(0, "binlog");
        if (binlog != "0" && (binlog != "1" || rows->get_value(0, "sync_binlog") != "1")) return std::nullopt;
        const auto marker = connection.query("SELECT id, writer_uuid FROM smtp_relay_spool_writer_identity LOCK IN SHARE MODE", {});
        if (!marker || marker->get_row_count() != 1 || marker->get_value(0, "id") != "1" ||
            marker->get_value(0, "writer_uuid") != *maria_relay_uuid) return std::nullopt;
        return InboundSpoolWriterIdentity{expected_schema, {}, SpoolBackend::mariadb, *maria_relay_uuid};
    }
    const auto rows = connection.query("SELECT DATABASE() AS schema_name, @@GLOBAL.server_uuid AS server_uuid, "
                                       "@@GLOBAL.read_only AS ro, @@GLOBAL.super_read_only AS sro, "
                                       "@@GLOBAL.innodb_flush_log_at_trx_commit AS flush_on_commit, "
                                       "@@GLOBAL.log_bin AS binlog, @@GLOBAL.sync_binlog AS sync_binlog", {});
    if (!rows || rows->get_row_count() != 1 || rows->get_value(0, "ro") != "0" || rows->get_value(0, "sro") != "0" ||
        rows->get_value(0, "flush_on_commit") != "1") return std::nullopt;
    const auto binlog = rows->get_value(0, "binlog");
    if (binlog != "0" && (binlog != "1" || rows->get_value(0, "sync_binlog") != "1")) return std::nullopt;
    auto schema = rows->get_value(0, "schema_name");
    auto uuid = rows->get_value(0, "server_uuid");
    if (schema != expected_schema || !spool_server_uuid(uuid)) return std::nullopt;
    return InboundSpoolWriterIdentity{std::move(schema), std::move(uuid)};
}

bool spool_receipt_columns_match(pr::IDBConnection& conn) {
    // Match migration_smtp_inbound_spool_receipts.sql, not just the projection
    // used for replay. A mismatched type, charset or default must fail startup.
    const auto columns = conn.query(
        "SELECT COLUMN_NAME AS name, DATA_TYPE AS data_type, COLUMN_TYPE AS column_type, "
        "IS_NULLABLE AS nullable, CHARACTER_SET_NAME AS charset, COLLATION_NAME AS collation_name, "
        "COLUMN_DEFAULT IS NULL AS default_is_null, LOWER(COLUMN_DEFAULT) AS default_value, EXTRA AS extra "
        "FROM INFORMATION_SCHEMA.COLUMNS WHERE CAST(TABLE_SCHEMA AS BINARY)=CAST(DATABASE() AS BINARY) "
        "AND CAST(TABLE_NAME AS BINARY)='smtp_inbound_spool_receipts' ORDER BY ORDINAL_POSITION", {});
    static constexpr struct {
        const char* name;
        const char* type;
        const char* full_type;
        const char* display_width_type;
        bool ascii;
    } expected[]{
        {"journal_uuid", "char", "char(32)", "", true},
        {"sequence", "bigint", "bigint unsigned", "bigint(20) unsigned", false},
        {"mail_id", "bigint", "bigint unsigned", "bigint(20) unsigned", false},
        {"record_digest", "char", "char(64)", "", true},
        {"outcome", "smallint", "smallint unsigned", "smallint(5) unsigned", false},
        {"created_at", "timestamp", "timestamp", "", false},
    };
    if (!columns || columns->get_row_count() != sizeof(expected) / sizeof(expected[0])) return false;
    for (size_t i = 0; i < columns->get_row_count(); ++i) {
        const auto& spec = expected[i];
        const auto type = columns->get_value(i, "column_type");
        if (columns->get_value(i, "name") != spec.name || columns->get_value(i, "data_type") != spec.type ||
            (type != spec.full_type && (!*spec.display_width_type || type != spec.display_width_type)) ||
            columns->get_value(i, "nullable") != "NO" || columns->get_value(i, "charset") != (spec.ascii ? "ascii" : "") ||
            columns->get_value(i, "collation_name") != (spec.ascii ? "ascii_bin" : "")) return false;
        const auto extra = lower(columns->get_value(i, "extra"));
        if (i == 5) {
            const auto value = columns->get_value(i, "default_value");
            if (columns->get_value(i, "default_is_null") != "0" ||
                (value != "current_timestamp" && value != "current_timestamp()") ||
                (!extra.empty() && extra != "default_generated")) return false;
        } else if (columns->get_value(i, "default_is_null") != "1" || !extra.empty()) return false;
    }
    return true;
}

std::string compact_schema_sql(std::string sql) {
    sql.erase(std::remove_if(sql.begin(), sql.end(), [](unsigned char c) { return c == '`' || std::isspace(c); }), sql.end());
    return lower(std::move(sql));
}

void check_spool_receipt_schema(pr::IDBConnection& conn, SpoolBackend backend) {
    const auto key = conn.query(
        "SELECT INDEX_NAME AS index_name, COLUMN_NAME AS name, SUB_PART IS NULL AS unprefixed "
        "FROM INFORMATION_SCHEMA.STATISTICS WHERE CAST(TABLE_SCHEMA AS BINARY)=CAST(DATABASE() AS BINARY) "
        "AND CAST(TABLE_NAME AS BINARY)='smtp_inbound_spool_receipts' AND NON_UNIQUE=0 ORDER BY SEQ_IN_INDEX", {});
    const auto foreign_keys = conn.query(
        "SELECT COUNT(*) AS n FROM INFORMATION_SCHEMA.REFERENTIAL_CONSTRAINTS "
        "WHERE CAST(CONSTRAINT_SCHEMA AS BINARY)=CAST(DATABASE() AS BINARY) "
        "AND CAST(TABLE_NAME AS BINARY)='smtp_inbound_spool_receipts'", {});
    if (!key || key->get_row_count() != 2 || key->get_value(0, "name") != "journal_uuid" ||
        key->get_value(1, "name") != "sequence" || key->get_value(0, "index_name") != "PRIMARY" ||
        key->get_value(1, "index_name") != "PRIMARY" || key->get_value(0, "unprefixed") != "1" ||
        key->get_value(1, "unprefixed") != "1" ||
        !foreign_keys || foreign_keys->get_row_count() != 1 || foreign_keys->get_value(0, "n") != "0")
        throw std::runtime_error("Inbound spool requires the canonical receipt key and no secondary unique or foreign keys");

    const auto checks = backend == SpoolBackend::mariadb ? conn.query(
        // MariaDB CHECKs are enforced by check_constraint_checks, gated per lease.
        "SELECT CHECK_CLAUSE AS check_expression, 'YES' AS enforced FROM INFORMATION_SCHEMA.CHECK_CONSTRAINTS "
        "WHERE CAST(CONSTRAINT_SCHEMA AS BINARY)=CAST(DATABASE() AS BINARY) "
        "AND CAST(TABLE_NAME AS BINARY)='smtp_inbound_spool_receipts'", {}) : conn.query(
        "SELECT c.CHECK_CLAUSE AS check_expression, t.ENFORCED AS enforced FROM INFORMATION_SCHEMA.TABLE_CONSTRAINTS t "
        "JOIN INFORMATION_SCHEMA.CHECK_CONSTRAINTS c ON CAST(c.CONSTRAINT_SCHEMA AS BINARY)=CAST(t.CONSTRAINT_SCHEMA AS BINARY) "
        "AND CAST(c.CONSTRAINT_NAME AS BINARY)=CAST(t.CONSTRAINT_NAME AS BINARY) WHERE t.CONSTRAINT_TYPE='CHECK' "
        "AND CAST(t.TABLE_SCHEMA AS BINARY)=CAST(DATABASE() AS BINARY) "
        "AND CAST(t.TABLE_NAME AS BINARY)='smtp_inbound_spool_receipts'", {});
    if (!checks || checks->get_row_count() != 1 || checks->get_value(0, "enforced") != "YES")
        throw std::runtime_error("Inbound spool requires the single enforced receipt CHECK constraint");
    const auto clause = compact_schema_sql(checks->get_value(0, "check_expression"));
    // Accept the migration spelling and MySQL's parenthesized rendering.
    if (clause != "sequence>0andmail_id>0andoutcomein(1,2)" && clause != "(sequence>0andmail_id>0andoutcomein(1,2))" &&
        clause != "(sequence>0)and(mail_id>0)and(outcomein(1,2))" && clause != "((sequence>0)and(mail_id>0)and(outcomein(1,2)))")
        throw std::runtime_error("Inbound spool receipt CHECK constraint differs from the migration");
}

void check_mail_outbox_schema(pr::IDBConnection& conn) {
    const auto tables = conn.query(
        "SELECT COUNT(*) AS n FROM INFORMATION_SCHEMA.TABLES "
        "WHERE CAST(TABLE_SCHEMA AS BINARY)=CAST(DATABASE() AS BINARY) AND ENGINE='InnoDB' AND TABLE_TYPE='BASE TABLE' "
        "AND CAST(TABLE_NAME AS BINARY)='mail_outbox'", {});
    if (!tables || tables->get_row_count() != 1 || tables->get_value(0, "n") != "1" ||
        !conn.query("SELECT id, mail_id, sender, recipient, status, priority, attempt_count, max_attempts, "
                    "next_attempt_at, lease_owner, lease_until FROM mail_outbox LIMIT 0", {}))
        throw std::runtime_error("Inbound spool requires the transactional mail outbox schema");
}

void check_maria_spool_schema(pr::IDBConnection& conn) {
    const auto tables = conn.query(
        "SELECT COUNT(*) AS n FROM INFORMATION_SCHEMA.TABLES "
        "WHERE CAST(TABLE_SCHEMA AS BINARY)=CAST(DATABASE() AS BINARY) AND ENGINE='InnoDB' AND TABLE_TYPE='BASE TABLE' "
        "AND CAST(TABLE_NAME AS BINARY) IN ('mails','mail_recipients','attachments',"
        "'smtp_relay_spool_writer_identity','smtp_inbound_spool_receipts')", {});
    if (!tables || tables->get_row_count() != 1 || tables->get_value(0, "n") != "5" || !spool_receipt_columns_match(conn))
        throw std::runtime_error("MariaDB relay spool requires transactional tables and the exact receipt column schema");
    check_spool_receipt_schema(conn, SpoolBackend::mariadb);
    check_mail_outbox_schema(conn);
    if (!conn.query("SELECT id, subject, body_path, send_time FROM mails LIMIT 0", {}) ||
        !conn.query("SELECT id, mail_id, sender, recipient, status, source_message_id FROM mail_recipients LIMIT 0", {}) ||
        !conn.query("SELECT mail_id, filename, filepath, file_size, mime_type FROM attachments LIMIT 0", {}))
        throw std::runtime_error("MariaDB relay spool requires the mail, recipient and attachment schemas");
    const auto triggers = conn.query(
        "SELECT COUNT(*) AS n FROM INFORMATION_SCHEMA.TRIGGERS "
        "WHERE CAST(TRIGGER_SCHEMA AS BINARY)=CAST(DATABASE() AS BINARY) "
        "AND CAST(EVENT_OBJECT_TABLE AS BINARY) IN ('mails','mail_recipients','attachments','mail_outbox',"
        "'smtp_relay_spool_writer_identity','smtp_inbound_spool_receipts')", {});
    if (!triggers || triggers->get_row_count() != 1 || triggers->get_value(0, "n") != "0")
        throw std::runtime_error("MariaDB relay spool requires relay publication tables without triggers");
}

void check_spool_schema(pr::IDBConnection& conn) {
    const auto tables = conn.query(
        "SELECT COUNT(*) AS n FROM INFORMATION_SCHEMA.TABLES "
        "WHERE CAST(TABLE_SCHEMA AS BINARY)=CAST(DATABASE() AS BINARY) AND ENGINE='InnoDB' AND TABLE_TYPE='BASE TABLE' "
        "AND CAST(TABLE_NAME AS BINARY) IN ('mails','mail_recipients','mailboxes','mail_mailbox','imap_mailbox_uid',"
        "'imap_mailbox_state','imap_uid_schema','attachments','users','smtp_inbound_spool_receipts')", {});
    if (!tables || tables->get_row_count() != 1 || tables->get_value(0, "n") != "10" || !spool_receipt_columns_match(conn))
        throw std::runtime_error("Inbound spool requires transactional tables and the exact receipt column schema");
    check_spool_receipt_schema(conn, SpoolBackend::mysql);

    const auto triggers = conn.query(
        "SELECT TRIGGER_NAME AS name, EVENT_OBJECT_TABLE AS table_name, ACTION_TIMING AS timing, "
        "EVENT_MANIPULATION AS event_name, ACTION_STATEMENT AS body "
        "FROM INFORMATION_SCHEMA.TRIGGERS WHERE CAST(TRIGGER_SCHEMA AS BINARY)=CAST(DATABASE() AS BINARY) "
        "AND (CAST(TRIGGER_NAME AS BINARY) IN ('after_mailbox_insert_imap_uid32','after_mail_mailbox_insert_imap_uid32') "
        "OR CAST(EVENT_OBJECT_TABLE AS BINARY)='smtp_inbound_spool_receipts')", {});
    bool mailbox_trigger = false, link_trigger = false;
    if (triggers && triggers->get_row_count() == 2) {
        for (size_t i = 0; i < triggers->get_row_count(); ++i) {
            if (triggers->get_value(i, "timing") != "AFTER" || triggers->get_value(i, "event_name") != "INSERT") continue;
            const auto name = triggers->get_value(i, "name"), table = triggers->get_value(i, "table_name");
            const auto body = compact_schema_sql(triggers->get_value(i, "body"));
            // Catch missing/wrong-version/no-op triggers, not arbitrary DBA-written trigger semantics.
            mailbox_trigger |= name == "after_mailbox_insert_imap_uid32" && table == "mailboxes" &&
                body.find("insertintoimap_mailbox_state(mailbox_id,uidvalidity,uidnext)values(") != std::string::npos &&
                body.find("updateimap_uid_schemasetnext_uidvalidity=") != std::string::npos;
            link_trigger |= name == "after_mail_mailbox_insert_imap_uid32" && table == "mail_mailbox" &&
                body.find("insertintoimap_mailbox_uid(mail_mailbox_id,mailbox_id,uid)values(") != std::string::npos &&
                body.find("updateimap_mailbox_statesetuidnext=") != std::string::npos;
        }
    }
    if (!mailbox_trigger || !link_trigger)
        throw std::runtime_error("Inbound spool requires the IMAP UID32 AFTER INSERT triggers and no receipt triggers");
    const auto uid = conn.query("SELECT ready FROM imap_uid_schema WHERE id=1", {});
    if (!uid || uid->get_row_count() != 1 || uid->get_value(0, "ready") != "1")
        throw std::runtime_error("Inbound spool requires the ready IMAP UID32 schema");
}

// This function sees only the immutable receipt table. A positive comparison
// does not need the body, user, mail, mailbox or UID rows to still exist.
SpoolDisposition match_spool_receipt(const std::shared_ptr<pr::IDBResult>& rows, uint64_t expected_mail_id,
                                     const std::string& digest, bool allow_deduplication) {
    if (!rows) return SpoolDisposition::retry;
    if (!rows->get_row_count()) return SpoolDisposition::none;
    uint64_t id = 0;
    if (rows->get_row_count() != 1 || !parse_uint(rows->get_value(0, "mail_id"), id) || id != expected_mail_id ||
        rows->get_value(0, "record_digest") != digest) return SpoolDisposition::conflict;
    const auto outcome = rows->get_value(0, "outcome");
    if (outcome == "1") return SpoolDisposition::committed;
    if (outcome == "2" && allow_deduplication) return SpoolDisposition::deduplicated;
    return SpoolDisposition::conflict;
}

bool valid_spool_payload(const PersistenceRequest& request, std::vector<size_t>& local_positions) {
    const auto& message = *request.message;
    const auto& replay = *request.inbound_spool;
    const auto& targets = replay.targets;
    const auto& relays = replay.relay_recipients;
    const bool legacy_local = replay.publication == SpoolPublication::local;
    auto has_nul = [](const std::string& text) { return text.find('\0') != std::string::npos; };
    if (request.body_storage_shard.value_or(0) != 0 || message.save_sent_copy || message.to.empty() ||
        message.to.size() > 256 || message.ids.size() != message.to.size() ||
        targets.size() > message.to.size() || relays.size() != message.to.size() - targets.size() ||
        message.from.size() > 255 || has_nul(message.from) || message.source_message_id.size() > 255 ||
        has_nul(message.source_message_id) || message.subject.size() > 16 * 1024 || message.body_path.empty() ||
        message.body_path.size() > 512 || has_nul(message.body_path) || storage::is_pending_local_segment_key(message.body_path) ||
        message.send_time <= 0 || message.attachments.size() > 1024 ||
        request.options.local_domains.empty() ||
        std::any_of(request.options.local_domains.begin(), request.options.local_domains.end(),
                    [](const auto& d) { return d.empty() || d.size() > 255; })) return false;
    if ((legacy_local && !relays.empty()) || (replay.publication == SpoolPublication::relay && !targets.empty()) ||
        (!legacy_local && message.from.find_first_of("\r\n") != std::string::npos) ||
        (!relays.empty() && (!request.options.max_attempts || request.options.max_attempts > std::numeric_limits<int>::max())))
        return false;
    std::set<uint64_t> ids, users, mailboxes;
    std::set<std::string> addresses;
    // 本域集合判定：local target 域必须命中，relay 域必须不命中
    const auto in_local_domains = [&](const std::string& d) {
        return std::any_of(request.options.local_domains.begin(),
                           request.options.local_domains.end(),
                           [&](const auto& x) { return lower(x) == d; });
    };
    size_t relay_index = 0;
    local_positions.reserve(targets.size());
    // Walk the original envelope. Replay may validate the pinned partition but
    // must not recreate it from today's aliases, users or outbound policy.
    for (size_t i = 0; i < message.to.size(); ++i) {
        const auto& address = message.to[i];
        if (!spool_db_id(message.ids[i]) || !ids.insert(message.ids[i]).second ||
            (!legacy_local && !addresses.insert(lower(address)).second)) return false;
        const auto target_index = local_positions.size();
        if (target_index < targets.size() && targets[target_index].address == address) {
            const auto& target = targets[target_index];
            if (address.empty() || address.size() > 255 || address.front() == '@' || has_nul(address) ||
                !in_local_domains(domain(address)) || !spool_db_id(target.user_id) || !spool_db_id(target.mailbox_id) ||
                !target.uidvalidity || !users.insert(target.user_id).second || !mailboxes.insert(target.mailbox_id).second)
                return false;
            local_positions.push_back(i);
        } else if (relay_index < relays.size() && relays[relay_index] == address &&
                   inbound_spool_queueable_recipient(address) && !in_local_domains(domain(address))) {
            ++relay_index;
        } else {
            return false;
        }
    }
    if (local_positions.size() != targets.size() || relay_index != relays.size()) return false;
    return std::all_of(message.attachments.begin(), message.attachments.end(), [&](const auto& attachment) {
        return attachment.filename.size() <= 1024 && attachment.filepath.size() <= 255 && !has_nul(attachment.filepath) &&
               attachment.mime_type.size() <= 1024 && attachment.file_size <= kSpoolIdLimit;
    });
}

// The engine calls this synchronous operation on its replay worker.
// All writes use one lease and one transaction; the normal async path below is unchanged.
PersistenceResult persist_spooled_inbound(const PersistenceRequest& request,
                                          const std::shared_ptr<router::IShardRouter>& router,
                                          const std::optional<InboundSpoolWriterIdentity>& writer) {
    PersistenceResult result;
    std::shared_ptr<DatabaseOwner> database;
    pr::IDBConnection* conn = nullptr;
    bool transaction = false;
    auto rollback = [&] {
        if (!transaction) return;
        transaction = false;
        bool ok = false;
        try { if (conn->is_connected()) ok = conn->rollback(); } catch (...) {}
        if (!ok) disconnect(database);
        result.transaction = ok ? PersistenceTransaction::rolled_back : PersistenceTransaction::rollback_failed;
    };
    auto failed = [&](SpoolDisposition disposition, const char* error) {
        rollback();
        result.inbound_spool = disposition;
        result.error = error;
        return std::move(result);
    };
    auto confirmed = [&](SpoolDisposition outcome, bool replayed) {
        result.inbound_spool = outcome;
        result.spool_replayed = replayed;
        result.disposition = outcome == SpoolDisposition::committed ? PersistenceDisposition::committed
                                                                     : PersistenceDisposition::deduplicated;
        result.transaction = PersistenceTransaction::committed;
        result.db_failure.reset();
        return std::move(result);
    };
    auto stopped = [&] { return failed(SpoolDisposition::retry, "Inbound spool publication stopped before commit"); };
    try {
        if (retry_cancelled(request)) return stopped();
        const auto& replay = *request.inbound_spool;
        const bool legacy_local = replay.publication == SpoolPublication::local;
        const bool relay = replay.publication == SpoolPublication::relay;
        if (!legacy_local && !relay && replay.publication != SpoolPublication::submission)
            return failed(SpoolDisposition::conflict, "Invalid inbound spool publication mode");
        const auto backend = relay ? SpoolBackend::mariadb : SpoolBackend::mysql;
        if (!writer || writer->backend != backend || writer->schema_name.empty() ||
            (relay ? !spool_writer_generation(writer->writer_generation) : !spool_server_uuid(writer->server_uuid)))
            return failed(SpoolDisposition::retry, "Inbound spool requires a verified writer identity for this publication mode");
        auto pool = router && router->shard_count() == 1 ? router->get_db_pool(0) : nullptr;
        if (!std::dynamic_pointer_cast<MySQLPool>(pool) || (!relay && !MySQLService::prepare_worker_thread()))
            return failed(SpoolDisposition::retry, "Inbound spool requires a single writer shard");
        database = std::make_shared<DatabaseOwner>(pool, request.trace.get());
        if (!database->valid() || !spool_connection_matches(*database->connection(), backend))
            return failed(SpoolDisposition::retry, "Inbound spool database unavailable");
        conn = database->connection();
        auto db_retry = [&](const char* stage) {
            result.db_failure = capture_db_failure(*conn, stage);
            if (result.db_failure) {
                const auto& sqlstate = result.db_failure->error.sqlstate;
                if (sqlstate.compare(0, 2, "22") == 0 || sqlstate.compare(0, 2, "42") == 0) {
                    LOG_PERSISTENT_QUEUE_WARN("Inbound spool publication blocked stage={} errno={} sqlstate={}",
                                              stage, result.db_failure->error.native_code, sqlstate);
                    return failed(SpoolDisposition::conflict, "Inbound spool database operation failed");
                }
            }
            return failed(SpoolDisposition::retry, "Inbound spool database operation failed");
        };
        auto same_writer = [&](pr::IDBConnection& session) {
            const auto actual = read_spool_writer(session, writer->schema_name, relay ? &writer->writer_generation : nullptr);
            return actual && actual->server_uuid == writer->server_uuid && actual->writer_generation == writer->writer_generation;
        };
        if (request.trace) request.trace->mark(SmtpStage::begin);
        transaction = true; // Even a throwing begin can have reached the server.
        if (!conn->begin_transaction()) return db_retry("begin_inbound_spool");
        if (!same_writer(*conn)) return db_retry("verify_inbound_spool_writer");
        if (!request.message || !spool_db_id(request.message->id) || !replay.sequence ||
            !hex_identity(replay.journal_uuid, 32) || replay.journal_uuid.find_first_not_of('0') == std::string::npos ||
            !hex_identity(replay.record_digest, 64))
            return failed(SpoolDisposition::conflict, "Invalid inbound spool receipt identity");
        const auto& message = *request.message;
        const auto mail_id = std::to_string(message.id);
        const std::vector<std::string> key{replay.journal_uuid, std::to_string(replay.sequence)};
        auto receipt = [&](pr::IDBConnection& session, bool lock) {
            return match_spool_receipt(session.query(lock ? std::string(kSpoolReceipt) + " FOR UPDATE" : kSpoolReceipt, key),
                                       message.id, replay.record_digest, legacy_local);
        };
        auto receipt_success = [](SpoolDisposition outcome) {
            return outcome == SpoolDisposition::committed || outcome == SpoolDisposition::deduplicated;
        };
        const auto prior = receipt(*conn, true);
        if (prior == SpoolDisposition::retry) return db_retry("read_inbound_spool_receipt");
        if (prior == SpoolDisposition::conflict)
            return failed(prior, "Inbound spool receipt conflicts with record");
        if (receipt_success(prior)) {
            rollback(); // End the read-only locking transaction, not the confirmed publication.
            return confirmed(prior, true);
        }

        std::vector<size_t> local_positions;
        if (!valid_spool_payload(request, local_positions))
            return failed(SpoolDisposition::conflict, "Invalid inbound spool message or target metadata");
        if (!replay.verify_body || !replay.verify_body())
            return failed(SpoolDisposition::retry, "Inbound spool body verification failed");

        const auto& targets = replay.targets;
        if (!targets.empty()) {
            const auto gate = conn->query("SELECT ready FROM imap_uid_schema WHERE id=1 LOCK IN SHARE MODE", {});
            if (!gate) return db_retry("read_inbound_spool_uid_gate");
            if (gate->get_row_count() != 1 || gate->get_value(0, "ready") != "1")
                return failed(SpoolDisposition::retry, "Inbound spool IMAP UID schema is not ready");
        }
        // Stable lock order for records whose recipient lists overlap. Keep
        // the row locks through the receipt/UID commit, never re-resolve aliases.
        std::vector<size_t> order;
        order.reserve(targets.size());
        for (size_t i = 0; i < targets.size(); ++i) order.push_back(i);
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return targets[a].mailbox_id < targets[b].mailbox_id; });
        std::vector<uint32_t> uidnext(targets.size());
        for (auto i : order) {
            if (retry_cancelled(request)) return stopped();
            const auto& target = targets[i];
            const auto rows = conn->query(
                "SELECT u.mail_address, s.uidvalidity, s.uidnext "
                "FROM mailboxes b JOIN users u ON u.id=b.user_id JOIN imap_mailbox_state s ON s.mailbox_id=b.id "
                "WHERE b.id=CAST(? AS UNSIGNED) AND u.id=CAST(? AS UNSIGNED) "
                "AND b.box_type=1 AND b.is_system=1 AND u.status=1 FOR UPDATE",
                {std::to_string(target.mailbox_id), std::to_string(target.user_id)});
            if (!rows) return db_retry("lock_inbound_spool_target");
            if (rows->get_row_count() != 1 || rows->get_value(0, "mail_address") != target.address ||
                parse_imap_nz_number(rows->get_value(0, "uidvalidity")) != target.uidvalidity ||
                !(uidnext[i] = parse_imap_nz_number(rows->get_value(0, "uidnext"))))
                return failed(SpoolDisposition::conflict, "Inbound spool pinned target changed");
        }

        // The receipt miss does not prove there is no equivalent live delivery.
        // Preserve the all-recipient rule, but neither a case/accent-equivalent
        // Message-ID nor a stale recipient row without its pinned inbox UID can
        // justify discarding an accepted record. The first ID predicate can use
        // the existing collation index; the binary predicate is authoritative.
        // Only v1 local ingress has Message-ID business deduplication. A new
        // accepted relay/submission must enqueue its entire pinned envelope.
        bool deduplicated = legacy_local && !message.source_message_id.empty();
        if (deduplicated) {
            for (auto i : order) {
                if (retry_cancelled(request)) return stopped();
                const auto& target = targets[i];
                const auto matches = conn->query(
                    "SELECT 1 FROM mail_recipients r JOIN mails m ON m.id=r.mail_id "
                    "JOIN mail_mailbox l ON l.mail_id=r.mail_id "
                    "JOIN imap_mailbox_uid u ON u.mail_mailbox_id=l.id AND u.mailbox_id=l.mailbox_id "
                    "WHERE r.sender=? AND r.recipient=? AND r.source_message_id=? "
                    "AND CAST(r.source_message_id AS BINARY)=CAST(? AS BINARY) "
                    "AND l.mailbox_id=CAST(? AS UNSIGNED) AND l.user_id=CAST(? AS UNSIGNED) AND l.is_deleted=0 "
                    "AND u.uid>0 AND u.uid<CAST(? AS UNSIGNED) LIMIT 1 LOCK IN SHARE MODE",
                    {message.from, target.address, message.source_message_id, message.source_message_id,
                     std::to_string(target.mailbox_id), std::to_string(target.user_id), std::to_string(uidnext[i])});
                if (!matches) return db_retry("deduplicate_inbound_spool");
                if (!matches->get_row_count()) { deduplicated = false; break; }
            }
        }
        if (!deduplicated) {
            if (std::find(uidnext.begin(), uidnext.end(), kSpoolUidLimit) != uidnext.end())
                return failed(SpoolDisposition::conflict, "Inbound spool pinned mailbox has exhausted UIDs");
            if (!conn->execute("INSERT INTO mails (id, subject, body_path, send_time) VALUES (?,?,?,FROM_UNIXTIME(?))",
                               {mail_id, db::sql::clip_subject_for_db(message.subject), message.body_path, std::to_string(message.send_time)}))
                return db_retry("insert_inbound_spool_mail");
            auto insert_recipient = [&](size_t i) {
                return conn->execute("INSERT INTO mail_recipients (id, mail_id, sender, recipient, status, source_message_id) "
                                     "VALUES (?,?,?,?,1,?)", {std::to_string(message.ids[i]), mail_id, message.from,
                                                              message.to[i], message.source_message_id});
            };
            if (!legacy_local) {
                for (size_t i = 0; i < message.to.size(); ++i) {
                    if (retry_cancelled(request)) return stopped();
                    if (!insert_recipient(i)) return db_retry("insert_inbound_spool_recipient");
                }
            }
            for (auto i : order) {
                if (retry_cancelled(request)) return stopped();
                const auto& target = targets[i];
                const auto mailbox = std::to_string(target.mailbox_id), user = std::to_string(target.user_id);
                if (legacy_local && !insert_recipient(local_positions[i])) return db_retry("insert_inbound_spool_recipient");
                if (!conn->execute("INSERT INTO mail_mailbox (mail_id, mailbox_id, user_id) VALUES (?,?,?)", {mail_id, mailbox, user}))
                    return db_retry("insert_inbound_spool_mailbox");
                // Check our own writes before recording success. Missing UID
                // triggers must never allow a receipt without UID publication.
                const auto published = conn->query(
                    "SELECT m.uid, s.uidnext, s.uidvalidity FROM mail_mailbox l "
                    "JOIN imap_mailbox_uid m ON m.mail_mailbox_id=l.id AND m.mailbox_id=l.mailbox_id "
                    "JOIN imap_mailbox_state s ON s.mailbox_id=l.mailbox_id "
                    "WHERE l.mail_id=CAST(? AS UNSIGNED) AND l.mailbox_id=CAST(? AS UNSIGNED) "
                    "AND l.user_id=CAST(? AS UNSIGNED) AND l.is_deleted=0", {mail_id, mailbox, user});
                if (!published) return db_retry("verify_inbound_spool_uid");
                if (published->get_row_count() != 1 ||
                    parse_imap_nz_number(published->get_value(0, "uid")) != uidnext[i] ||
                    parse_imap_nz_number(published->get_value(0, "uidnext")) != uidnext[i] + 1 ||
                    parse_imap_nz_number(published->get_value(0, "uidvalidity")) != target.uidvalidity)
                    return failed(SpoolDisposition::retry, "Inbound spool IMAP UID publication could not be verified");
            }
            for (const auto& attachment : message.attachments) {
                if (retry_cancelled(request)) return stopped();
                if (!conn->execute("INSERT INTO attachments (mail_id, filename, filepath, file_size, mime_type) VALUES (?,?,?,?,?)",
                                   {mail_id, db::sql::clip_filename_for_db(attachment.filename), attachment.filepath,
                                    std::to_string(attachment.file_size), db::sql::clip_mime_type_for_db(attachment.mime_type)}))
                    return db_retry("insert_inbound_spool_attachment");
            }
            if (!replay.relay_recipients.empty()) {
                const auto cap = std::to_string(request.options.max_attempts);
                for (const auto& recipient : replay.relay_recipients) {
                    if (retry_cancelled(request)) return stopped();
                    // Leave PENDING rows for the normal fenced outbox poller.
                    // Never resolve/filter a recipient again or hot-dispatch here.
                    if (!conn->execute("INSERT INTO mail_outbox (mail_id, sender, recipient, status, priority, "
                                       "attempt_count, max_attempts, next_attempt_at) VALUES (?,?,?,0,0,0,?,NOW())",
                                       {mail_id, message.from, recipient, cap}))
                        return db_retry("insert_inbound_spool_outbox");
                }
            }
        }
        const auto outcome = deduplicated ? SpoolDisposition::deduplicated : SpoolDisposition::committed;
        // Drop the original session before starting proof, even for a one-slot
        // pool. Never let a receipt from the uncertain transaction prove itself.
        auto reread = [&] {
            disconnect(database);
            conn = nullptr;
            database.reset();
            try {
                const auto proof = pool->acquire_connection();
                auto* fresh = proof ? proof->operator->() : nullptr;
                // A new lease can reuse an idle session. Reconnect explicitly
                // so the proof cannot inherit a snapshot or session overrides.
                if (fresh && spool_connection_matches(*fresh, backend) && reopen_for_commit_check(*fresh)) {
                    // Lock the receipt for a current, committed read, and keep
                    // the MariaDB generation lock through that observation.
                    struct CloseProofSession {
                        pr::IDBConnection& conn;
                        ~CloseProofSession() { try { conn.disconnect(); } catch (...) {} }
                    } close{*fresh};
                    if (fresh->begin_transaction() && same_writer(*fresh)) {
                        const auto observed = receipt(*fresh, true);
                        if (receipt_success(observed)) return confirmed(observed, true);
                        if (observed == SpoolDisposition::conflict)
                            return failed(observed, "Inbound spool receipt conflicts with record");
                    }
                }
            } catch (...) {}
            return failed(SpoolDisposition::retry, "Inbound spool receipt could not be confirmed");
        };
        if (retry_cancelled(request)) return stopped();
        if (!conn->execute(kInsertSpoolReceipt, {key[0], key[1], mail_id, replay.record_digest, deduplicated ? "2" : "1"})) {
            result.db_failure = capture_db_failure(*conn, "insert_inbound_spool_receipt");
            if (result.db_failure && result.db_failure->error.native_code == kSpoolDuplicateKey) {
                rollback();
                return reread();
            }
            return failed(SpoolDisposition::retry, "Inbound spool receipt insert failed");
        }
        if (retry_cancelled(request)) return stopped();
        if (request.trace) request.trace->mark(SmtpStage::db_commit_start);
        try {
            if (conn->commit()) { transaction = false; return confirmed(outcome, false); }
            result.db_failure = capture_db_failure(*conn, kCommitStage);
        } catch (...) {}
        transaction = false; // Never issue rollback/read on the uncertain session.
        result.transaction = PersistenceTransaction::commit_uncertain;
        return reread();
    } catch (...) {
        return failed(SpoolDisposition::retry, "Inbound spool persistence failed");
    }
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
                const bool has_outbox = std::any_of(message.to.begin(), message.to.end(), [&](const auto& recipient) {
                    const auto recipient_domain = domain(recipient);
                    return !recipient_domain.empty() && !self->request.options.contains_domain(recipient_domain);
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
                const auto sql = db::sql::build_insert_recipients(*self->request.message, self->request.options.local_domains, self->connection());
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
            if (recipient_domain.empty() || !request.options.contains_domain(recipient_domain)) continue;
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
            if (recipient_domain.empty() || request.options.contains_domain(recipient_domain)) continue;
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
                    } else if (self->request.options.require_confirmed_commit) {
                        self->result.db_failure = capture_db_failure(*self->connection(), kCommitStage);
                        self->retain_unconfirmed_commit();
                    } else self->fail("Failed to commit transaction", kCommitStage);
                });
            });
        } catch (...) {
            if (versioned) verify_versioned_commit();
            else if (request.options.require_confirmed_commit) retain_unconfirmed_commit();
            else throw;
        }
    }
    void retain_unconfirmed_commit() {
        if (done.load() || verifying_commit.exchange(true)) return;
        transaction = false;
        result.transaction = PersistenceTransaction::commit_uncertain;
        disconnect(database);
        finish(PersistenceDisposition::failed, kUncertainCommit);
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
    const std::optional<InboundSpoolWriterIdentity> spool_writer_;
public:
    SqlPersistenceRepository(std::shared_ptr<router::IShardRouter> router, bool async_mailbox,
                             std::optional<InboundSpoolWriterIdentity> spool_writer)
        : router_(std::move(router)), async_mailbox_(async_mailbox), spool_writer_(std::move(spool_writer)) {}
    void persist_async(PersistenceRequest request, Complete complete) override {
        if (request.inbound_spool) {
            auto result = persist_spooled_inbound(request, router_, spool_writer_);
            if (complete) complete(std::move(result));
            return;
        }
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
        if (request.inbound_spool || !request.message || !router_) return results;
        const auto& message = *request.message;
        for (size_t i = 0; i < message.to.size(); ++i) {
            const auto& recipient = message.to[i];
            if (domain(recipient).empty() || !request.options.contains_domain(domain(recipient))) continue;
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
InboundSpoolWriterIdentity check_inbound_spool_database(pr::DBPool& pool, const std::string& expected_schema,
                                                        std::optional<std::string> maria_relay_uuid,
                                                        InboundSpoolPublication publication) {
    const auto backend = maria_relay_uuid ? SpoolBackend::mariadb : SpoolBackend::mysql;
    if (publication != SpoolPublication::local &&
        publication != (maria_relay_uuid ? SpoolPublication::relay : SpoolPublication::submission))
        throw std::runtime_error("Inbound spool publication mode does not match the selected writer backend");
    const auto* live_error = maria_relay_uuid ? "Inbound spool requires a live MariaDB writer" :
                                               "Inbound spool requires a live MySQL writer";
    if (!dynamic_cast<MySQLPool*>(&pool) || (!maria_relay_uuid && !MySQLService::prepare_worker_thread()))
        throw std::runtime_error(live_error);
    const auto lease = pool.acquire_connection();
    auto* conn = lease ? lease->operator->() : nullptr;
    if (!conn || !spool_connection_matches(*conn, backend)) throw std::runtime_error(live_error);
    auto writer = read_spool_writer(*conn, expected_schema, maria_relay_uuid ? &*maria_relay_uuid : nullptr);
    if (!writer) throw std::runtime_error(maria_relay_uuid ?
        "Inbound spool could not verify a writable, durable MariaDB writer with the configured generation" :
        "Inbound spool could not verify a writable, durable MySQL writer");
    if (maria_relay_uuid) {
        check_maria_spool_schema(*conn);
    } else {
        check_spool_schema(*conn);
        if (publication == SpoolPublication::submission) check_mail_outbox_schema(*conn);
    }
    return std::move(*writer);
}

std::shared_ptr<IPersistenceRepository> make_sql_persistence_repository(
    std::shared_ptr<router::IShardRouter> router, bool async_mailbox,
    std::optional<InboundSpoolWriterIdentity> spool_writer) {
    return std::make_shared<SqlPersistenceRepository>(std::move(router), async_mailbox, std::move(spool_writer));
}
} // namespace mail_system::repository
