#pragma once

#include <string_view>

namespace mail_system::storage {

// A configured provider may exist yet not implement this experimental layout.
class ILocalSegmentReader {
public:
    virtual ~ILocalSegmentReader() = default;
};

inline constexpr std::string_view kSplitMailKeyPrefix = "mail-split-v1/";
inline constexpr std::string_view kLocalSegmentKeyPrefix = "local-segment-v1/";
inline constexpr std::string_view kLocalSegmentPendingPrefix = "local-segment-v1/pending/";
inline constexpr std::string_view kRoutedMailBodyNamespace = "mail-store-v";
inline constexpr std::string_view kRoutedMailBodyPrefix = "mail-store-v1/";

inline bool is_routed_mail_body_key(std::string_view key) noexcept {
    return key.substr(0, kRoutedMailBodyNamespace.size()) == kRoutedMailBodyNamespace;
}

inline bool is_split_mail_key(std::string_view key) noexcept {
    return key.substr(0, kSplitMailKeyPrefix.size()) == kSplitMailKeyPrefix;
}
inline bool is_local_segment_key(std::string_view key) noexcept {
    return key.substr(0, kLocalSegmentKeyPrefix.size()) == kLocalSegmentKeyPrefix;
}
inline bool is_pending_local_segment_key(std::string_view key) noexcept {
    return key.substr(0, kLocalSegmentPendingPrefix.size()) == kLocalSegmentPendingPrefix;
}

// Versioned mail layouts must be read via a compatible provider and published
// by a confirmed DB transaction. This also recognizes keys in builds without
// the corresponding provider, preventing legacy filesystem fallbacks.
inline bool is_versioned_mail_body_key(std::string_view key) noexcept {
    return is_split_mail_key(key) || is_local_segment_key(key) || is_routed_mail_body_key(key);
}

} // namespace mail_system::storage
