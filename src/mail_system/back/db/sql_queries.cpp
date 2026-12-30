#include "mail_system/back/db/sql_queries.h"
#include "mail_system/back/mailServer/outbound/outbox_repository.h"

#include <algorithm>
#include <sstream>
#include <string>

namespace mail_system {
namespace db {
namespace sql {

namespace {
    std::string extract_domain_lower(const std::string& email) {
        const auto at_pos = email.find('@');
        if (at_pos == std::string::npos || at_pos + 1 >= email.size()) return {};
        std::string domain = email.substr(at_pos + 1);
        std::transform(domain.begin(), domain.end(), domain.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        return domain;
    }
}

// ============================================================
// 邮件持久化
// ============================================================

namespace {
// escape 预算截断的共享实现：预算按 escape_string 后的字符数计——
// mysql_real_escape_string 会把 ' " \ NUL \r \n ^Z 各变成 2 字符，其余
// （含多字节 UTF-8）按 1 计。逐字符扣预算保证拼接后的 SQL 里该段不超
// 列宽，并在不完整的多字节序列边界停住，避免截出半个字符。
std::string clip_by_escape_budget(const std::string& value, std::size_t budget) {
    std::size_t end = 0;
    while (end < value.size() && budget > 0) {
        const unsigned char c = static_cast<unsigned char>(value[end]);
        std::size_t seq_len = 1;
        if ((c & 0xE0) == 0xC0) seq_len = 2;
        else if ((c & 0xF0) == 0xE0) seq_len = 3;
        else if ((c & 0xF8) == 0xF0) seq_len = 4;
        if (end + seq_len > value.size()) break;  // 尾部不完整序列
        const std::size_t cost =
            (c == '\'' || c == '"' || c == '\\' || c == 0 || c == '\n' || c == '\r' || c == 0x1A) ? 2 : 1;
        if (cost > budget) break;
        budget -= cost;
        end += seq_len;
    }
    if (end == value.size()) return value;
    return value.substr(0, end);
}
}  // namespace

std::string clip_subject_for_db(const std::string& subject) {
    return clip_by_escape_budget(subject, kMaxSubjectChars);
}

std::string clip_mime_type_for_db(const std::string& mime_type) {
    // 只留 type/subtype：参数段（; 之后）不入库，name 等由 filename 列与
    // 正文 sidecar 承载。畸形值（无 ';' 的超长 token）退化为列宽兜底截断。
    const auto semi = mime_type.find(';');
    std::string base = mime_type.substr(0, semi == std::string::npos ? mime_type.size() : semi);
    while (!base.empty() &&
           (base.back() == ' ' || base.back() == '\t' || base.back() == '\r' || base.back() == '\n'))
        base.pop_back();
    return clip_by_escape_budget(base, kMaxMimeChars);
}

std::string clip_filename_for_db(const std::string& filename) {
    return clip_by_escape_budget(filename, kMaxFilenameChars);
}

namespace {
constexpr auto kInsertMail = "INSERT INTO mails (id, subject, body_path, send_time) VALUES ";
constexpr auto kInsertRecipients = "INSERT INTO mail_recipients (id, mail_id, sender, recipient, status, source_message_id) VALUES";
constexpr auto kInsertInbox = "INSERT INTO mail_mailbox (mail_id, mailbox_id, user_id) ";
constexpr auto kDuplicateInbox = " ON DUPLICATE KEY UPDATE id = mail_mailbox.id";

std::string mail_tuple(std::uint64_t mail_id, const std::string& subject, const std::string& body_path,
                       std::time_t send_time, IDBConnection* conn) {
    return "(" + std::to_string(mail_id) + ", '" +
           (conn ? conn->escape_string(clip_subject_for_db(subject)) : clip_subject_for_db(subject)) + "', '" +
           (conn ? conn->escape_string(body_path) : body_path) + "', FROM_UNIXTIME(" +
           std::to_string(static_cast<long long>(send_time)) + "))";
}

std::string inbox_lookup(const std::string& recipient_address, IDBConnection* conn) {
    return " FROM users u "
           "JOIN mailboxes mb ON mb.user_id = u.id AND mb.box_type = 1 "
           "WHERE u.mail_address = '" +
           (conn ? conn->escape_string(recipient_address) : recipient_address) + "'";
}
} // namespace

std::string build_insert_mail(std::uint64_t mail_id,
                               const std::string& subject,
                               const std::string& body_path,
                               std::time_t send_time,
                               IDBConnection* conn) {
    return kInsertMail + mail_tuple(mail_id, subject, body_path, send_time, conn);
}

// 简化版：只插 id/subject/body_path/status（FSM DATA_END 路径使用）
std::string build_insert_mail_with_status(std::uint64_t mail_id,
                                           const std::string& subject,
                                           const std::string& body_path,
                                           int status,
                                           IDBConnection* conn) {
    return "INSERT INTO mails (id, subject, body_path, status) VALUES (" +
           std::to_string(mail_id) + ", '" +
           (conn ? conn->escape_string(clip_subject_for_db(subject)) : clip_subject_for_db(subject)) + "', '" +
           (conn ? conn->escape_string(body_path) : body_path) + "', " +
           std::to_string(status) + ")";
}

namespace {
void append_recipient_tuples(std::string& sql, const mail& mail_data,
                             const std::vector<std::string>& local_domains, IDBConnection* conn) {
    const std::string source_message_id = conn ? conn->escape_string(mail_data.source_message_id) : mail_data.source_message_id;
    const std::string escaped_sender = conn ? conn->escape_string(mail_data.from) : mail_data.from;

    for (size_t i = 0; i < mail_data.to.size(); ++i) {
        const auto domain = extract_domain_lower(mail_data.to[i]);
        bool local = false;
        for (const auto& d : local_domains) {
            if (d.size() != domain.size()) continue;
            size_t j = 0;
            for (; j < d.size(); ++j) {
                char c = d[j];
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
                if (c != domain[j]) break;
            }
            if (j == d.size()) { local = true; break; }
        }
        const int status = (!domain.empty() && local) ? 1 : 2;
        const std::string escaped_rcpt = conn ? conn->escape_string(mail_data.to[i]) : mail_data.to[i];

        sql += " (" + std::to_string(mail_data.ids[i]) + ", " +
               std::to_string(mail_data.id) + ", '" +
               escaped_sender + "', '" +
               escaped_rcpt + "', " +
               std::to_string(status) + ", '" +
               source_message_id + "'),";
    }
}
} // namespace

std::string build_insert_recipients(const mail& mail_data,
                                     const std::vector<std::string>& local_domains,
                                     IDBConnection* conn) {
    std::string sql = kInsertRecipients;
    append_recipient_tuples(sql, mail_data, local_domains, conn);
    sql.back() = ';';
    return sql;
}

std::string build_insert_recipient_single(std::uint64_t mail_id,
                                           std::uint64_t recipient_row_id,
                                           const std::string& sender,
                                           const std::string& recipient,
                                           int status,
                                           const std::string& source_message_id,
                                           IDBConnection* conn) {
    return "INSERT INTO mail_recipients (id, mail_id, sender, recipient, status, source_message_id) VALUES (" +
           std::to_string(recipient_row_id) + ", " +
           std::to_string(mail_id) + ", '" +
           (conn ? conn->escape_string(sender) : sender) + "', '" +
           (conn ? conn->escape_string(recipient) : recipient) + "', " +
           std::to_string(status) + ", '" +
           (conn ? conn->escape_string(source_message_id) : source_message_id) + "')";
}

std::string build_insert_mailbox_for_recipient(std::uint64_t mail_id,
                                                const std::string& recipient_address,
                                                IDBConnection* conn) {
    return std::string(kInsertInbox) + "SELECT " + std::to_string(mail_id) + ", mb.id, u.id" +
           inbox_lookup(recipient_address, conn) + kDuplicateInbox;
}

std::string build_insert_batch_mails(const std::vector<SmtpBatchMail>& batch, IDBConnection* conn) {
    std::string sql = kInsertMail;
    for (const auto& row : batch) {
        if (&row != &batch.front()) sql += ", ";
        const auto& m = row.message;
        sql += mail_tuple(m.id, m.subject, m.body_path, m.send_time, conn);
    }
    return sql;
}

std::string build_insert_batch_recipients(const std::vector<SmtpBatchMail>& batch, IDBConnection* conn) {
    std::string sql = kInsertRecipients;
    for (const auto& row : batch) append_recipient_tuples(sql, row.message, row.local_domains, conn);
    sql.back() = ';';
    return sql;
}

std::string build_insert_batch_inboxes(const std::vector<SmtpBatchMail>& batch, IDBConnection* conn) {
    std::string sql = std::string(kInsertInbox) + "SELECT q.mail_id, q.mailbox_id, q.user_id FROM (";
    for (std::size_t i = 0; i < batch.size(); ++i) {
        if (i != 0) sql += " UNION ALL ";
        const auto& m = batch[i].message;
        sql += "SELECT " + std::to_string(i) + " AS ord, " + std::to_string(m.id) +
               " AS mail_id, mb.id AS mailbox_id, u.id AS user_id" + inbox_lookup(m.to.front(), conn);
    }
    // Preserve enqueue order for per-row UID allocation, even when mail IDs
    // were generated out of order. Each branch keeps the original lookup.
    return sql + ") AS q ORDER BY q.ord, q.mailbox_id" + kDuplicateInbox;
}

std::string build_insert_attachments(std::uint64_t mail_id,
                                      const std::vector<attachment>& attachments,
                                      IDBConnection* conn) {
    if (attachments.empty()) return {};
    std::string sql = "INSERT INTO attachments (mail_id, filename, filepath, file_size, mime_type) VALUES";
    for (const auto& att : attachments) {
        const auto filename = clip_filename_for_db(att.filename);
        const auto mime_type = clip_mime_type_for_db(att.mime_type);
        sql += " (" + std::to_string(mail_id) + ", '" +
               (conn ? conn->escape_string(filename) : filename) + "', '" +
               (conn ? conn->escape_string(att.filepath) : att.filepath) + "', " +
               std::to_string(att.file_size) + ", '" +
               (conn ? conn->escape_string(mime_type) : mime_type) + "'),";
    }
    sql.back() = ';';
    return sql;
}

// ============================================================
// 出站队列
// ============================================================

std::string build_insert_outbox_pending(std::uint64_t mail_id,
                                         const std::string& sender,
                                         const std::string& recipient,
                                         int max_attempts,
                                         IDBConnection* conn) {
    std::ostringstream s;
    s << "INSERT INTO mail_outbox (mail_id, sender, recipient, status, priority, "
      << "attempt_count, max_attempts, next_attempt_at) VALUES ("
      << mail_id << ", '"
      << (conn ? conn->escape_string(sender) : sender) << "', '"
      << (conn ? conn->escape_string(recipient) : recipient) << "', "
      << static_cast<int>(outbound::OutboxStatus::PENDING) << ", 0, 0, "
      << max_attempts << ", NOW())";
    return s.str();
}

std::string build_insert_outbox_reserved(std::uint64_t mail_id,
                                          const std::string& sender,
                                          const std::string& recipient,
                                          const std::string& lease_owner,
                                          int lease_seconds,
                                          IDBConnection* conn) {
    std::ostringstream s;
    s << "INSERT INTO mail_outbox (mail_id, sender, recipient, status, priority, "
      << "attempt_count, max_attempts, next_attempt_at, lease_owner, lease_until) VALUES ("
      << mail_id << ", '"
      << (conn ? conn->escape_string(sender) : sender) << "', '"
      << (conn ? conn->escape_string(recipient) : recipient) << "', "
      << static_cast<int>(outbound::OutboxStatus::SENDING) << ", 0, 1, 8, NOW(), '"
      << (conn ? conn->escape_string(lease_owner) : lease_owner) << "', "
      << "DATE_ADD(NOW(), INTERVAL " << std::max(1, lease_seconds) << " SECOND))";
    return s.str();
}

namespace {
void append_expired_sending(std::ostringstream& s, const char* prefix) {
    s << prefix << "status = " << static_cast<int>(outbound::OutboxStatus::SENDING)
      << " AND " << prefix << "lease_until IS NOT NULL"
      << " AND " << prefix << "lease_until <= NOW()";
}

void append_claimable(std::ostringstream& s, const char* prefix) {
    s << "((" << prefix << "status IN (" << static_cast<int>(outbound::OutboxStatus::PENDING)
      << ", " << static_cast<int>(outbound::OutboxStatus::RETRY) << ")"
      << " AND " << prefix << "next_attempt_at <= NOW()) OR (";
    append_expired_sending(s, prefix);
    s << ")) AND " << prefix << "attempt_count < " << prefix << "max_attempts";
}

void append_lease_fence(std::ostringstream& s,
                        std::uint64_t outbox_id,
                        const std::string& lease_owner,
                        IDBConnection* conn) {
    // Compare bytes rather than relying on the column's (possibly case-insensitive) collation.
    s << " WHERE id = " << outbox_id
      << " AND status = " << static_cast<int>(outbound::OutboxStatus::SENDING)
      << " AND CAST(lease_owner AS BINARY) = CAST('"
      << (conn ? conn->escape_string(lease_owner) : lease_owner) << "' AS BINARY)";
}
} // namespace

std::string build_outbox_claim_select(std::size_t limit) {
    std::ostringstream s;
    s << "SELECT o.id, o.mail_id, o.sender, o.recipient, o.attempt_count, o.max_attempts, m.body_path "
      << "FROM mail_outbox o LEFT JOIN mails m ON m.id = o.mail_id WHERE ";
    append_claimable(s, "o.");
    s << " ORDER BY o.priority DESC, o.id ASC LIMIT " << limit;
    return s.str();
}

std::string build_outbox_claim_update(std::uint64_t outbox_id,
                                      int observed_attempt_count,
                                      const std::string& lease_owner,
                                      int lease_seconds,
                                      IDBConnection* conn) {
    std::ostringstream s;
    s << "UPDATE mail_outbox SET status = " << static_cast<int>(outbound::OutboxStatus::SENDING)
      << ", lease_owner = '" << (conn ? conn->escape_string(lease_owner) : lease_owner) << "'"
      << ", lease_until = DATE_ADD(NOW(), INTERVAL " << std::max(1, lease_seconds) << " SECOND)"
      << ", attempt_count = attempt_count + 1, updated_at = NOW()"
      << " WHERE id = " << outbox_id << " AND attempt_count = " << observed_attempt_count << " AND ";
    append_claimable(s, "");
    return s.str();
}

std::string build_outbox_sweep_exhausted_leases(std::size_t limit) {
    std::ostringstream s;
    s << "UPDATE mail_outbox SET status = " << static_cast<int>(outbound::OutboxStatus::DEAD)
      << ", last_error_message = 'Lease expired on final delivery attempt; delivery outcome unknown'"
      << ", lease_owner = NULL, lease_until = NULL, updated_at = NOW() WHERE ";
    append_expired_sending(s, "");
    s << " AND attempt_count >= max_attempts ORDER BY lease_until ASC, id ASC LIMIT " << limit;
    return s.str();
}

std::string build_outbox_defer_unstarted(std::uint64_t outbox_id,
                                         const std::string& lease_owner,
                                         int delay_seconds,
                                         IDBConnection* conn) {
    std::ostringstream s;
    s << "UPDATE mail_outbox SET status = " << static_cast<int>(outbound::OutboxStatus::RETRY)
      << ", lease_owner = NULL, lease_until = NULL"
      << ", next_attempt_at = DATE_ADD(NOW(), INTERVAL " << std::max(1, delay_seconds) << " SECOND)"
      << ", attempt_count = GREATEST(attempt_count - 1, 0), updated_at = NOW()";
    append_lease_fence(s, outbox_id, lease_owner, conn);
    return s.str();
}

std::string build_outbox_mark_sent(std::uint64_t outbox_id,
                                   const std::string& lease_owner,
                                   const std::string& smtp_response,
                                   IDBConnection* conn) {
    std::ostringstream s;
    s << "UPDATE mail_outbox SET status = " << static_cast<int>(outbound::OutboxStatus::SENT)
      << ", sent_at = NOW(), smtp_response = '"
      << (conn ? conn->escape_string(smtp_response) : smtp_response) << "'"
      << ", lease_owner = NULL, lease_until = NULL, updated_at = NOW()";
    append_lease_fence(s, outbox_id, lease_owner, conn);
    return s.str();
}

std::string build_outbox_mark_retry(std::uint64_t outbox_id,
                                    const std::string& lease_owner,
                                    const std::string& error_message,
                                    int retry_delay_seconds,
                                    IDBConnection* conn) {
    std::ostringstream s;
    s << "UPDATE mail_outbox SET status = CASE WHEN attempt_count >= max_attempts THEN "
      << static_cast<int>(outbound::OutboxStatus::DEAD)
      << " ELSE " << static_cast<int>(outbound::OutboxStatus::RETRY) << " END"
      << ", last_error_message = '"
      << (conn ? conn->escape_string(error_message) : error_message) << "'"
      << ", lease_owner = NULL, lease_until = NULL"
      << ", next_attempt_at = CASE WHEN attempt_count >= max_attempts THEN next_attempt_at"
      << " ELSE DATE_ADD(NOW(), INTERVAL " << std::max(1, retry_delay_seconds) << " SECOND) END"
      << ", updated_at = NOW()";
    append_lease_fence(s, outbox_id, lease_owner, conn);
    return s.str();
}

std::string build_outbox_mark_dead(std::uint64_t outbox_id,
                                   const std::string& lease_owner,
                                   const std::string& error_message,
                                   IDBConnection* conn) {
    std::ostringstream s;
    s << "UPDATE mail_outbox SET status = " << static_cast<int>(outbound::OutboxStatus::DEAD)
      << ", last_error_message = '"
      << (conn ? conn->escape_string(error_message) : error_message) << "'"
      << ", lease_owner = NULL, lease_until = NULL, updated_at = NOW()";
    append_lease_fence(s, outbox_id, lease_owner, conn);
    return s.str();
}

// ============================================================
// 邮件加载
// ============================================================

std::string build_load_mail_metadata(std::uint64_t mail_id) {
    return "SELECT id, subject, body_path, UNIX_TIMESTAMP(send_time) AS send_time_epoch "
           "FROM mails WHERE id = " + std::to_string(mail_id) + " LIMIT 1";
}

std::string build_load_mail_recipients(std::uint64_t mail_id) {
    return "SELECT id, sender, recipient, status, source_message_id, UNIX_TIMESTAMP(send_time) AS send_time_epoch "
           "FROM mail_recipients WHERE mail_id = " + std::to_string(mail_id) + " ORDER BY id ASC";
}

std::string build_load_mail_attachments(std::uint64_t mail_id) {
    return "SELECT id, filename, filepath, file_size, mime_type, UNIX_TIMESTAMP(upload_time) AS upload_time_epoch "
           "FROM attachments WHERE mail_id = " + std::to_string(mail_id) + " ORDER BY id ASC";
}

// ============================================================
// 入站去重
// ============================================================

std::string build_dedup_by_subject_sender(const std::string& subject,
                                           const std::string& sender,
                                           int window_seconds,
                                           IDBConnection* conn) {
    // 库里存的是截断后的主题（clip_subject_for_db），去重比较须用同一截断结果
    return "SELECT id FROM mails WHERE subject = '" +
           (conn ? conn->escape_string(clip_subject_for_db(subject)) : clip_subject_for_db(subject)) + "' "
           "AND id IN (SELECT mail_id FROM mail_recipients WHERE sender = '" +
           (conn ? conn->escape_string(sender) : sender) + "') "
           "AND TIMESTAMPDIFF(SECOND, send_time, NOW()) BETWEEN 0 AND " +
           std::to_string(window_seconds) + " LIMIT 20";
}

std::string build_dedup_by_subject_sender_recipient(const std::string& subject,
                                                     const std::string& sender,
                                                     const std::string& recipient,
                                                     int window_seconds,
                                                     IDBConnection* conn) {
    return "SELECT 1 FROM mail_recipients r "
           "JOIN mails m ON m.id = r.mail_id "
           "WHERE r.sender='" + (conn ? conn->escape_string(sender) : sender) + "' "
           "AND r.recipient='" + (conn ? conn->escape_string(recipient) : recipient) + "' "
           "AND m.subject='" + (conn ? conn->escape_string(clip_subject_for_db(subject)) : clip_subject_for_db(subject)) + "' "
           "AND TIMESTAMPDIFF(SECOND, m.send_time, NOW()) BETWEEN 0 AND " +
           std::to_string(window_seconds) + " LIMIT 1";
}

std::string build_dedup_by_message_id(const std::string& sender,
                                       const std::string& recipient,
                                       const std::string& message_id,
                                       IDBConnection* conn) {
    return "SELECT 1 FROM mail_recipients WHERE sender='" +
           (conn ? conn->escape_string(sender) : sender) + "' "
           "AND recipient='" + (conn ? conn->escape_string(recipient) : recipient) + "' "
           "AND source_message_id='" +
           (conn ? conn->escape_string(message_id) : message_id) + "' LIMIT 1";
}

// ============================================================
// 认证
// ============================================================

std::string build_auth_user_query() {
    return "SELECT id, password, status FROM users WHERE mail_address = ?";
}

std::string build_update_last_login() {
    return "UPDATE users SET last_login_time = NOW() WHERE mail_address = ?";
}

std::string build_update_password_hash() {
    return "UPDATE users SET password = ? WHERE mail_address = ? AND password = ?";
}

std::string build_recipient_exists_query() {
    return "SELECT id, status FROM users WHERE mail_address = ? LIMIT 1";
}

std::string build_alias_targets_query() {
    return "SELECT ua.target_address FROM mail_aliases ua "
           "JOIN users u ON u.mail_address = ua.target_address AND u.status = 1 "
           "WHERE ua.alias_address = ? AND ua.is_active = 1";
}

// 每日发信配额：原子占用今日一个配额（跨天自动归零；sent_date NULL=首封按 0 处理）。
// 条件 WHERE 卡住超限（affected rows = 0）；调用方用 SELECT ROW_COUNT() 读结果。
std::string build_increment_sent_today_query() {
    return "UPDATE users "
           "SET sent_today = IF(sent_date = CURRENT_DATE, sent_today, 0) + 1, "
           "    sent_date  = CURRENT_DATE "
           "WHERE mail_address = ? "
           "  AND IF(sent_date = CURRENT_DATE, sent_today, 0) < ?";
}

// ============================================================
// IMAP
// ============================================================

std::string build_imap_list_mailboxes() {
    return "SELECT id, name, box_type FROM mailboxes WHERE user_id = ? ORDER BY id";
}

std::string build_imap_get_mailbox_by_name() {
    return "SELECT id, name, box_type FROM mailboxes WHERE user_id = ? AND name = ?";
}

std::string build_imap_get_inbox_id() {
    return "SELECT id FROM mailboxes WHERE user_id = ? AND box_type = 1";
}

std::string build_imap_get_mailbox_mails() {
    // Keep every membership visible to the decoder, even when its UID is
    // missing. Selecting one recipient by primary key avoids multiplying seqs.
    return "SELECT mu.uid AS uid, m.id, COALESCE(mr.sender,'') AS sender, COALESCE(mr.recipient,'') AS recipient, "
           "m.subject, m.body_path, mm.is_starred, mm.is_deleted, mm.is_important, "
           "COALESCE(mr.status,0) AS status, UNIX_TIMESTAMP(m.send_time) AS send_time "
           "FROM mail_mailbox mm "
           "LEFT JOIN mails m ON mm.mail_id = m.id "
           "LEFT JOIN imap_mailbox_state s ON s.mailbox_id = mm.mailbox_id "
           "LEFT JOIN imap_uid_schema us ON us.id = 1 AND us.ready = 1 "
           "LEFT JOIN imap_mailbox_uid mu ON mu.mail_mailbox_id = mm.id AND mu.mailbox_id = mm.mailbox_id "
           "  AND us.id IS NOT NULL AND s.uidvalidity BETWEEN 1 AND 4294967295 "
           "  AND s.uidnext BETWEEN 1 AND 4294967295 AND mu.uid < s.uidnext "
           "LEFT JOIN users u ON u.id = mm.user_id "
           "LEFT JOIN mail_recipients mr ON mr.id = COALESCE("
           "  (SELECT MIN(r.id) FROM mail_recipients r WHERE r.mail_id = mm.mail_id AND r.recipient = u.mail_address), "
           "  (SELECT MIN(r.id) FROM mail_recipients r WHERE r.mail_id = mm.mail_id)) "
           "WHERE mm.mailbox_id = ? AND mm.user_id = ? "
           "ORDER BY mu.uid ASC";
}

std::string build_pop3_get_mailbox_mails() {
    // Preserve the deployed POP3 ordering by message send time, independent of IMAP.
    return "SELECT mm.id AS link_id, m.id, COALESCE(mr.sender,'') as sender, COALESCE(mr.recipient,'') as recipient, "
           "m.subject, m.body_path, "
           "mm.is_starred, mm.is_deleted, mm.is_important, "
           "COALESCE(mr.status,0) as status, UNIX_TIMESTAMP(m.send_time) AS send_time "
           "FROM mail_mailbox mm "
           "JOIN mails m ON mm.mail_id = m.id "
           "LEFT JOIN mail_recipients mr ON mr.mail_id = m.id "
           "WHERE mm.mailbox_id = ? AND mm.user_id = ? "
           "ORDER BY m.send_time DESC";
}

std::string build_imap_mailbox_exists_count() {
    return "SELECT COUNT(*) as cnt FROM mail_mailbox WHERE mailbox_id = ? AND user_id = ?";
}

std::string build_imap_mailbox_unseen_count() {
    return "SELECT COUNT(*) as cnt FROM mail_mailbox mm "
           "JOIN mail_recipients mr ON mr.mail_id = mm.mail_id AND mr.recipient = ("
           "  SELECT mail_address FROM users WHERE id = ?"
           ") "
           "WHERE mm.mailbox_id = ? AND mm.user_id = ? AND mr.status = 1";
}

std::string build_imap_read_uid_state() {
    return "SELECT s.uidvalidity, s.uidnext FROM imap_mailbox_state s "
           "JOIN imap_uid_schema us ON us.id = 1 AND us.ready = 1 "
           "WHERE s.mailbox_id = ?";
}

std::string build_imap_lookup_append_uid() {
    return "SELECT s.uidvalidity, mu.uid FROM mail_mailbox mm "
           "JOIN imap_mailbox_uid mu ON mu.mail_mailbox_id = mm.id AND mu.mailbox_id = mm.mailbox_id "
           "JOIN imap_mailbox_state s ON s.mailbox_id = mm.mailbox_id "
           "JOIN imap_uid_schema us ON us.id = 1 AND us.ready = 1 "
           "WHERE mm.mail_id = ? AND mm.mailbox_id = ? AND mm.user_id = ? "
           "AND s.uidnext BETWEEN 1 AND 4294967295 AND mu.uid < s.uidnext";
}

std::string build_imap_update_mail_flag_deleted() {
    return "UPDATE mail_mailbox SET is_deleted = ? WHERE mail_id = ? AND user_id = ? AND mailbox_id = ?";
}

std::string build_imap_update_mail_flag_starred() {
    return "UPDATE mail_mailbox SET is_starred = ? WHERE mail_id = ? AND user_id = ? AND mailbox_id = ?";
}

std::string build_imap_append_mail_metadata() {
    // send_time 列是 DATETIME：客户端绑定的是 epoch 整数，必须 FROM_UNIXTIME
    // 转换（裸整数在 STRICT_TRANS_TABLES 下报 Incorrect datetime value，
    // 2026-09-24 APPEND 实测）；与 build_insert_mail 的 FROM_UNIXTIME 一致。
    return "INSERT INTO mails (id, subject, body_path, send_time) "
           "VALUES (?, ?, ?, FROM_UNIXTIME(?))";
}

std::string build_imap_append_mail_recipient() {
    return "INSERT INTO mail_recipients (id, mail_id, sender, recipient, status) VALUES (?, ?, ?, ?, ?)";
}

std::string build_imap_append_mailbox() {
    // 生产 mail_mailbox 无 add_time 列（2026-10-21 生产实测
    // "Unknown column 'add_time' in 'field list'"，APPEND 必败）；仓库
    // config/sql/create_tables.sql 与生产有漂移，以生产为准。
    // id 由 AUTO_INCREMENT 生成，flag 列走表默认值——与 SMTP 入站路径
    // （persistent_queue 的三列 INSERT INTO mail_mailbox）保持同款。
    // 参数 {mail_id, mailbox_id, user_id}。
    return "INSERT INTO mail_mailbox (mail_id, mailbox_id, user_id) VALUES (?, ?, ?)";
}

// APPEND 失败回滚：三表逐个删，不赌生产 FK 级联。参数 {mail_id}。
std::string build_delete_mail_by_id() {
    return "DELETE FROM mails WHERE id = ?";
}

std::string build_delete_mail_recipients_by_mail() {
    return "DELETE FROM mail_recipients WHERE mail_id = ?";
}

std::string build_delete_mailbox_links_by_mail() {
    return "DELETE FROM mail_mailbox WHERE mail_id = ?";
}

std::string build_imap_select_status_total() {
    return "SELECT COUNT(*) as cnt FROM mail_mailbox WHERE mailbox_id = ? AND user_id = ?";
}

std::string build_imap_select_status_recent() {
    return "SELECT COUNT(*) as cnt FROM mail_mailbox mm "
           "JOIN mail_recipients mr ON mr.mail_id = mm.mail_id AND mr.recipient = ("
           "  SELECT mail_address FROM users WHERE id = ?"
           ") "
           "WHERE mm.mailbox_id = ? AND mm.user_id = ? AND mr.status = 1";
}

std::string build_imap_expunge_delete_mailbox() {
    return "DELETE FROM mail_mailbox WHERE mailbox_id = ? AND user_id = ? AND is_deleted = 1";
}

std::string build_imap_expunge_select_ids() {
    return "SELECT mail_id FROM mail_mailbox WHERE mailbox_id = ? AND user_id = ? AND is_deleted = 1";
}

std::string build_imap_create_mailbox() {
    return "INSERT INTO mailboxes (user_id, name, is_system, box_type) VALUES (?, ?, 0, 0)";
}

std::string build_imap_rename_mailbox() {
    return "UPDATE mailboxes SET name = ? WHERE id = ?";
}

std::string build_imap_delete_mailbox_messages() {
    return "DELETE FROM mail_mailbox WHERE mailbox_id = ?";
}

std::string build_imap_check_mailbox_is_system() {
    return "SELECT is_system FROM mailboxes WHERE id = ?";
}

std::string build_imap_delete_mailbox() {
    return "DELETE FROM mailboxes WHERE id = ?";
}

std::string build_imap_copy_check_exists() {
    return "SELECT id FROM mail_mailbox WHERE mail_id = ? AND mailbox_id = ? AND user_id = ?";
}

std::string build_imap_copy_insert_mailbox() {
    return "INSERT INTO mail_mailbox (id, mail_id, mailbox_id, user_id, is_starred, "
           "is_important, is_deleted, add_time) VALUES (?, ?, ?, ?, 0, 0, 0, NOW())";
}

// ============================================================
// webmail（只读列表/分页）
// ============================================================

std::string build_webmail_list_mailboxes() {
    return "SELECT mb.id, mb.name, mb.box_type, "
           "COUNT(mm.id) AS total, "
           "COALESCE(SUM(CASE WHEN mb.box_type <> 2 AND mr.status = 1 THEN 1 ELSE 0 END), 0) AS unread "
           "FROM mailboxes mb "
           "LEFT JOIN mail_mailbox mm ON mm.mailbox_id = mb.id AND mm.user_id = mb.user_id "
           "LEFT JOIN mail_recipients mr ON mr.mail_id = mm.mail_id AND mr.recipient = ? "
           "WHERE mb.user_id = ? "
           "GROUP BY mb.id, mb.name, mb.box_type ORDER BY mb.id";
}

std::string build_webmail_get_mailbox_by_id() {
    return "SELECT id, name, box_type FROM mailboxes WHERE id = ? AND user_id = ?";
}

std::string build_webmail_count_mailbox_mails() {
    return "SELECT COUNT(*) AS total FROM mail_mailbox WHERE mailbox_id = ? AND user_id = ?";
}

std::string build_webmail_list_mailbox_mails(std::uint32_t limit, std::uint32_t offset) {
    std::ostringstream s;
    s << "SELECT m.id, m.subject, UNIX_TIMESTAMP(m.send_time) AS send_time, "
      << "mm.is_starred, mm.is_important, mm.is_deleted, "
      << "EXISTS(SELECT 1 FROM attachments a WHERE a.mail_id = m.id) AS has_attachment, "
      << "COALESCE(MAX(CASE WHEN mr.recipient = ? THEN mr.sender END), '') AS sender, "
      << "COALESCE(GROUP_CONCAT(DISTINCT CASE WHEN mr.sender = ? THEN mr.recipient END), '') "
      << "AS recipients, "
      << "COALESCE(MAX(CASE WHEN mr.recipient = ? THEN mr.status END), 0) AS status "
      << "FROM mail_mailbox mm "
      << "JOIN mails m ON mm.mail_id = m.id "
      << "LEFT JOIN mail_recipients mr ON mr.mail_id = mm.mail_id "
      << "WHERE mm.mailbox_id = ? AND mm.user_id = ? "
      << "GROUP BY m.id, m.subject, m.send_time, mm.is_starred, mm.is_important, "
      << "mm.is_deleted, "
      << "EXISTS(SELECT 1 FROM attachments a WHERE a.mail_id = m.id) "
      << "ORDER BY m.send_time DESC, m.id DESC "
      << "LIMIT " << limit << " OFFSET " << offset;
    return s.str();
}

std::string build_webmail_get_mail_in_mailbox() {
    return "SELECT m.id, m.subject, m.body_path, "
           "UNIX_TIMESTAMP(m.send_time) AS send_time, "
           "mm.is_starred, mm.is_important, mm.is_deleted, "
           "CASE WHEN mb.box_type=2 THEN 0 ELSE COALESCE((SELECT MAX(mr.status) "
           "FROM mail_recipients mr WHERE mr.mail_id=m.id AND mr.recipient=u.mail_address),0) END AS status "
           "FROM mail_mailbox mm JOIN mails m ON mm.mail_id = m.id "
           "JOIN mailboxes mb ON mb.id=mm.mailbox_id AND mb.user_id=mm.user_id "
           "JOIN users u ON u.id=mm.user_id "
           "WHERE mm.mail_id = ? AND mm.mailbox_id = ? AND mm.user_id = ?";
}

// 与 IMAP get_mail_sender_async / get_mail_recipients_async 同口径
//（收件行多于一行为多收件人邮件，发件人取任一行均一致）
std::string build_webmail_get_mail_sender() {
    return "SELECT sender FROM mail_recipients WHERE mail_id = ? LIMIT 1";
}

std::string build_webmail_get_mail_recipients() {
    return "SELECT recipient FROM mail_recipients WHERE mail_id = ?";
}

std::string build_webmail_list_mail_attachments() {
    return "SELECT id, filename, file_size, mime_type FROM attachments "
           "WHERE mail_id = ? ORDER BY id";
}

// ============================================================
// 分片路由
// ============================================================

std::string build_shard_lookup(const std::string& table_name,
                                const std::string& email_column,
                                const std::string& shard_column) {
    return "SELECT " + shard_column + " FROM " + table_name + " WHERE " + email_column + " = ?";
}

// ============================================================
// 清理
// ============================================================

std::string build_delete_attachments_by_mail(std::uint64_t mail_id) {
    return "DELETE FROM attachments WHERE mail_id = " + std::to_string(mail_id);
}

std::string build_delete_recipients_by_mail(std::uint64_t mail_id) {
    return "DELETE FROM mail_recipients WHERE mail_id = " + std::to_string(mail_id);
}

std::string build_delete_mail_by_id(std::uint64_t mail_id) {
    return "DELETE FROM mails WHERE id = " + std::to_string(mail_id);
}

std::string build_delete_mail_recipients_by_id_list(const std::string& id_list) {
    return "DELETE FROM mail_recipients WHERE mail_id IN (" + id_list + ")";
}

std::string build_delete_mails_by_id_list(const std::string& id_list) {
    return "DELETE FROM mails WHERE id IN (" + id_list + ")";
}

// ============================================================
// 工具
// ============================================================

std::string build_select_last_insert_id() {
    return "SELECT LAST_INSERT_ID() AS id";
}

std::string build_select_row_count() {
    return "SELECT ROW_COUNT() AS affected";
}

// 简化版 recipients 插入（FSM DATA_END 路径使用，无 id/status 列）
std::string build_insert_recipients_simple(const mail& mail_data, IDBConnection* conn) {
    if (mail_data.to.empty()) return {};
    std::string sql = "INSERT INTO mail_recipients (mail_id, sender, recipient, source_message_id) VALUES";
    for (size_t i = 0; i < mail_data.to.size(); ++i) {
        sql += " (" + std::to_string(mail_data.id) + ", '" +
               (conn ? conn->escape_string(mail_data.from) : mail_data.from) + "', '" +
               (conn ? conn->escape_string(mail_data.to[i]) : mail_data.to[i]) + "', '" +
               (conn ? conn->escape_string(mail_data.source_message_id) : mail_data.source_message_id) + "')";
        if (i < mail_data.to.size() - 1) sql += ", ";
    }
    return sql + ";";
}

std::string build_delete_mail_by_body_path() {
    return "DELETE FROM mails WHERE body_path = ?";
}

std::string build_insert_attachment_single(std::uint64_t mail_id,
                                            const attachment& att,
                                            IDBConnection* conn) {
    const auto filename = clip_filename_for_db(att.filename);
    const auto mime_type = clip_mime_type_for_db(att.mime_type);
    return "INSERT INTO attachments (mail_id, filename, filepath, file_size, mime_type, upload_time) VALUES (" +
           std::to_string(mail_id) + ", '" +
           (conn ? conn->escape_string(filename) : filename) + "', '" +
           (conn ? conn->escape_string(att.filepath) : att.filepath) + "', " +
           std::to_string(att.file_size) + ", '" +
           (conn ? conn->escape_string(mime_type) : mime_type) + "', " +
           std::to_string(att.upload_time) + ")";
}

} // namespace sql
} // namespace db
} // namespace mail_system
