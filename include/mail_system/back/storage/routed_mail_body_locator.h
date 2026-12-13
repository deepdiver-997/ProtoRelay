#pragma once

#include "mail_system/back/storage/local_segment_locator.h"

#include <string>

namespace mail_system::storage {

inline constexpr std::size_t kMaxRoutedMailBodyBytes = 255;
inline constexpr std::string_view kRoutedFileKeyPrefix = "file-v1/";

enum class MailBodySourceKind { local_file, local_segment, s3_split };

inline bool valid_mail_body_store_id(std::string_view id) noexcept {
    return !id.empty() && id.size() <= 32 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}

inline bool parse_routed_file_key(std::string_view key, std::uint64_t& mail_id) noexcept {
    if (key.substr(0, kRoutedFileKeyPrefix.size()) != kRoutedFileKeyPrefix) return false;
    key.remove_prefix(kRoutedFileKeyPrefix.size());
    return local_segment_locator::uint_token(local_segment_locator::take_token(key), mail_id) &&
           mail_id != 0 && local_segment_locator::valid_nonce(key);
}

struct RoutedMailBodyLocator {
    std::string_view store_id;
    std::string_view key;
    MailBodySourceKind kind = MailBodySourceKind::local_file;
    std::uint64_t mail_id = 0;
};

// Only canonical, committed SMTP keys are allowed inside an envelope. The
// provider kind is inferred from the key, independently of store selection.
inline bool parse_routed_mail_body_locator(std::string_view locator, RoutedMailBodyLocator& parsed) noexcept {
    if (locator.size() > kMaxRoutedMailBodyBytes ||
        locator.substr(0, kRoutedMailBodyPrefix.size()) != kRoutedMailBodyPrefix) return false;
    locator.remove_prefix(kRoutedMailBodyPrefix.size());
    const auto store_id = local_segment_locator::take_token(locator);
    if (!valid_mail_body_store_id(store_id)) return false;

    std::uint64_t mail_id = 0;
    if (parse_routed_file_key(locator, mail_id)) {
        parsed = {store_id, locator, MailBodySourceKind::local_file, mail_id};
        return true;
    }
    local_segment_locator::Locator segment;
    if (local_segment_locator::parse_final(locator, segment) && segment.mail_id != 0) {
        parsed = {store_id, locator, MailBodySourceKind::local_segment, segment.mail_id};
        return true;
    }
    if (!is_split_mail_key(locator)) return false;
    const auto tail = locator.substr(kSplitMailKeyPrefix.size());
    const auto dash = tail.find('-');
    if (dash == std::string_view::npos || !local_segment_locator::uint_token(tail.substr(0, dash), mail_id) ||
        mail_id == 0 || !local_segment_locator::valid_nonce(tail.substr(dash + 1))) return false;
    parsed = {store_id, locator, MailBodySourceKind::s3_split, mail_id};
    return true;
}

inline bool valid_routed_mail_body_locator(std::string_view locator, std::uint64_t mail_id) noexcept {
    RoutedMailBodyLocator parsed;
    return parse_routed_mail_body_locator(locator, parsed) && parsed.mail_id == mail_id;
}

inline std::string make_routed_mail_body_locator(std::string_view store_id, std::string_view key) {
    if (!valid_mail_body_store_id(store_id) || key.size() > kMaxRoutedMailBodyBytes) return {};
    auto locator = std::string(kRoutedMailBodyPrefix) + std::string(store_id) + '/' + std::string(key);
    RoutedMailBodyLocator parsed;
    if (!parse_routed_mail_body_locator(locator, parsed)) return {};
    return locator;
}

} // namespace mail_system::storage
