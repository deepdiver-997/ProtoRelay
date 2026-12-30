#include "mail_system/back/db/sql_queries.h"
#include "mail_system/back/entities/mail.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void check(const char* name, bool condition, const std::string& detail = {}) {
    if (condition) return;
    ++g_failures;
    std::cerr << "FAIL: " << name;
    if (!detail.empty()) std::cerr << " — " << detail;
    std::cerr << '\n';
}

void check_contains(const char* name, const std::string& sql, const std::string& expected_substr) {
    if (sql.find(expected_substr) != std::string::npos) return;
    ++g_failures;
    std::cerr << "FAIL: " << name << " — expected substring '" << expected_substr
              << "' not found in:\n  " << sql << '\n';
}

void check_eq(const char* name, const std::string& got, const std::string& want) {
    if (got == want) return;
    ++g_failures;
    std::cerr << "FAIL: " << name << " — got '" << got << "' want '" << want << "'\n";
}

// ---- Mail persistence ----

void test_build_insert_mail() {
    std::string sql = mail_system::db::sql::build_insert_mail(
        12345ULL, "Test Subject", "/tmp/body.eml", 1718234567, nullptr);
    check_contains("insert_mail_has_table", sql, "INSERT INTO mails");
    check_contains("insert_mail_has_id", sql, "12345");
    check_contains("insert_mail_has_subject", sql, "'Test Subject'");
    check_contains("insert_mail_has_body_path", sql, "'/tmp/body.eml'");
    check_contains("insert_mail_has_from_unixtime", sql, "FROM_UNIXTIME(1718234567)");
}

void test_build_insert_recipients() {
    mail m;
    m.id = 100ULL;
    m.from = "alice@example.com";
    m.to = {"bob@example.com", "charlie@qq.com"};
    m.ids = {200ULL, 201ULL};
    m.source_message_id = "<msg123@example.com>";

    std::string sql = mail_system::db::sql::build_insert_recipients(m, {"example.com"}, nullptr);
    check_contains("insert_rcpt_has_table", sql, "INSERT INTO mail_recipients");
    check_contains("insert_rcpt_has_mail_id", sql, "100");
    check_contains("insert_rcpt_has_sender", sql, "'alice@example.com'");
    check_contains("insert_rcpt_bob", sql, "'bob@example.com'");
    check_contains("insert_rcpt_charlie", sql, "'charlie@qq.com'");
    // same-domain status=1, external status=2
    check_contains("insert_rcpt_local_status", sql, ", 1, '");
    check_contains("insert_rcpt_external_status", sql, ", 2, '");
    check_contains("insert_rcpt_has_msgid", sql, "'<msg123@example.com>'");

    // 多域集合（2026-12-30 local_domains）：副域 status=1，集合外仍 2；大小写归一
    mail m2;
    m2.id = 101ULL;
    m2.from = "a@example.com";
    m2.to = {"b@u.example.com", "c@EXAMPLE.COM", "d@other.test"};
    m2.ids = {300ULL, 301ULL, 302ULL};
    m2.source_message_id = "";
    const std::string multi = mail_system::db::sql::build_insert_recipients(
        m2, {"example.com", "u.example.com"}, nullptr);
    const auto status_of = [&](const char* addr) {
        auto pos = multi.find(addr);
        auto comma = multi.find(',', pos);
        return multi.substr(comma + 2, 1);
    };
    check_eq("insert_rcpt_subdomain_status_local", status_of("'b@u.example.com'"), std::string("1"));
    check_eq("insert_rcpt_case_fold_status_local", status_of("'c@EXAMPLE.COM'"), std::string("1"));
    check_eq("insert_rcpt_outside_status_external", status_of("'d@other.test'"), std::string("2"));
}

void test_build_insert_recipient_single() {
    std::string sql = mail_system::db::sql::build_insert_recipient_single(
        100ULL, 300ULL, "alice@x.com", "bob@x.com", 1, "<mid>", nullptr);
    check_contains("insert_rcpt_single_table", sql, "INSERT INTO mail_recipients");
    check_contains("insert_rcpt_single_id", sql, "300");
    check_contains("insert_rcpt_single_mail_id", sql, "100");
    check_contains("insert_rcpt_single_sender", sql, "'alice@x.com'");
    check_contains("insert_rcpt_single_status", sql, ", 1, ");
}

void test_build_insert_mailbox() {
    std::string sql = mail_system::db::sql::build_insert_mailbox_for_recipient(
        100ULL, "bob@example.com", nullptr);
    check_contains("insert_mbox_table", sql, "INSERT INTO mail_mailbox");
    check_contains("insert_mbox_join", sql, "JOIN mailboxes mb");
    check_contains("insert_mbox_box_type", sql, "box_type = 1");
    check_contains("insert_mbox_recipient", sql, "'bob@example.com'");
}

