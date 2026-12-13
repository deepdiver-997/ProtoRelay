#pragma once

#include "mail_system/back/storage/mail_body_key.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <system_error>
#include <sys/types.h>

namespace mail_system::storage::local_segment_locator {

inline constexpr std::uint64_t kHeaderBytes = 32;
inline constexpr std::uint64_t kMaxRecordBytes = 256ULL * 1024 * 1024; // format limit, independent of writer settings
inline constexpr std::uint64_t kMaxOffset = std::numeric_limits<off_t>::max();
inline constexpr std::size_t kNonceChars = 32;
inline constexpr std::size_t kMaxUintChars = 20;
inline constexpr std::size_t kMaxFinalKeyBytes = kLocalSegmentKeyPrefix.size() + kNonceChars + 3 * (1 + kMaxUintChars);

static inline bool valid_nonce(std::string_view token) {
    return token.size() == kNonceChars && std::all_of(token.begin(), token.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

static inline bool uint_token(std::string_view token, std::uint64_t& value) {
    if (token.empty() || token.size() > kMaxUintChars || (token.size() > 1 && token[0] == '0')) return false;
    auto result = std::from_chars(token.data(), token.data() + token.size(), value);
    return result.ec == std::errc{} && result.ptr == token.data() + token.size();
}

static inline std::string_view take_token(std::string_view& tail) {
    const auto slash = tail.find('/');
    if (slash == std::string_view::npos) return {};
    const auto token = tail.substr(0, slash);
    tail.remove_prefix(slash + 1);
    return token;
}

struct Locator {
    std::string_view segment_id;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    std::uint64_t mail_id = 0;
};

// Parse only the final v1 locator (segment/offset/length/mail_id), without I/O.
// On success, segment_id views the input key.
static inline bool parse_final(std::string_view key, Locator& loc) {
    if (!is_local_segment_key(key) || key.size() > kMaxFinalKeyBytes) return false;
    key.remove_prefix(kLocalSegmentKeyPrefix.size());
    loc.segment_id = take_token(key);
    return valid_nonce(loc.segment_id) && uint_token(take_token(key), loc.offset) &&
        uint_token(take_token(key), loc.length) && uint_token(key, loc.mail_id) &&
        loc.length <= kMaxRecordBytes && loc.offset <= kMaxOffset - kHeaderBytes - loc.length;
}

} // namespace mail_system::storage::local_segment_locator
