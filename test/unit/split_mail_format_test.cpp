#undef NDEBUG
#include "mail_system/back/storage/split_mail_format.h"

#include <algorithm>
#include <cassert>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
namespace storage = mail_system::storage;

constexpr std::string_view kFirst = "QUJD\r\nREVG";
constexpr std::string_view kSecond = "R0hJ\r\nSktM";
const std::string kHeaders =
    "From: alice@example.test\r\n"
    "Subject: Wire bytes\r\n"
    "Content-Type: Multipart/Mixed;\r\n"
    "\tboundary=\"MiX\\+_7\"\r\n"
    "\r\n";
const std::string kMail = kHeaders +
    "Preamble contains --MiX+_7 later on its line.\r\n"
    "--MiX+_7 \t\r\n"
    "Content-Type: text/plain\r\n"
    "\r\n"
    "Mail body.\r\n"
    "--MiX+_7\r\n"
    "Content-Type: application/octet-stream; name=\"shared.txt\"\r\n"
    "Content-Disposition:\r\n"
    "\tAtTaChMeNt; filename=\"shared.txt\"\r\n"
    "Content-Transfer-Encoding: BaSe64\t\r\n"
    "\r\n"
    "QUJD\r\nREVG\r\n"
    "--MiX+_7\r\n"
    "Content-Type: application/octet-stream; name=\"ignored.txt\"\r\n"
    "Content-Disposition: inline\r\n"
    "Content-Transfer-Encoding: base64\r\n"
    "\r\n"
    "TElO\r\n"
    "--MiX+_7\r\n"
    "Content-Type: application/octet-stream\r\n"
    "Content-Disposition: attachment; filename*=UTF-8''shared.txt\r\n"
    "Content-Transfer-Encoding: base64\r\n"
    "\r\n"
    "R0hJ\r\nSktM\r\n"
    "--MiX+_7--\t\r\n"
    "Epilogue without newline.";

std::string replacing(std::string value, std::string_view before, std::string_view after) {
    const auto pos = value.find(before);
    assert(pos != std::string::npos);
    value.replace(pos, before.size(), after);
    return value;
}

std::vector<std::string> extract(std::string_view raw, const storage::SplitMailLayout& layout) {
    std::vector<std::string> attachments;
    for (const auto& part : layout.parts) attachments.emplace_back(raw.substr(part.offset, part.length));
    return attachments;
}

void round_trip_split() {
    const auto layout = storage::plan_split_mail(kMail);
    assert(layout.raw_size == kMail.size());
    assert(layout.raw_sha256.size() == 64);
    assert(layout.parts.size() == 2);
    assert(layout.parts[0].offset == kMail.find(kFirst) && layout.parts[0].length == kFirst.size());
    assert(layout.parts[1].offset == kMail.find(kSecond) && layout.parts[1].length == kSecond.size());
    assert(layout.parts[0].sha256 != layout.parts[1].sha256);

    const auto root = storage::encode_split_mail_root(kMail, layout);
    assert(!root.empty() && root != kMail);
    assert(root == storage::encode_split_mail_root(kMail, layout));
    storage::SplitMailLayout decoded{};
    std::string_view skeleton;
    assert(storage::decode_split_mail_root(root, decoded, skeleton));
    assert(skeleton == replacing(replacing(kMail, kFirst, ""), kSecond, ""));
    assert(skeleton.data() == root.data() + root.size() - skeleton.size());
    assert(decoded.raw_size == layout.raw_size && decoded.raw_sha256 == layout.raw_sha256);
    assert(decoded.parts.size() == 2);
    for (std::size_t i = 0; i < layout.parts.size(); ++i) {
        assert(decoded.parts[i].offset == layout.parts[i].offset);
        assert(decoded.parts[i].length == layout.parts[i].length);
        assert(decoded.parts[i].sha256 == layout.parts[i].sha256);
    }
    std::string restored;
    assert(storage::restore_split_mail(decoded, skeleton, extract(kMail, layout), restored));
    assert(restored == kMail);

    // MIME closing delimiter may be the last wire bytes with no trailing CRLF.
    const auto last_line = kMail.substr(0, kMail.find("\r\nEpilogue"));
    assert(storage::plan_split_mail(last_line).parts.size() == 2);
    // Matching prefix in the epilogue is not another MIME leaf.
    const auto epilogue = kMail + "\r\n--MiX+_7\r\nnot a third part";
    assert(storage::plan_split_mail(epilogue).parts.size() == 2);
}