void test_build_insert_attachments() {
    std::vector<attachment> atts;
    attachment a1;
    a1.filename = "report.pdf";
    a1.filepath = "/data/r1.pdf";
    a1.file_size = 1024;
    a1.mime_type = "application/pdf";
    atts.push_back(a1);

    std::string sql = mail_system::db::sql::build_insert_attachments(100ULL, atts, nullptr);
    check_contains("insert_att_table", sql, "INSERT INTO attachments");
    check_contains("insert_att_filename", sql, "'report.pdf'");
    check_contains("insert_att_mime", sql, "'application/pdf'");
    check_contains("insert_att_size", sql, "1024");

    // Empty list returns empty string
    std::string empty = mail_system::db::sql::build_insert_attachments(100ULL, {}, nullptr);
    check("insert_att_empty", empty.empty(), "expected empty string for no attachments");
}

// ---- Outbox ----

void test_build_insert_outbox_pending() {
    std::string sql = mail_system::db::sql::build_insert_outbox_pending(
        100ULL, "alice@x.com", "bob@y.com", 8, nullptr);
    check_contains("outbox_pending_table", sql, "INSERT INTO mail_outbox");
    check_contains("outbox_pending_status", sql, "status, priority, attempt_count, max_attempts, next_attempt_at) VALUES");
    check_contains("outbox_pending_nolease", sql, "NOW())");
    check_contains("outbox_pending_sender", sql, "'alice@x.com'");
    check_contains("outbox_pending_no_lease", sql, "NOW())");
}

void test_build_insert_outbox_reserved() {
    std::string sql = mail_system::db::sql::build_insert_outbox_reserved(
        100ULL, "alice@x.com", "bob@y.com", "worker-01", 30, nullptr);
    check_contains("outbox_resv_table", sql, "INSERT INTO mail_outbox");
    check_contains("outbox_resv_has_lease_cols", sql, "lease_owner, lease_until) VALUES");
    check_contains("outbox_resv_lease_owner", sql, "'worker-01'");
    check_contains("outbox_resv_lease_sec", sql, "INTERVAL 30 SECOND");
}

constexpr char kTestLeaseOwner[] = "0123456789abcdef0123456789abcdef";
constexpr char kExpectedLeaseFence[] =
    "WHERE id = 500 AND status = 1 AND CAST(lease_owner AS BINARY) = "
    "CAST('0123456789abcdef0123456789abcdef' AS BINARY)";

void test_build_outbox_claim_select() {
    std::string sql = mail_system::db::sql::build_outbox_claim_select(10);
    check_contains("claim_select_from", sql, "FROM mail_outbox o LEFT JOIN mails m");
    check_contains("claim_select_only_due_or_expired_and_under_cap", sql,
                   "WHERE ((o.status IN (0, 3) AND o.next_attempt_at <= NOW()) OR "
                   "(o.status = 1 AND o.lease_until IS NOT NULL AND o.lease_until <= NOW())) "
                   "AND o.attempt_count < o.max_attempts");
    check_contains("claim_select_limit", sql, "ORDER BY o.priority DESC, o.id ASC LIMIT 10");
}

void test_build_outbox_claim_update() {
    std::string sql = mail_system::db::sql::build_outbox_claim_update(500ULL, 2, kTestLeaseOwner, 30, nullptr);
    check_contains("claim_update_new_lease", sql,
                   "UPDATE mail_outbox SET status = 1, lease_owner = '0123456789abcdef0123456789abcdef', "
                   "lease_until = DATE_ADD(NOW(), INTERVAL 30 SECOND), attempt_count = attempt_count + 1");
    check_contains("claim_update_rechecks_attempt_due_expiry_and_cap", sql,
                   "WHERE id = 500 AND attempt_count = 2 AND "
                   "((status IN (0, 3) AND next_attempt_at <= NOW()) OR "
                   "(status = 1 AND lease_until IS NOT NULL AND lease_until <= NOW())) "
                   "AND attempt_count < max_attempts");
}

void test_build_outbox_sweep_exhausted_leases() {
    std::string sql = mail_system::db::sql::build_outbox_sweep_exhausted_leases(128);
    check_contains("exhausted_sweep_dead_with_unknown_outcome", sql,
                   "UPDATE mail_outbox SET status = 4, "
                   "last_error_message = 'Lease expired on final delivery attempt; delivery outcome unknown', "
                   "lease_owner = NULL, lease_until = NULL");
    check_contains("exhausted_sweep_only_expired_and_at_cap_bounded", sql,
                   "WHERE status = 1 AND lease_until IS NOT NULL AND lease_until <= NOW() "
                   "AND attempt_count >= max_attempts ORDER BY lease_until ASC, id ASC LIMIT 128");
}

