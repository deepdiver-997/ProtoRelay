#include "mail_system/back/mailServer/outbound/outbox_repository.h"

#include "mail_system/back/common/logger.h"
#include "mail_system/back/db/sql_queries.h"
#include <openssl/rand.h>
#include <chrono>
#include <thread>
#include <utility>

namespace mail_system {
namespace outbound {

namespace {
constexpr int kDefaultMaxAttempts = 8;
constexpr int kDeadlockRetryMaxAttempts = 3;
constexpr int kDeadlockRetryBaseDelayMs = 40;
constexpr std::size_t kExhaustedLeaseSweepLimit = 128;

std::string make_lease_owner() {
    unsigned char bytes[16];
    if (RAND_bytes(bytes, sizeof(bytes)) != 1) return {};

    constexpr char hex[] = "0123456789abcdef";
    std::string owner(sizeof(bytes) * 2, '\0');
    for (std::size_t i = 0; i < sizeof(bytes); ++i) {
        owner[2 * i] = hex[bytes[i] >> 4];
        owner[2 * i + 1] = hex[bytes[i] & 0x0f];
    }
    return owner;
}

bool is_deadlock_error(const std::string& error_message) {
    return error_message.find("Deadlock found") != std::string::npos ||
           error_message.find("errno: 1213") != std::string::npos ||
           error_message.find("ERROR 1213") != std::string::npos;
}

bool execute_with_deadlock_retry(IDBConnection* conn,
                                 const std::string& sql,
                                 const char* operation_name,
                                 std::uint64_t outbox_id) {
    if (!conn) return false;

    for (int attempt = 1; attempt <= kDeadlockRetryMaxAttempts; ++attempt) {
        if (conn->execute(sql)) return true;

        const auto error_message = conn->get_last_error();
        if (!is_deadlock_error(error_message) || attempt == kDeadlockRetryMaxAttempts)
            return false;

        const int delay_ms = kDeadlockRetryBaseDelayMs * (1 << (attempt - 1));
        LOG_OUTBOUND_WARN("OutboxRepository: deadlock on {}, outbox_id={}, retry={}/{}, delay_ms={}",
                          operation_name, outbox_id, attempt, kDeadlockRetryMaxAttempts, delay_ms);
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    }
    return false;
}

OutboxWriteResult execute_single_row_update(IDBConnection* conn,
                                            const std::string& sql,
                                            const char* operation_name,
                                            std::uint64_t outbox_id) {
    if (!execute_with_deadlock_retry(conn, sql, operation_name, outbox_id)) {
        LOG_OUTBOUND_ERROR("OutboxRepository: {} write failed, outbox_id={}", operation_name, outbox_id);
        return OutboxWriteResult::error;
    }

    // ROW_COUNT() is connection-local; read it immediately on this same checkout.
    auto result = conn->query(db::sql::build_select_row_count());
    if (result && result->get_row_count() == 1) {
        const auto affected = result->get_value(0, "affected");
        if (affected == "1") return OutboxWriteResult::applied;
        if (affected == "0") return OutboxWriteResult::stale;
    }
    LOG_OUTBOUND_ERROR("OutboxRepository: {} could not confirm affected rows, outbox_id={}",
                       operation_name, outbox_id);
    return OutboxWriteResult::error;
}
} // namespace

// ---- enqueue_from_mail ----
bool OutboxRepository::enqueue_from_mail(DBPool& db,
                                         const mail& mail_data,
                                         const std::vector<std::string>& local_domains,
                                         std::vector<std::uint64_t>* outbox_ids) {
    auto connection = db.acquire_connection();
    auto* conn = connection->operator->();
    if (!conn || !conn->is_connected()) {
        LOG_OUTBOUND_ERROR("OutboxRepository: failed to get DB connection");
        return false;
    }

    bool inserted_any = false;

    for (const auto& recipient : mail_data.to) {
        const auto recipient_domain = extract_domain(recipient);
        bool is_local = recipient_domain.empty();
        for (const auto& d : local_domains) {
            std::string want = d;
            for (auto& c : want) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
            if (want == recipient_domain) { is_local = true; break; }
        }
        if (is_local) continue;

        std::string sql = db::sql::build_insert_outbox_pending(mail_data.id, mail_data.from, recipient,
                                                                kDefaultMaxAttempts, conn);

        if (!conn->execute(sql)) {
            LOG_OUTBOUND_ERROR("OutboxRepository: failed to insert outbox row, mail_id={}, recipient={}, error={}",
                             mail_data.id, recipient, conn->get_last_error());
            continue;
        }

        inserted_any = true;
        if (outbox_ids) {
            auto result = conn->query(db::sql::build_select_last_insert_id());
            if (result && result->get_row_count() > 0) {
                auto row = result->get_row(0);
                auto it = row.find("id");
                if (it != row.end())
                    outbox_ids->push_back(static_cast<std::uint64_t>(std::stoull(it->second)));
            }
        }
    }
    return inserted_any;
}

// ---- claim_batch ----
std::vector<OutboxRecord> OutboxRepository::claim_batch(DBPool& db,
                                                        std::size_t limit,
                                                        int lease_seconds) {
    std::vector<OutboxRecord> claimed;
    if (limit == 0) return claimed;

    auto connection = db.acquire_connection();
    auto* conn = connection->operator->();
    if (!conn || !conn->is_connected()) return claimed;

    // Final attempts may have delivered before the process lost the lease. Retire these
    // rows without dispatching a delivery or DSN.
    if (!execute_with_deadlock_retry(conn, db::sql::build_outbox_sweep_exhausted_leases(kExhaustedLeaseSweepLimit),
                                    "sweep_exhausted_leases", 0)) {
        LOG_OUTBOUND_ERROR("OutboxRepository: failed to sweep exhausted leases");
        return claimed;
    }

    auto result = conn->query(db::sql::build_outbox_claim_select(limit));
    if (!result) {
        LOG_OUTBOUND_ERROR("OutboxRepository: failed to select claim candidates");
        return claimed;
    }

    const auto rows = result->get_all_rows();
    claimed.reserve(rows.size());
    for (const auto& row : rows) {
        if (!row.count("id") || !row.count("mail_id") || !row.count("attempt_count") || !row.count("max_attempts"))
            continue;

        OutboxRecord item;
        item.id = static_cast<std::uint64_t>(std::stoull(row.at("id")));
        item.mail_id = static_cast<std::uint64_t>(std::stoull(row.at("mail_id")));
        item.sender = row.count("sender") ? row.at("sender") : std::string{};
        item.recipient = row.count("recipient") ? row.at("recipient") : std::string{};
        item.body_path = row.count("body_path") ? row.at("body_path") : std::string{};
        item.attempt_count = std::stoi(row.at("attempt_count"));
        item.max_attempts = std::stoi(row.at("max_attempts"));
        if (item.attempt_count >= item.max_attempts) continue;

        item.lease_owner = make_lease_owner();
        if (item.lease_owner.empty()) {
            LOG_OUTBOUND_ERROR("OutboxRepository: could not generate a lease token");
            break;
        }

        const auto update_sql = db::sql::build_outbox_claim_update(
            item.id, item.attempt_count, item.lease_owner, lease_seconds, conn);
        if (execute_single_row_update(conn, update_sql, "claim_batch", item.id) == OutboxWriteResult::applied) {
            ++item.attempt_count;
            claimed.push_back(std::move(item));
        }
    }
    return claimed;
}

// ---- load_mail ----
std::unique_ptr<mail> OutboxRepository::load_mail(DBPool& db, std::uint64_t mail_id) {
    auto connection = db.acquire_connection();
    auto* conn = connection->operator->();
    if (!conn || !conn->is_connected()) return nullptr;

    auto mail_result = conn->query(db::sql::build_load_mail_metadata(mail_id));
    if (!mail_result || mail_result->get_row_count() == 0) return nullptr;

    auto mail_row = mail_result->get_row(0);
    auto loaded_mail = std::make_unique<mail>();
    loaded_mail->id = mail_id;
    loaded_mail->subject = mail_row.count("subject") ? mail_row.at("subject") : std::string{};
    loaded_mail->body_path = mail_row.count("body_path") ? mail_row.at("body_path") : std::string{};
    if (mail_row.count("send_time_epoch") && !mail_row.at("send_time_epoch").empty())
        loaded_mail->send_time = static_cast<time_t>(std::stoll(mail_row.at("send_time_epoch")));
    loaded_mail->mail_over = true;

    auto rcpt_result = conn->query(db::sql::build_load_mail_recipients(mail_id));
    if (rcpt_result) {
        for (const auto& row : rcpt_result->get_all_rows()) {
            if (row.count("id") && !row.at("id").empty())
                loaded_mail->ids.push_back(static_cast<std::size_t>(std::stoull(row.at("id"))));
            if (loaded_mail->from.empty() && row.count("sender"))
                loaded_mail->from = row.at("sender");
            if (row.count("recipient"))
                loaded_mail->to.push_back(row.at("recipient"));
            if (row.count("status") && !row.at("status").empty())
                loaded_mail->status = std::stoi(row.at("status"));
            if (loaded_mail->source_message_id.empty() && row.count("source_message_id") && !row.at("source_message_id").empty())
                loaded_mail->source_message_id = row.at("source_message_id");
            if (row.count("send_time_epoch") && !row.at("send_time_epoch").empty())
                loaded_mail->send_time = static_cast<time_t>(std::stoll(row.at("send_time_epoch")));
        }
    }

    auto att_result = conn->query(db::sql::build_load_mail_attachments(mail_id));
    if (att_result) {
        for (const auto& row : att_result->get_all_rows()) {
            attachment att;
            att.mail_id = static_cast<std::size_t>(mail_id);
            if (row.count("id") && !row.at("id").empty())
                att.id = static_cast<std::size_t>(std::stoull(row.at("id")));
            if (row.count("filename")) att.filename = row.at("filename");
            if (row.count("filepath")) att.filepath = row.at("filepath");
            if (row.count("file_size") && !row.at("file_size").empty())
                att.file_size = static_cast<std::size_t>(std::stoull(row.at("file_size")));
            if (row.count("mime_type")) att.mime_type = row.at("mime_type");
            if (row.count("upload_time_epoch") && !row.at("upload_time_epoch").empty())
                att.upload_time = static_cast<time_t>(std::stoll(row.at("upload_time_epoch")));
            loaded_mail->attachments.push_back(std::move(att));
        }
    }
    return loaded_mail;
}

// ---- defer_unstarted ----
OutboxWriteResult OutboxRepository::defer_unstarted(DBPool& db,
                                                   std::uint64_t outbox_id,
                                                   const std::string& lease_owner,
                                                   int delay_seconds) {
    if (lease_owner.empty()) return OutboxWriteResult::stale;
    auto connection = db.acquire_connection();
    auto* conn = connection->operator->();
    if (!conn || !conn->is_connected()) return OutboxWriteResult::error;

    const auto sql = db::sql::build_outbox_defer_unstarted(outbox_id, lease_owner, delay_seconds, conn);
    return execute_single_row_update(conn, sql, "defer_unstarted", outbox_id);
}

// ---- mark_sent ----
OutboxWriteResult OutboxRepository::mark_sent(DBPool& db,
                                             std::uint64_t outbox_id,
                                             const std::string& lease_owner,
                                             const std::string& smtp_response) {
    if (lease_owner.empty()) return OutboxWriteResult::stale;
    auto connection = db.acquire_connection();
    auto* conn = connection->operator->();
    if (!conn || !conn->is_connected()) return OutboxWriteResult::error;

    const auto sql = db::sql::build_outbox_mark_sent(outbox_id, lease_owner, smtp_response, conn);
    return execute_single_row_update(conn, sql, "mark_sent", outbox_id);
}

// ---- mark_retry ----
OutboxWriteResult OutboxRepository::mark_retry(DBPool& db,
                                              std::uint64_t outbox_id,
                                              const std::string& lease_owner,
                                              const std::string& error_message,
                                              int retry_delay_seconds) {
    if (lease_owner.empty()) return OutboxWriteResult::stale;
    auto connection = db.acquire_connection();
    auto* conn = connection->operator->();
    if (!conn || !conn->is_connected()) return OutboxWriteResult::error;

    const auto sql = db::sql::build_outbox_mark_retry(outbox_id, lease_owner, error_message, retry_delay_seconds, conn);
    return execute_single_row_update(conn, sql, "mark_retry", outbox_id);
}

// ---- mark_dead ----
OutboxWriteResult OutboxRepository::mark_dead(DBPool& db,
                                             std::uint64_t outbox_id,
                                             const std::string& lease_owner,
                                             const std::string& error_message) {
    if (lease_owner.empty()) return OutboxWriteResult::stale;
    auto connection = db.acquire_connection();
    auto* conn = connection->operator->();
    if (!conn || !conn->is_connected()) return OutboxWriteResult::error;

    const auto sql = db::sql::build_outbox_mark_dead(outbox_id, lease_owner, error_message, conn);
    return execute_single_row_update(conn, sql, "mark_dead", outbox_id);
}

// ---- helpers ----
std::string OutboxRepository::extract_domain(const std::string& email) {
    const auto at_pos = email.find('@');
    if (at_pos == std::string::npos || at_pos + 1 >= email.size()) return {};
    return email.substr(at_pos + 1);
}

} // namespace outbound
} // namespace mail_system