void expect_raw(std::string_view raw) {
    const auto layout = storage::plan_split_mail(raw);
    assert(layout.raw_size == raw.size() && layout.parts.empty());
    const auto root = storage::encode_split_mail_root(raw, layout);
    assert(root != raw && !root.empty());
    storage::SplitMailLayout decoded{};
    std::string_view skeleton;
    assert(!storage::decode_split_mail_root(raw, decoded, skeleton));
    assert(storage::decode_split_mail_root(root, decoded, skeleton));
    assert(decoded.parts.empty() && decoded.raw_size == raw.size() && skeleton == raw);
    assert(decoded.raw_sha256 == layout.raw_sha256);
    std::string restored = "sentinel";
    assert(storage::restore_split_mail(decoded, skeleton, {}, restored));
    assert(restored == raw);
}

void raw_fallback_cases() {
    expect_raw({});
    expect_raw("Subject: plain\r\n\r\njust a message\r\n");
    expect_raw(std::string("x\0y\r\nz", 6));
    assert(storage::plan_split_mail("abc").raw_sha256 ==
           "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    expect_raw("Content-Type: application/octet-stream\r\nContent-Disposition: attachment\r\n"
               "Content-Transfer-Encoding: base64\r\n\r\nYQ==");
    expect_raw(replacing(kMail, "Mail body.\r\n", "Mail body.\n"));
    expect_raw(replacing(kMail, "Mail body.\r\n", "Mail\rbody.\r\n"));
    expect_raw(replacing(kMail, "--MiX+_7--", "--MiX+_7X"));
    expect_raw(replacing(kMail, "Mail body.\r\n", "Mail body.\r\n--MiX+_7-collision\r\n"));
    expect_raw(replacing(kMail, "\tboundary=\"MiX\\+_7\"", "\tboundary=\"MiX+_7\"; Boundary=other"));
    expect_raw(replacing(kMail, "\tboundary=\"MiX\\+_7\"", "\tboundary=\"MiX+_7"));
    expect_raw(replacing(kMail, "\tboundary=\"MiX\\+_7\"", "\tboundary*=UTF-8''MiX%2B_7"));
    expect_raw(replacing(kMail, "Content-Type: Multipart/Mixed;", "Content-Type: multipart/digest;"));
    expect_raw(replacing(kMail, "Content-Type: text/plain", "Content-Type: multipart/alternative; boundary=inner"));
    expect_raw(replacing(kMail, "Content-Type: text/plain", "Content-Type: message/rfc822"));
    expect_raw(replacing(kMail, "Content-Type: text/plain", "Content-Type:"));
    expect_raw(replacing(kMail, "Content-Type: text/plain", "Content-Type: text/plain\r\nContent-Type: text/html"));
    expect_raw(replacing(kMail, "Content-Disposition:\r\n", "Content-Disposition: inline\r\nContent-Disposition:\r\n"));
    expect_raw(replacing(kMail, "Content-Transfer-Encoding: base64\r\n\r\nR0hJ",
                         "Content-Transfer-Encoding: base64\r\nContent-Transfer-Encoding: 7bit\r\n\r\nR0hJ"));
    expect_raw(replacing(kMail, kSecond, "Q?JD"));
    expect_raw(replacing(kMail, kSecond, "QQ=J"));
    expect_raw(replacing(kMail, kSecond, "QQ="));
    expect_raw(replacing(kMail, kSecond, ""));
    expect_raw(replacing(kMail, kSecond, std::string(80, 'A')));
    expect_raw(kMail.substr(0, kMail.find("--MiX+_7--")));
    expect_raw(replacing(kMail, "Subject: Wire bytes", std::string(1000, 'X') + ": too long"));

    const auto inline_only = replacing(replacing(kMail, "AtTaChMeNt;", "inline;"), "attachment;", "inline;");
    expect_raw(inline_only);
    const auto no_encoding = replacing(replacing(kMail, "BaSe64", "binary"),
                                        "base64\r\n\r\nR0hJ", "7bit\r\n\r\nR0hJ");
    expect_raw(no_encoding);

    std::string too_many = kHeaders;
    for (int i = 0; i < 129; ++i)
        too_many += "--MiX+_7\r\nContent-Disposition: attachment\r\n"
                    "Content-Transfer-Encoding: base64\r\n\r\nYQ==\r\n";
    too_many += "--MiX+_7--\r\n";
    expect_raw(too_many);
}