void test_build_outbox_defer_unstarted() {
    std::string sql = mail_system::db::sql::build_outbox_defer_unstarted(500ULL, kTestLeaseOwner, 30, nullptr);
    check_contains("defer_unstarted_refunds_attempt_and_reschedules", sql,
                   "UPDATE mail_outbox SET status = 3, lease_owner = NULL, lease_until = NULL, "
                   "next_attempt_at = DATE_ADD(NOW(), INTERVAL 30 SECOND), "
                   "attempt_count = GREATEST(attempt_count - 1, 0), updated_at = NOW()");
    check_contains("defer_unstarted_fenced", sql, kExpectedLeaseFence);

    auto min_delay_sql = mail_system::db::sql::build_outbox_defer_unstarted(500ULL, kTestLeaseOwner, 0, nullptr);
    check_contains("defer_unstarted_min_delay", min_delay_sql, "INTERVAL 1 SECOND");
}

void test_build_outbox_mark_sent() {
    std::string sql = mail_system::db::sql::build_outbox_mark_sent(500ULL, kTestLeaseOwner, "250 OK", nullptr);
    check_contains("mark_sent_status_and_response", sql,
                   "UPDATE mail_outbox SET status = 2, sent_at = NOW(), smtp_response = '250 OK'");
    check_contains("mark_sent_null_lease", sql, "lease_owner = NULL, lease_until = NULL");
    check_contains("mark_sent_fenced", sql, kExpectedLeaseFence);
}

void test_build_outbox_mark_retry() {
    std::string sql = mail_system::db::sql::build_outbox_mark_retry(500ULL, kTestLeaseOwner, "try again", 60, nullptr);
    check_contains("mark_retry_atomic_attempt_cap", sql,
                   "UPDATE mail_outbox SET status = CASE WHEN attempt_count >= max_attempts THEN 4 ELSE 3 END");
    check_contains("mark_retry_reschedule_only_below_cap", sql,
                   "next_attempt_at = CASE WHEN attempt_count >= max_attempts THEN next_attempt_at "
                   "ELSE DATE_ADD(NOW(), INTERVAL 60 SECOND) END");
    check_contains("mark_retry_error_and_clear_lease", sql,
                   "last_error_message = 'try again', lease_owner = NULL, lease_until = NULL");
    check_contains("mark_retry_fenced", sql, kExpectedLeaseFence);
}

void test_build_outbox_mark_dead() {
    std::string sql = mail_system::db::sql::build_outbox_mark_dead(500ULL, kTestLeaseOwner, "timeout", nullptr);
    check_contains("mark_dead_status_and_error", sql,
                   "UPDATE mail_outbox SET status = 4, last_error_message = 'timeout'");
    check_contains("mark_dead_null_lease", sql, "lease_owner = NULL, lease_until = NULL");
    check_contains("mark_dead_fenced", sql, kExpectedLeaseFence);
}

// ---- Mail load ----

void test_build_load_mail_metadata() {
    std::string sql = mail_system::db::sql::build_load_mail_metadata(100ULL);
    check_contains("load_mail_table", sql, "FROM mails");
    check_contains("load_mail_id", sql, "100");
    check_contains("load_mail_limit", sql, "LIMIT 1");
}

void test_build_load_mail_recipients() {
    std::string sql = mail_system::db::sql::build_load_mail_recipients(100ULL);
    check_contains("load_rcpt_table", sql, "FROM mail_recipients");
    check_contains("load_rcpt_order", sql, "ORDER BY id ASC");
}

void test_build_load_mail_attachments() {
    std::string sql = mail_system::db::sql::build_load_mail_attachments(100ULL);
    check_contains("load_att_table", sql, "FROM attachments");
    check_contains("load_att_order", sql, "ORDER BY id ASC");
}

// ---- Dedup ----

void test_build_dedup_by_subject_sender() {
    std::string sql = mail_system::db::sql::build_dedup_by_subject_sender(
        "Hello", "alice@x.com", 600, nullptr);
    check_contains("dedup_ss_table", sql, "FROM mails");
    check_contains("dedup_ss_subquery", sql, "SELECT mail_id FROM mail_recipients");
    check_contains("dedup_ss_timestampdiff", sql, "TIMESTAMPDIFF(SECOND");
    check_contains("dedup_ss_window", sql, "BETWEEN 0 AND 600");
    check_contains("dedup_ss_subject", sql, "'Hello'");
}

void test_build_dedup_by_ssr() {
    std::string sql = mail_system::db::sql::build_dedup_by_subject_sender_recipient(
        "Hello", "alice@x.com", "bob@x.com", 600, nullptr);
    check_contains("dedup_ssr_join", sql, "JOIN mails m");
    check_contains("dedup_ssr_all", sql, "r.sender='alice@x.com'");
    check_contains("dedup_ssr_rcpt", sql, "r.recipient='bob@x.com'");
    check_contains("dedup_ssr_subject", sql, "m.subject='Hello'");
}

void test_build_dedup_by_msgid() {
    std::string sql = mail_system::db::sql::build_dedup_by_message_id(
        "alice@x.com", "bob@x.com", "<abc123>", nullptr);
    check_contains("dedup_msgid_table", sql, "FROM mail_recipients");
    check_contains("dedup_msgid_sender", sql, "sender='alice@x.com'");
    check_contains("dedup_msgid_rcpt", sql, "recipient='bob@x.com'");
    check_contains("dedup_msgid_id", sql, "source_message_id='<abc123>'");
}

