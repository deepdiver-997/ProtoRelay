#include "mail_system/back/storage/split_mail_format.h"

#include "mail_system/back/common/mime_parameters.h"

#include <openssl/sha.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <set>
#include <utility>

namespace mail_system::storage {
namespace {

// Version 1: magic, version byte, variant byte, raw size (u64), part count
// (u16), raw SHA-256, skeleton SHA-256, then count records of offset (u64),
// length (u64), SHA-256. Integers are big endian and digests are lowercase hex.
// The remaining bytes are the skeleton (the full original in the raw variant).
constexpr std::string_view kMagic = "PRSMROOT";
constexpr char kVersion = 1;
constexpr char kRaw = 0;
constexpr char kSplit = 1;
constexpr std::size_t kSizeWidth = 8;
constexpr std::size_t kCountWidth = 2;
constexpr std::size_t kDigestWidth = SHA256_DIGEST_LENGTH * 2;
constexpr std::size_t kSkeletonDigestOffset = kMagic.size() + 2 + kSizeWidth + kCountWidth + kDigestWidth;
constexpr std::size_t kRootHeaderSize = kSkeletonDigestOffset + kDigestWidth;
constexpr std::size_t kPartRecordSize = 2 * kSizeWidth + kDigestWidth;
constexpr std::size_t kMaxSplitSize = 64 * 1024 * 1024;
constexpr std::size_t kMaxParts = 128;
constexpr std::size_t kMaxHeaderSize = 64 * 1024;
constexpr std::size_t kMaxHeaderLine = 998;
constexpr std::size_t kMaxMimeParameters = 64;
static_assert(std::numeric_limits<std::size_t>::digits <= 64);

std::string sha256_hex(std::string_view data) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    if (!SHA256(reinterpret_cast<const unsigned char*>(data.empty() ? "" : data.data()),
                data.size(), digest))
        return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(kDigestWidth);
    for (const auto c : digest) {
        result.push_back(hex[c >> 4]);
        result.push_back(hex[c & 15]);
    }
    return result;
}

bool valid_digest(std::string_view digest) {
    return digest.size() == kDigestWidth && std::all_of(digest.begin(), digest.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

bool valid_layout(const SplitMailLayout& layout, std::size_t& skeleton_size) {
    if (!valid_digest(layout.raw_sha256) || layout.parts.size() > kMaxParts ||
        (!layout.parts.empty() && layout.raw_size > kMaxSplitSize))
        return false;
    std::size_t end = 0;
    skeleton_size = layout.raw_size;
    for (const auto& part : layout.parts) {
        if (!valid_digest(part.sha256) || part.offset < end || part.offset > layout.raw_size ||
            part.length == 0 || part.length > layout.raw_size - part.offset)
            return false;
        end = part.offset + part.length;
        skeleton_size -= part.length;
    }
    return true;
}

void write_size(std::string& out, std::size_t value, std::size_t width) {
    const auto wide = static_cast<std::uint64_t>(value);
    while (width > 0) {
        --width;
        out.push_back(static_cast<char>((wide >> (8 * width)) & 0xff));
    }
}

// Callers first check that the fixed-width fields exist.
bool read_size(std::string_view& data, std::size_t width, std::size_t& value) {
    std::uint64_t wide = 0;
    for (std::size_t i = 0; i < width; ++i)
        wide = (wide << 8) | static_cast<unsigned char>(data[i]);
    data.remove_prefix(width);
    if (wide > std::numeric_limits<std::size_t>::max()) return false;
    value = static_cast<std::size_t>(wide);
    return true;
}

bool wsp(char c) { return c == ' ' || c == '\t'; }

void skip_wsp(std::string_view& value) {
    while (!value.empty() && wsp(value.front())) value.remove_prefix(1);
}

bool token_char(unsigned char c) {
    return c > 32 && c < 127 && std::string_view("()<>@,;:\\\"/[]?=").find(c) == std::string_view::npos;
}

std::string_view take_token(std::string_view& value) {
    const auto n = static_cast<std::size_t>(std::find_if_not(value.begin(), value.end(), token_char) -
                                            value.begin());
    auto token = value.substr(0, n);
    value.remove_prefix(n);
    return token;
}

// Validate the grammar (including duplicates/unterminated quotes) before
// asking the shared MIME helper for a parameter. No comments or extended
// boundary spellings are recognized by the splitter.
bool parse_mime_value(std::string_view value, bool media_type, std::string& primary,
                      std::string& subtype, bool& has_boundary) {
    skip_wsp(value);
    const auto first = take_token(value);
    if (first.empty()) return false;
    primary = mime_params_detail::lower(std::string(first));
    if (media_type) {
        if (value.empty() || value.front() != '/') return false;
        value.remove_prefix(1);
        const auto second = take_token(value);
        if (second.empty()) return false;
        subtype = mime_params_detail::lower(std::string(second));
    }

    std::set<std::string> names;
    skip_wsp(value);
    while (!value.empty()) {
        if (value.front() != ';' || names.size() == kMaxMimeParameters) return false;
        value.remove_prefix(1);
        skip_wsp(value);
        const auto token = take_token(value);
        if (token.empty()) return false;
        auto name = mime_params_detail::lower(std::string(token));
        if (media_type && name.compare(0, 9, "boundary*") == 0) return false;
        if (media_type && name == "boundary") has_boundary = true;
        if (!names.insert(std::move(name)).second) return false;
        skip_wsp(value);
        if (value.empty() || value.front() != '=') return false;
        value.remove_prefix(1);
        skip_wsp(value);
        if (!value.empty() && value.front() == '"') {
            value.remove_prefix(1);
            while (!value.empty() && value.front() != '"') {
                if (value.front() == '\\') {
                    value.remove_prefix(1);
                    if (value.empty()) return false;
                }
                value.remove_prefix(1);
            }
            if (value.empty()) return false;
            value.remove_prefix(1);
        } else if (take_token(value).empty()) {
            return false;
        }
        skip_wsp(value);
    }
    return true;
}

struct MimeHeaders {
    std::string type;
    std::string disposition;
    std::string encoding;
    std::size_t body = 0;
};

// Read wire lines without allowing lone CR/LF. An unterminated final line is
// meaningful for a closing delimiter or epilogue, never for MIME headers.
bool read_line(std::string_view raw, std::size_t& pos, std::string_view& line, bool& terminated) {
    const auto special = raw.find_first_of("\r\n", pos);
    terminated = special != std::string_view::npos;
    if (!terminated) {
        line = raw.substr(pos);
        pos = raw.size();
        return true;
    }
    if (raw[special] != '\r' || special + 1 == raw.size() || raw[special + 1] != '\n') return false;
    line = raw.substr(pos, special - pos);
    pos = special + 2;
    return true;
}

bool read_mime_headers(std::string_view section, MimeHeaders& headers) {
    // Bound both the scan and copied/unfolded field values even if there is no header terminator.
    const auto raw = section.substr(0, kMaxHeaderSize);
    std::string* current = nullptr;
    bool has_field = false;
    bool has_type = false, has_disposition = false, has_encoding = false;
    for (std::size_t pos = 0; pos < raw.size();) {
        std::string_view line;
        bool terminated;
        if (!read_line(raw, pos, line, terminated) || !terminated || line.size() > kMaxHeaderLine)
            return false;
        if (line.empty()) {
            headers.body = pos;
            return (!has_type || !headers.type.empty()) &&
                   (!has_disposition || !headers.disposition.empty()) &&
                   (!has_encoding || !headers.encoding.empty());
        }
        if (std::any_of(line.begin(), line.end(), [](unsigned char c) {
                return (c < 32 && c != '\t') || c == 127;
            }))
            return false;
        if (wsp(line.front())) {
            if (!has_field) return false;
            if (current) current->append(line);
            continue;
        }
        const auto colon = line.find(':');
        if (colon == 0 || colon == line.npos ||
            std::any_of(line.begin(), line.begin() + colon, [](unsigned char c) { return c <= 32 || c >= 127; }))
            return false;
        has_field = true;
        current = nullptr;
        bool* seen = nullptr;
        const auto name = mime_params_detail::lower(std::string(line.substr(0, colon)));
        if (name == "content-type") { current = &headers.type; seen = &has_type; }
        if (name == "content-disposition") { current = &headers.disposition; seen = &has_disposition; }
        if (name == "content-transfer-encoding") { current = &headers.encoding; seen = &has_encoding; }
        if (seen) {
            if (*seen) return false;
            *seen = true;
            *current = line.substr(colon + 1);
        }
    }
    return false;
}

struct MimeFields {
    std::string type;
    std::string subtype;
    std::string disposition;
    std::string encoding;
    bool has_boundary = false;
};

bool parse_mime_fields(const MimeHeaders& headers, MimeFields& fields) {
    // A syntactically present but empty field is indistinguishable from an
    // absent one only if no value bytes follow the colon; headers flag that
    // case before reaching this function.
    std::string unused_subtype;
    bool unused_boundary = false;
    if (!headers.type.empty() &&
        !parse_mime_value(headers.type, true, fields.type, fields.subtype, fields.has_boundary))
        return false;
    if (!headers.disposition.empty() &&
        !parse_mime_value(headers.disposition, false, fields.disposition, unused_subtype, unused_boundary))
        return false;
    if (!headers.encoding.empty()) {
        const auto trimmed = mime_params_detail::trim(headers.encoding);
        std::string_view rest(trimmed);
        const auto token = take_token(rest);
        if (token.empty() || !rest.empty()) return false;
        fields.encoding = mime_params_detail::lower(std::string(token));
    }
    return true;
}

bool valid_boundary(std::string_view boundary) {
    return !boundary.empty() && boundary.size() <= 70 && boundary.back() != ' ' &&
           std::all_of(boundary.begin(), boundary.end(), [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                      std::string_view("'()+_,-./:=? ").find(c) != std::string_view::npos;
           });
}

bool valid_base64(std::string_view body) {
    std::size_t symbols = 0, padding = 0, column = 0;
    for (std::size_t i = 0; i < body.size(); ++i) {
        const auto c = body[i];
        if (c == '\r') {
            if (++i == body.size() || body[i] != '\n') return false;
            column = 0;
            continue;
        }
        if (++column > 76) return false;
        if (c == '=') {
            if (++padding > 2) return false;
        } else {
            if (padding || !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                             (c >= '0' && c <= '9') || c == '+' || c == '/'))
                return false;
            ++symbols;
        }
    }
    return symbols >= 2 && (symbols + padding) % 4 == 0;
}

bool add_leaf(std::string_view raw, std::size_t start, std::size_t delimiter,
              std::vector<SplitMailPart>& parts) {
    MimeHeaders headers;
    MimeFields fields;
    if (!read_mime_headers(raw.substr(start, delimiter - start), headers) ||
        !parse_mime_fields(headers, fields) || fields.type == "multipart" || fields.type == "message")
        return false;
    if (fields.disposition != "attachment" || fields.encoding != "base64") return true;

    // The CRLF immediately preceding a delimiter belongs to the delimiter.
    // Do not move it into the attachment, nor any part headers.
    const auto body_start = start + headers.body;
    const auto body_end = delimiter - 2;
    if (body_start >= body_end) return false;
    const auto body = raw.substr(body_start, body_end - body_start);
    if (!valid_base64(body)) return false;
    auto digest = sha256_hex(body);
    if (digest.empty()) return false;
    parts.push_back({body_start, body.size(), std::move(digest)});
    return true;
}

bool find_parts(std::string_view raw, std::vector<SplitMailPart>& parts) {
    if (raw.size() > kMaxSplitSize) return false;
    MimeHeaders headers;
    MimeFields fields;
    if (!read_mime_headers(raw, headers) || !parse_mime_fields(headers, fields) ||
        fields.type != "multipart" || fields.subtype == "digest" || !fields.has_boundary ||
        (!fields.encoding.empty() && fields.encoding != "7bit" && fields.encoding != "8bit" &&
         fields.encoding != "binary"))
        return false;
    const auto boundary = mime_parameter(headers.type, "boundary");
    if (!valid_boundary(boundary)) return false;
    const std::string marker = "--" + boundary;

    auto start = std::string_view::npos;
    bool closed = false;
    std::size_t leaves = 0;
    for (auto pos = headers.body; pos < raw.size();) {
        const auto line_start = pos;
        std::string_view line;
        bool terminated;
        if (!read_line(raw, pos, line, terminated)) return false;
        if (closed || line.compare(0, marker.size(), marker) != 0) continue;
        line.remove_prefix(marker.size());
        const bool closing = line.compare(0, 2, "--") == 0;
        if (closing) line.remove_prefix(2);
        skip_wsp(line);
        if (!line.empty() || (!closing && !terminated)) return false;
        if (start != std::string_view::npos) {
            if (leaves == kMaxParts || !add_leaf(raw, start, line_start, parts)) return false;
            ++leaves;
        } else if (closing) {
            return false;
        }
        if (closing) closed = true;
        else start = pos;
    }
    return closed;
}

} // namespace

SplitMailLayout plan_split_mail(std::string_view raw) {
    SplitMailLayout layout{raw.size(), sha256_hex(raw), {}};
    if (!layout.raw_sha256.empty() && !find_parts(raw, layout.parts)) layout.parts.clear();
    return layout;
}

std::string encode_split_mail_root(std::string_view raw, const SplitMailLayout& layout) {
    std::size_t skeleton_size;
    if (raw.size() != layout.raw_size || !valid_layout(layout, skeleton_size) ||
        sha256_hex(raw) != layout.raw_sha256)
        return {};
    for (const auto& part : layout.parts) {
        if (sha256_hex(raw.substr(part.offset, part.length)) != part.sha256) return {};
    }

    std::string root(kMagic);
    const auto header_size = kRootHeaderSize + layout.parts.size() * kPartRecordSize;
    if (skeleton_size > root.max_size() - header_size) return {};
    root.reserve(header_size + skeleton_size);
    root.push_back(kVersion);
    root.push_back(layout.parts.empty() ? kRaw : kSplit);
    write_size(root, layout.raw_size, kSizeWidth);
    write_size(root, layout.parts.size(), kCountWidth);
    root += layout.raw_sha256;
    root += layout.raw_sha256; // Also the skeleton digest in the raw variant.
    for (const auto& part : layout.parts) {
        write_size(root, part.offset, kSizeWidth);
        write_size(root, part.length, kSizeWidth);
        root += part.sha256;
    }
    std::size_t cursor = 0;
    for (const auto& part : layout.parts) {
        root.append(raw.substr(cursor, part.offset - cursor));
        cursor = part.offset + part.length;
    }
    root.append(raw.substr(cursor));
    if (!layout.parts.empty()) {
        const auto digest = sha256_hex(std::string_view(root).substr(header_size));
        if (digest.empty()) return {};
        root.replace(kSkeletonDigestOffset, kDigestWidth, digest);
    }
    return root;
}

bool decode_split_mail_root(std::string_view object, SplitMailLayout& layout, std::string_view& skeleton) {
    if (object.size() < kRootHeaderSize || object.substr(0, kMagic.size()) != kMagic ||
        object[kMagic.size()] != kVersion)
        return false;
    const char variant = object[kMagic.size() + 1];
    if (variant != kRaw && variant != kSplit) return false;
    auto fields = object.substr(kMagic.size() + 2);
    SplitMailLayout decoded{};
    std::size_t count;
    if (!read_size(fields, kSizeWidth, decoded.raw_size) || !read_size(fields, kCountWidth, count) ||
        count > kMaxParts || (variant == kRaw) != (count == 0))
        return false;
    decoded.raw_sha256 = fields.substr(0, kDigestWidth);
    const auto skeleton_digest = fields.substr(kDigestWidth, kDigestWidth);
    fields.remove_prefix(2 * kDigestWidth);
    if (count > fields.size() / kPartRecordSize) return false;
    decoded.parts.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        SplitMailPart part{};
        if (!read_size(fields, kSizeWidth, part.offset) || !read_size(fields, kSizeWidth, part.length))
            return false;
        part.sha256 = fields.substr(0, kDigestWidth);
        fields.remove_prefix(kDigestWidth);
        decoded.parts.push_back(std::move(part));
    }
    std::size_t skeleton_size;
    if (!valid_layout(decoded, skeleton_size) || fields.size() != skeleton_size ||
        !valid_digest(skeleton_digest) || (count == 0 && skeleton_digest != decoded.raw_sha256) ||
        sha256_hex(fields) != skeleton_digest)
        return false;
    layout = std::move(decoded);
    skeleton = fields;
    return true;
}