void malformed_manifest_is_not_raw() {
    // Version 1 layout constants, exercised independently of the decoder.
    constexpr std::size_t version = 8, variant = 9, raw_size = 10, count = 18;
    constexpr std::size_t raw_digest = 20, skeleton_digest = 84, first_record = 148;
    constexpr std::size_t record_size = 80, offset = 0, length = 8, part_digest = 16;
    const auto layout = storage::plan_split_mail(kMail);
    const auto root = storage::encode_split_mail_root(kMail, layout);
    const auto raw_root = storage::encode_split_mail_root("body", storage::plan_split_mail("body"));
    const auto rejected = [](std::string_view object) {
        storage::SplitMailLayout decoded{432, "unchanged", {}};
        std::string_view skeleton = "unchanged";
        assert(!storage::decode_split_mail_root(object, decoded, skeleton));
        assert(decoded.raw_size == 432 && decoded.raw_sha256 == "unchanged" && skeleton == "unchanged");
    };
    const auto changed = [&](std::size_t pos, char value) {
        auto corrupt = root;
        corrupt[pos] = value;
        rejected(corrupt);
    };
    changed(0, 'X');
    changed(version, 2);
    changed(variant, 2);
    changed(variant, 0);
    changed(raw_size, '\x7f');
    changed(count, '\x7f');
    changed(count + 1, 0);
    changed(raw_digest, 'x');
    changed(skeleton_digest, 'x');
    changed(first_record + offset, '\x7f');
    changed(first_record + length, '\x7f');
    changed(first_record + length + 7, 0);
    changed(first_record + part_digest, 'x');
    changed(root.size() - 1, 'X');
    rejected(root + 'X');
    for (const auto size : {version, count, first_record, first_record + record_size, root.size() - 1})
        rejected(std::string_view(root).substr(0, size));
    auto overlap = root;
    overlap.replace(first_record + record_size + offset, 8, root, first_record + offset, 8);
    rejected(overlap);
    auto corrupt_raw = raw_root;
    corrupt_raw.back() = 'X';
    rejected(corrupt_raw);
    corrupt_raw = raw_root;
    corrupt_raw[variant] = 1;
    rejected(corrupt_raw);
}

void invalid_layout_and_payload() {
    const auto layout = storage::plan_split_mail(kMail);
    const auto root = storage::encode_split_mail_root(kMail, layout);
    storage::SplitMailLayout decoded{};
    std::string_view skeleton;
    assert(storage::decode_split_mail_root(root, decoded, skeleton));
    auto parts = extract(kMail, layout);
    std::string out = "unchanged";
    assert(!storage::restore_split_mail(decoded, skeleton, {}, out));
    assert(!storage::restore_split_mail(decoded, skeleton.substr(1), parts, out));
    auto different_skeleton = std::string(skeleton);
    different_skeleton[0] = 'X';
    assert(!storage::restore_split_mail(decoded, different_skeleton, parts, out));
    auto wrong_parts = parts;
    wrong_parts[0].pop_back();
    assert(!storage::restore_split_mail(decoded, skeleton, wrong_parts, out));
    wrong_parts = parts;
    wrong_parts[0][0] = 'X';
    assert(!storage::restore_split_mail(decoded, skeleton, wrong_parts, out));
    wrong_parts = parts;
    std::swap(wrong_parts[0], wrong_parts[1]);
    assert(!storage::restore_split_mail(decoded, skeleton, wrong_parts, out));

    const auto rejects = [&](const storage::SplitMailLayout& invalid) {
        assert(storage::encode_split_mail_root(kMail, invalid).empty());
        assert(!storage::restore_split_mail(invalid, skeleton, parts, out));
    };
    auto invalid = layout;
    invalid.parts[0].sha256[0] = invalid.parts[0].sha256[0] == '0' ? '1' : '0';
    rejects(invalid);
    invalid = layout;
    invalid.raw_sha256[0] = invalid.raw_sha256[0] == '0' ? '1' : '0';
    rejects(invalid);
    invalid = layout;
    invalid.parts[0].length = std::numeric_limits<std::size_t>::max();
    rejects(invalid);
    invalid = layout;
    invalid.parts[1].offset = invalid.parts[0].offset;
    rejects(invalid);
    invalid = layout;
    std::reverse(invalid.parts.begin(), invalid.parts.end());
    rejects(invalid);
    assert(out == "unchanged");
}

} // namespace

int main() {
    round_trip_split();
    raw_fallback_cases();
    malformed_manifest_is_not_raw();
    invalid_layout_and_payload();
    std::cout << "Split mail storage format tests passed\n";
}