// ---- Auth ----

void test_build_auth_user_query() {
    std::string sql = mail_system::db::sql::build_auth_user_query();
    check_contains("auth_user_from", sql, "FROM users");
    check_contains("auth_user_where", sql, "mail_address = ?");
}

void test_build_update_last_login() {
    std::string sql = mail_system::db::sql::build_update_last_login();
    check_contains("update_login_table", sql, "UPDATE users");
    check_contains("update_login_where", sql, "mail_address = ?");
}

// rehash-on-login 回写：必须是 CAS（WHERE 限定旧 password 值）。
// 去掉旧值守卫 = 用户用旧密码登录期间管理员改的新密码会被 bcrypt(旧密码) 覆盖回去。
void test_build_update_password_hash() {
    std::string sql = mail_system::db::sql::build_update_password_hash();
    check_contains("update_pwd_table",      sql, "UPDATE users");
    check_contains("update_pwd_set",        sql, "SET password = ?");
    check_contains("update_pwd_where_addr", sql, "mail_address = ?");
    check_contains("update_pwd_cas_guard",  sql, "AND password = ?");
    // 三个占位符，顺序 {new_hash, mail_address, old_stored}
    size_t marks = 0;
    for (char c : sql) if (c == '?') ++marks;
    check("update_pwd_three_params", marks == 3, "expected 3 placeholders, got " + std::to_string(marks));
}

void test_build_recipient_exists_query() {
    std::string sql = mail_system::db::sql::build_recipient_exists_query();
    check_contains("rcpt_exists_from", sql, "FROM users");
    check_contains("rcpt_exists_where", sql, "mail_address = ?");
    check_contains("rcpt_exists_limit", sql, "LIMIT 1");
}

void test_build_alias_targets_query() {
    std::string sql = mail_system::db::sql::build_alias_targets_query();
    check_contains("alias_from", sql, "FROM mail_aliases");
    // 防链兜底：目标必须 JOIN users 且在用——别名不是 users 行，alias→alias
    // 链即使脏写入也查不出目标，读路径天然无环
    check_contains("alias_join_users", sql, "JOIN users u ON u.mail_address = ua.target_address AND u.status = 1");
    check_contains("alias_where", sql, "ua.alias_address = ?");
    check_contains("alias_active_only", sql, "ua.is_active = 1");
}

void test_build_increment_sent_today_query() {
    std::string sql = mail_system::db::sql::build_increment_sent_today_query();
    check_contains("sent_quota_update", sql, "UPDATE users");
    // 跨天归零：sent_date != 今天时按 0 计
    check_contains("sent_quota_reset_cross_day", sql, "IF(sent_date = CURRENT_DATE, sent_today, 0) + 1");
    check_contains("sent_quota_date_stamp", sql, "sent_date  = CURRENT_DATE");
    // 条件卡超限：配额 WHERE 与参数化占位符
    check_contains("sent_quota_where", sql, "mail_address = ?");
    check_contains("sent_quota_limit_cond", sql, "IF(sent_date = CURRENT_DATE, sent_today, 0) < ?");
}

// ---- IMAP ----

void test_build_imap_list_mailboxes() {
    std::string sql = mail_system::db::sql::build_imap_list_mailboxes();
    check_contains("imap_list_table", sql, "FROM mailboxes");
    check_contains("imap_list_where", sql, "user_id = ?");
}

void test_build_imap_get_mailbox_mails() {
    std::string sql = mail_system::db::sql::build_imap_get_mailbox_mails();
    check_contains("imap_mails_join_mm", sql, "FROM mail_mailbox mm");
    check_contains("imap_mails_join_m", sql, "JOIN mails m");
    check_contains("imap_mails_join_mr", sql, "JOIN mail_recipients mr");
    check_contains("imap_mails_order", sql, "ORDER BY mu.uid ASC");
    check_contains("imap_mails_uid", sql, "mu.uid AS uid");
    check_contains("imap_mails_keeps_unmapped_rows", sql, "LEFT JOIN imap_mailbox_uid mu");
    const auto pop3 = mail_system::db::sql::build_pop3_get_mailbox_mails();
    check_contains("pop3_mails_order", pop3, "ORDER BY m.send_time DESC");
    check("pop3_mails_no_imap_mapping", pop3.find("imap_mailbox_uid") == std::string::npos,
          "POP3 does not depend on IMAP UID migration");
}

void test_build_imap_mailbox_unseen_count() {
    std::string sql = mail_system::db::sql::build_imap_mailbox_unseen_count();
    check_contains("imap_unseen_count", sql, "COUNT(*)");
    check_contains("imap_unseen_status", sql, "mr.status = 1");
}