bool restore_split_mail(const SplitMailLayout& layout, std::string_view skeleton,
                        const std::vector<std::string>& attachments, std::string& out) {
    std::size_t skeleton_size;
    if (!valid_layout(layout, skeleton_size) || skeleton.size() != skeleton_size ||
        attachments.size() != layout.parts.size())
        return false;
    if (layout.parts.empty()) {
        if (sha256_hex(skeleton) != layout.raw_sha256) return false;
        out = std::string(skeleton);
        return true;
    }
    for (std::size_t i = 0; i < attachments.size(); ++i) {
        const auto& part = layout.parts[i];
        if (attachments[i].size() != part.length || sha256_hex(attachments[i]) != part.sha256)
            return false;
    }

    std::string restored;
    restored.reserve(layout.raw_size);
    std::size_t cursor = 0, skeleton_cursor = 0;
    for (std::size_t i = 0; i < layout.parts.size(); ++i) {
        const auto& part = layout.parts[i];
        const auto gap = part.offset - cursor;
        restored.append(skeleton.substr(skeleton_cursor, gap));
        restored += attachments[i];
        skeleton_cursor += gap;
        cursor = part.offset + part.length;
    }
    restored.append(skeleton.substr(skeleton_cursor));
    if (sha256_hex(restored) != layout.raw_sha256) return false;
    out = std::move(restored);
    return true;
}

} // namespace mail_system::storage
