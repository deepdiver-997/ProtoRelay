#include "mail_system/back/repository/inbound_spool_recipients.h"
#include "mail_system/back/algorithm/smtp_utils.h"

#include <charconv>
#include <limits>
#include <unordered_set>

namespace mail_system::repository {
namespace {
constexpr auto direct =
    "SELECT u.mail_address AS address,u.id AS user_id,b.id AS mailbox_id,s.uidvalidity,s.uidnext "
    "FROM users u LEFT JOIN mailboxes b ON b.user_id=u.id AND b.box_type=1 AND b.is_system=1 "
    "LEFT JOIN imap_mailbox_state s ON s.mailbox_id=b.id "
    "WHERE u.mail_address=? AND u.status=1 LIMIT 2";
constexpr auto aliases =
    "SELECT u.mail_address AS address,u.id AS user_id,b.id AS mailbox_id,s.uidvalidity,s.uidnext "
    "FROM mail_aliases a JOIN users u ON u.mail_address=a.target_address AND u.status=1 "
    "LEFT JOIN mailboxes b ON b.user_id=u.id AND b.box_type=1 AND b.is_system=1 "
    "LEFT JOIN imap_mailbox_state s ON s.mailbox_id=b.id "
    "WHERE a.alias_address=? AND a.is_active=1 ORDER BY u.id LIMIT 101";

template <typename Integer>
bool read_positive(const std::string& text, Integer& value) {
    const auto end = text.data() + text.size();
    const auto [parsed, err] = std::from_chars(text.data(), end, value);
    return err == std::errc{} && parsed == end && value > 0;
}
} // namespace

InboundSpoolRecipients resolve_inbound_spool_recipients(DBPool& db, const std::string& address,
                                                       const std::vector<std::string>& local_domains) {
    auto lease = db.acquire_connection();
    auto* conn = lease ? lease->operator->() : nullptr;
    if (!conn || !conn->is_connected()) return {};

    auto result = conn->query(direct, {address});
    if (!result || result->get_row_count() > 1) return {};
    if (result->get_row_count() == 0) result = conn->query(aliases, {address});
    if (!result) return {};
    const auto rows = result->get_all_rows();
    if (rows.empty()) return {InboundSpoolLookup::unknown, {}};
    if (rows.size() > inbound_spool_max_recipients) return {InboundSpoolLookup::too_many, {}};

    const auto is_local = [&](const std::string& d) {
        for (const auto& x : local_domains)
            if (algorithm::to_lower(x) == d) return true;
        return false;
    };
    std::unordered_set<uint64_t> mailboxes;
    InboundSpoolRecipients pinned{InboundSpoolLookup::found, {}};
    pinned.targets.reserve(rows.size());
    for (const auto& row : rows) {
        if (!row.count("address") || !row.count("user_id") || !row.count("mailbox_id") ||
            !row.count("uidvalidity") || !row.count("uidnext")) return {};
        uint32_t uidnext = 0;
        if (!read_positive(row.at("uidnext"), uidnext) || uidnext == std::numeric_limits<uint32_t>::max()) return {};
        InboundSpoolTarget target;
        target.address = row.at("address");
        const auto at = target.address.rfind('@');
        if (at == std::string::npos || at == 0 || !is_local(algorithm::to_lower(target.address.substr(at + 1))) ||
            !read_positive(row.at("user_id"), target.user_id) || !read_positive(row.at("mailbox_id"), target.mailbox_id) ||
            !read_positive(row.at("uidvalidity"), target.uidvalidity) || !mailboxes.insert(target.mailbox_id).second)
            return {};
        pinned.targets.push_back(std::move(target));
    }
    return pinned;
}

} // namespace mail_system::repository