void test_build_imap_uidnext() {
    const auto read = mail_system::db::sql::build_imap_read_uid_state();
    check_contains("uidnext_read_select", read, "SELECT s.uidvalidity, s.uidnext FROM imap_mailbox_state s");
    check_contains("uidnext_read_ready", read, "us.ready = 1");
    check_contains("uidnext_read_mailbox", read, "WHERE s.mailbox_id = ?");
    const auto appended = mail_system::db::sql::build_imap_lookup_append_uid();
    check_contains("append_uid_lookup", appended, "SELECT s.uidvalidity, mu.uid");
    check_contains("append_uid_owner", appended, "WHERE mm.mail_id = ? AND mm.mailbox_id = ? AND mm.user_id = ?");
}

void test_build_imap_append_queries() {
    std::string meta = mail_system::db::sql::build_imap_append_mail_metadata();
    check_contains("imap_append_meta", meta, "INSERT INTO mails");

    std::string rcpt = mail_system::db::sql::build_imap_append_mail_recipient();
    check_contains("imap_append_rcpt", rcpt, "INSERT INTO mail_recipients");

    std::string mbox = mail_system::db::sql::build_imap_append_mailbox();
    check_contains("imap_append_mbox", mbox, "INSERT INTO mail_mailbox");
    // 生产 mail_mailbox 无 add_time 列（2026-10-21 生产实测 Unknown column，
    // APPEND 必败）。schema 以生产为准，builder 不得再引用 add_time/id。
    check("imap_append_mbox_no_add_time", mbox.find("add_time") == std::string::npos,
          "mail_mailbox INSERT must not reference add_time (production schema)");

    // APPEND 失败回滚三件套（逐表显式删，不赌生产 FK 级联）
    check_contains("delete_mail_by_id", mail_system::db::sql::build_delete_mail_by_id(),
                   "DELETE FROM mails WHERE id = ?");
    check_contains("delete_mail_recipients_by_mail",
                   mail_system::db::sql::build_delete_mail_recipients_by_mail(),
                   "DELETE FROM mail_recipients WHERE mail_id = ?");
    check_contains("delete_mailbox_links_by_mail",
                   mail_system::db::sql::build_delete_mailbox_links_by_mail(),
                   "DELETE FROM mail_mailbox WHERE mail_id = ?");
}

void test_build_imap_expunge() {
    std::string del = mail_system::db::sql::build_imap_expunge_delete_mailbox();
    check_contains("imap_expunge_del", del, "DELETE FROM mail_mailbox");
    check_contains("imap_expunge_cond", del, "is_deleted = 1");
}

void test_build_imap_copy() {
    std::string check_sql = mail_system::db::sql::build_imap_copy_check_exists();
    check_contains("imap_copy_check", check_sql, "FROM mail_mailbox");

    std::string insert_sql = mail_system::db::sql::build_imap_copy_insert_mailbox();
    check_contains("imap_copy_insert", insert_sql, "INSERT INTO mail_mailbox");
}

// ---- Shard routing ----

void test_build_shard_lookup() {
    std::string sql = mail_system::db::sql::build_shard_lookup(
        "user_shards", "email", "shard_id");
    check_contains("shard_table", sql, "FROM user_shards");
    check_contains("shard_col", sql, "SELECT shard_id");
    check_contains("shard_email", sql, "email = ?");
}

// ---- Cleanup ----

void test_build_delete_queries() {
    check_contains("del_att", mail_system::db::sql::build_delete_attachments_by_mail(100),
                   "DELETE FROM attachments WHERE mail_id = 100");
    check_contains("del_rcpt", mail_system::db::sql::build_delete_recipients_by_mail(100),
                   "DELETE FROM mail_recipients WHERE mail_id = 100");
    check_contains("del_mail", mail_system::db::sql::build_delete_mail_by_id(100),
                   "DELETE FROM mails WHERE id = 100");
    check_contains("del_rcpts_list", mail_system::db::sql::build_delete_mail_recipients_by_id_list("1,2,3"),
                   "DELETE FROM mail_recipients WHERE mail_id IN (1,2,3)");
    check_contains("del_mails_list", mail_system::db::sql::build_delete_mails_by_id_list("1,2,3"),
                   "DELETE FROM mails WHERE id IN (1,2,3)");
}

// ---- Subject 超长兜底（2026-09-04 入站 1406 丢信事故）----

