#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace mail_system::storage {

struct SplitMailPart {
    std::size_t offset;
    std::size_t length;
    std::string sha256;
};

struct SplitMailLayout {
    std::size_t raw_size;
    std::string raw_sha256;
    std::vector<SplitMailPart> parts;
};

// Ordered ranges of original Base64 wire bytes, not decoded attachment data.
// Only unambiguous flat CRLF multipart mail is split (up to 64 MiB and 128
// leaves). No ranges means the complete message is stored in an explicit raw root.
SplitMailLayout plan_split_mail(std::string_view raw);

// Returns an empty string if layout does not describe raw. No object keys are
// serialized; attachments are identified by their index in layout.parts.
std::string encode_split_mail_root(std::string_view raw, const SplitMailLayout& layout);

// On success, skeleton views the supplied object. A split root's complete
// payload is verified by restore_split_mail after supplying the parts.
// On false, the output arguments remain unchanged.
bool decode_split_mail_root(std::string_view object, SplitMailLayout& layout, std::string_view& skeleton);
bool restore_split_mail(const SplitMailLayout& layout, std::string_view skeleton,
                        const std::vector<std::string>& attachments, std::string& out);

} // namespace mail_system::storage