void test_clip_subject_helper() {
    auto& clip = mail_system::db::sql::clip_subject_for_db;

    // 短主题原样通过
    check("clip_short_passthrough", clip("Hello") == "Hello");
    check("clip_empty", clip("").empty());

    // ASCII 超长：截到恰好 kMaxSubjectChars 个字符，且保持前缀
    std::string long_ascii(1200, 'A');
    check("clip_ascii_len", clip(long_ascii).size() == mail_system::db::sql::kMaxSubjectChars,
          "expected clamp to column width");
    check("clip_ascii_prefix", clip(long_ascii) == std::string(mail_system::db::sql::kMaxSubjectChars, 'A'));

    // UTF-8 多字节：998 个汉字恰好占满预算（按字符计 1/字，3 字节/字）
    std::string cjk998;
    for (size_t i = 0; i < mail_system::db::sql::kMaxSubjectChars; ++i) cjk998 += "中";
    std::string cjk1000 = cjk998 + "中西";
    check("clip_cjk_exact_fit", clip(cjk998) == cjk998);
    check("clip_cjk_char_boundary", clip(cjk1000) == cjk998,
          "截断不得切断多字节序列（不能多出半个字）");

    // 引号按转义后 2 字符计预算：600 个 ' → 恰好 499 个（998/2，防转义膨胀破列宽）
    std::string quotes600(600, '\'');
    check("clip_quote_escape_budget", clip(quotes600).size() == 499,
          "预算须按 escape_string 后的字符数计");
}

void test_build_insert_mail_clamps_long_subject() {
    // 1200 个 'A'：入库 SQL 中 subject 段必须是 998 个 A，不能更多
    std::string long_subject(1200, 'A');
    std::string sql = mail_system::db::sql::build_insert_mail(
        12345ULL, long_subject, "/tmp/body.eml", 1718234567, nullptr);
    std::string expect998(mail_system::db::sql::kMaxSubjectChars, 'A');
    std::string expect999(mail_system::db::sql::kMaxSubjectChars + 1, 'A');
    check_contains("insert_mail_clamped_subject", sql, "'" + expect998 + "'");
    check("insert_mail_no_overrun", sql.find("'" + expect999) == std::string::npos,
          "subject 超过列宽，未截断");

    // 中文超长主题（1200 字 > 998 字符预算）按字符边界截断
    std::string long_cjk;
    for (int i = 0; i < 1200; ++i) long_cjk += "中";
    std::string cjk_sql = mail_system::db::sql::build_insert_mail(
        12345ULL, long_cjk, "/tmp/body.eml", 1718234567, nullptr);
    std::string cjk_expect;
    for (size_t i = 0; i < mail_system::db::sql::kMaxSubjectChars; ++i) cjk_expect += "中";
    check_contains("insert_mail_clamped_cjk", cjk_sql, "'" + cjk_expect + "'");

    // 短主题不受影响（回归：原有行为不变）
    std::string short_sql = mail_system::db::sql::build_insert_mail(
        12345ULL, "Test Subject", "/tmp/body.eml", 1718234567, nullptr);
    check_contains("insert_mail_short_untouched", short_sql, "'Test Subject'");
}

void test_build_insert_mail_clamp_accounts_for_escaping() {
    // 600 个单引号：helper 按「将被转义」保守计预算（生产路径必传 conn），
    // 每个引号成本 2 → 截为 499 个，escape 后恰好 998 字符，不超列宽
    std::string quotes(600, '\'');
    std::string sql = mail_system::db::sql::build_insert_mail(
        12345ULL, quotes, "/tmp/body.eml", 1718234567, nullptr);
    // 引号会与外层定界符连成一片，用定长 run 精确判界：
    // 499 个 subject 引号 + 外层 2 个 = 501 连引号后接 ", '/tmp"；多一个引号即超预算
    std::string run501(501, '\'');
    std::string run502(502, '\'');
    check("insert_mail_quote_budget", sql.find(run501 + ", '/tmp") != std::string::npos);
    check("insert_mail_quote_no_overrun", sql.find(run502 + ", '/tmp") == std::string::npos,
          "转义膨胀预算未生效");
}

void test_build_insert_mail_with_status_clamps() {
    std::string long_subject(1200, 'A');
    std::string sql = mail_system::db::sql::build_insert_mail_with_status(
        12345ULL, long_subject, "/tmp/body.eml", 1, nullptr);
    std::string expect998(mail_system::db::sql::kMaxSubjectChars, 'A');
    check_contains("insert_status_clamped_subject", sql, "'" + expect998 + "'");
}

void test_dedup_clamps_consistently() {
    // 库里存截断后的主题，去重 WHERE 必须用同一截断结果，否则超长主题永不命中去重
    std::string long_subject(1200, 'A');
    std::string expect998(mail_system::db::sql::kMaxSubjectChars, 'A');

    std::string insert_sql = mail_system::db::sql::build_insert_mail(
        12345ULL, long_subject, "/tmp/body.eml", 1718234567, nullptr);
    std::string ss = mail_system::db::sql::build_dedup_by_subject_sender(
        long_subject, "alice@x.com", 600, nullptr);
    std::string ssr = mail_system::db::sql::build_dedup_by_subject_sender_recipient(
        long_subject, "alice@x.com", "bob@x.com", 600, nullptr);

    check_contains("dedup_ss_clamped", ss, "subject = '" + expect998 + "'");
    check_contains("dedup_ssr_clamped", ssr, "m.subject='" + expect998 + "'");
    // 与入库截断结果逐字一致（同为 998 个 A，子串匹配即证明前缀一致）
    check("dedup_matches_insert", insert_sql.find("'" + expect998 + "'") != std::string::npos);
}

// ---- 附件 mime_type/filename 超长兜底（2026-10-29 入站附件 1406 丢信事故）----

void test_clip_mime_type_helper() {
    auto& clip = mail_system::db::sql::clip_mime_type_for_db;

    // 简单类型原样通过
    check("mime_passthrough", clip("application/pdf") == "application/pdf");
    check("mime_empty", clip("").empty());

    // 真实事故形态：Content-Type 头带 RFC 2047 编码文件名参数，整串远超 100 字符，
    // 只留 type/subtype
    std::string real_world = "application/pdf; name=\"=?utf-8?b?";
    real_world += std::string(120, 'q');
    real_world += "?=\"";
    check("mime_strips_params", clip(real_world) == "application/pdf",
          "参数段不入库，type/subtype 完整保留");

    // ';' 前带空白：去尾随空白
    check("mime_trim_before_semi", clip("application/pdf ; name=\"x.pdf\"") == "application/pdf");
    check("mime_trailing_space_only", clip("text/plain  ") == "text/plain");

    // 畸形值（无 ';' 的超长 token）退化为列宽兜底截断
    std::string giant(500, 'x');
    check("mime_budget_clamp", clip(giant).size() == mail_system::db::sql::kMaxMimeChars,
          "无 ';' 的畸形头也必须截到列宽内");
}

void test_clip_filename_helper() {
    auto& clip = mail_system::db::sql::clip_filename_for_db;

    check("fname_passthrough", clip("新课件_大学物理.pdf") == "新课件_大学物理.pdf");

    // ASCII 超长：截到恰好列宽
    std::string long_ascii(400, 'a');
    check("fname_ascii_len", clip(long_ascii).size() == mail_system::db::sql::kMaxFilenameChars);

    // UTF-8 多字节：不切断字符边界
    std::string cjk300;
    for (int i = 0; i < 300; ++i) cjk300 += "名";
    std::string cjk_expect;
    for (size_t i = 0; i < mail_system::db::sql::kMaxFilenameChars; ++i) cjk_expect += "名";
    check("fname_cjk_boundary", clip(cjk300) == cjk_expect);

    // 引号按转义后 2 字符计预算：255/2 → 恰好 127 个
    std::string quotes300(300, '"');
    check("fname_quote_budget", clip(quotes300).size() == 127,
          "预算须按 escape_string 后的字符数计");
}

void test_build_insert_attachments_clamps() {
    attachment att;
    att.id = 1;
    att.mail_id = 7;
    att.filename = std::string(400, 'a');
    att.filepath = "/tmp/x";
    att.mime_type = "application/pdf; name=\"=?utf-8?b?" + std::string(120, 'q') + "?=\"";
    att.file_size = 322765;
    att.upload_time = 1793345600;

    std::string sql = mail_system::db::sql::build_insert_attachments(att.mail_id, {att}, nullptr);
    check_contains("insert_att_mime_clipped", sql, "'application/pdf'");
    check("insert_att_no_params", sql.find("name=") == std::string::npos,
          "参数段不得入库（1406 根因）");
    std::string expect255(mail_system::db::sql::kMaxFilenameChars, 'a');
    std::string expect256(mail_system::db::sql::kMaxFilenameChars + 1, 'a');
    check_contains("insert_att_filename_clamped", sql, "'" + expect255 + "'");
    check("insert_att_filename_no_overrun", sql.find("'" + expect256) == std::string::npos,
          "filename 超过列宽，未截断");

    // 单条插入路径同样兜底
    std::string single = mail_system::db::sql::build_insert_attachment_single(att.mail_id, att, nullptr);
    check_contains("insert_att_single_mime_clipped", single, "'application/pdf'");
    check("insert_att_single_no_params", single.find("name=") == std::string::npos);

    // 正常短值不受影响
    att.filename = "report.pdf";
    att.mime_type = "application/pdf";
    std::string plain = mail_system::db::sql::build_insert_attachments(att.mail_id, {att}, nullptr);
    check_contains("insert_att_short_untouched", plain, "'report.pdf', '/tmp/x', 322765, 'application/pdf'");
}

// ---- webmail（只读列表/分页） ----

void test_build_webmail_queries() {
    namespace sql = mail_system::db::sql;

    std::string list_mb = sql::build_webmail_list_mailboxes();
    check_contains("webmail_list_mb_tables", list_mb, "FROM mailboxes mb");
    check_contains("webmail_list_mb_mm_join", list_mb,
                   "LEFT JOIN mail_mailbox mm ON mm.mailbox_id = mb.id");
    // 聚合不放大：mr 必须限定本人收件行（(mail_id, recipient) 唯一），
    // 否则多收件人邮件会把 total/unread 按收件人数翻倍
    check_contains("webmail_list_mb_own_row", list_mb,
                   "LEFT JOIN mail_recipients mr ON mr.mail_id = mm.mail_id AND mr.recipient = ?");
    check_contains("webmail_list_mb_unread_rule", list_mb,
                   "SUM(CASE WHEN mb.box_type <> 2 AND mr.status = 1 THEN 1 ELSE 0 END)");
    check_contains("webmail_list_mb_user_filter", list_mb, "WHERE mb.user_id = ?");
    check_contains("webmail_list_mb_group", list_mb,
                   "GROUP BY mb.id, mb.name, mb.box_type");

    std::string get_mb = sql::build_webmail_get_mailbox_by_id();
    // 归属校验合一：跨用户访问同箱 id 查 0 行 → 上层 404
    check_contains("webmail_get_mb_ownership", get_mb,
                   "FROM mailboxes WHERE id = ? AND user_id = ?");

    std::string count = sql::build_webmail_count_mailbox_mails();
    check_contains("webmail_count_scope", count,
                   "FROM mail_mailbox WHERE mailbox_id = ? AND user_id = ?");

    std::string page = sql::build_webmail_list_mailbox_mails(10, 20);
    check_contains("webmail_page_from", page,
                   "FROM mail_mailbox mm JOIN mails m ON mm.mail_id = m.id");
    check_contains("webmail_page_scope", page,
                   "WHERE mm.mailbox_id = ? AND mm.user_id = ?");
    // 双视角聚合：sender=本人收件行，recipients=本人发件行
    check_contains("webmail_page_sender_view", page,
                   "MAX(CASE WHEN mr.recipient = ? THEN mr.sender END)");
    check_contains("webmail_page_rcpt_view", page,
                   "GROUP_CONCAT(DISTINCT CASE WHEN mr.sender = ? THEN mr.recipient END)");
    check_contains("webmail_page_status_view", page,
                   "MAX(CASE WHEN mr.recipient = ? THEN mr.status END)");
    check_contains("webmail_page_attachment_probe", page,
                   "EXISTS(SELECT 1 FROM attachments a WHERE a.mail_id = m.id)");
    check_contains("webmail_page_group_by", page, "GROUP BY m.id");
    // 稳定序：send_time 同秒靠雪花 id 决胜，翻页不重不漏
    check_contains("webmail_page_order", page,
                   "ORDER BY m.send_time DESC, m.id DESC");
    check_contains("webmail_page_limit_offset", page, "LIMIT 10 OFFSET 20");

    std::string page0 = sql::build_webmail_list_mailbox_mails(100, 0);
    check_contains("webmail_page_first_page", page0, "LIMIT 100 OFFSET 0");
}

// ---- Utilities ----

void test_build_select_last_insert_id() {
    std::string sql = mail_system::db::sql::build_select_last_insert_id();
    check_contains("last_insert_id", sql, "LAST_INSERT_ID()");
}

void test_build_select_row_count() {
    std::string sql = mail_system::db::sql::build_select_row_count();
    check_contains("row_count", sql, "ROW_COUNT()");
}

} // namespace

int main() {
    std::cout << "Running SQL query tests...\n";

    test_build_insert_mail();
    test_build_insert_recipients();
    test_build_insert_recipient_single();
    test_build_insert_mailbox();
    test_build_insert_attachments();

    test_build_insert_outbox_pending();
    test_build_insert_outbox_reserved();
    test_build_outbox_claim_select();
    test_build_outbox_claim_update();
    test_build_outbox_sweep_exhausted_leases();
    test_build_outbox_defer_unstarted();
    test_build_outbox_mark_sent();
    test_build_outbox_mark_retry();
    test_build_outbox_mark_dead();

    test_build_load_mail_metadata();
    test_build_load_mail_recipients();
    test_build_load_mail_attachments();

    test_build_dedup_by_subject_sender();
    test_build_dedup_by_ssr();
    test_build_dedup_by_msgid();

    test_clip_subject_helper();
    test_build_insert_mail_clamps_long_subject();
    test_build_insert_mail_clamp_accounts_for_escaping();
    test_build_insert_mail_with_status_clamps();
    test_dedup_clamps_consistently();

    test_clip_mime_type_helper();
    test_clip_filename_helper();
    test_build_insert_attachments_clamps();

    test_build_auth_user_query();
    test_build_update_last_login();
    test_build_update_password_hash();
    test_build_recipient_exists_query();
    test_build_alias_targets_query();
    test_build_increment_sent_today_query();

    test_build_imap_list_mailboxes();
    test_build_imap_get_mailbox_mails();
    test_build_imap_mailbox_unseen_count();
    test_build_imap_uidnext();
    test_build_imap_append_queries();
    test_build_imap_expunge();
    test_build_imap_copy();

    test_build_webmail_queries();

    test_build_shard_lookup();

    test_build_delete_queries();

    test_build_select_last_insert_id();
    test_build_select_row_count();

    if (g_failures == 0) {
        std::cout << "All SQL query tests passed!\n";
        return 0;
    }

    std::cerr << '\n' << g_failures << " test(s) FAILED.\n";
    return 1;
}
