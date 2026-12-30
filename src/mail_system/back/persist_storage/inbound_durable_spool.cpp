#include "mail_system/back/persist_storage/inbound_durable_spool.h"

#include "mail_system/back/common/logger.h"
#include "mail_system/back/storage/mail_body_key.h"

#include <openssl/sha.h>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>

namespace mail_system::persist_storage {
namespace {

using namespace std::chrono_literals;
using repository::InboundSpoolDisposition;
using repository::InboundSpoolPublication;
using repository::InboundSpoolTarget;
using repository::PersistenceRequest;
using repository::PersistenceResult;

constexpr char kProvisionedId[] = ".protorelay-inbound-spool-id";
constexpr char kMarker[] = "inbound-spool.identity";
constexpr char kMarkerTemp[] = "inbound-spool.identity.tmp";
constexpr char kPublishLock[] = ".publish.lock";
constexpr char kPublishState[] = "publish.state";
constexpr std::string_view kMarkerMagic = "PRINID01";
constexpr std::string_view kLocalRecordMagic = "PRINMD01";
constexpr std::string_view kEnvelopeRecordMagic = "PRINMD02";
constexpr uint32_t kLocalVersion = 1;
constexpr uint32_t kEnvelopeVersion = 2;
// Fixed wire values, independent of the public enum's representation.
constexpr uint32_t kRelayPublication = 1;
constexpr uint32_t kSubmissionPublication = 2;
constexpr uint32_t kLocalRecipient = 1;
constexpr uint32_t kRelayRecipient = 2;
constexpr auto kMaxAttempts = static_cast<uint64_t>(std::numeric_limits<int32_t>::max());
constexpr std::size_t kMaxNamespace = 1024;
constexpr std::size_t kMaxDomain = 255;
constexpr std::size_t kMaxLocator = 16 * 1024;
// Journal and repository admission limits in bytes, not SQL column widths.
// For unmodified VARCHAR values these caps are at most the column's character
// count; the repository clips Subject, filename and MIME type at their own
// character limits after journal admission.
constexpr std::size_t kMaxAddress = 255;
constexpr std::size_t kMaxMessageId = 255;
constexpr std::size_t kMaxBodyPath = 512;
constexpr std::size_t kMaxHeader = 256 * 1024;
constexpr std::size_t kMaxSubject = 16 * 1024;
constexpr std::size_t kMaxAttachmentField = 1024;
constexpr std::size_t kMaxAttachmentPath = 255;
constexpr std::size_t kMaxRecipients = 256;
constexpr std::size_t kMaxAttachments = 1024;
constexpr std::size_t kMaxMetadata = 1024 * 1024;
// DurablePublishQueue v1 envelope bytes, in addition to its three strings.
constexpr std::size_t kJournalHeaderBytes = 44;
constexpr std::size_t kReadBudget = kJournalHeaderBytes + kMaxNamespace + kMaxLocator + kMaxMetadata;
constexpr std::size_t kStagedLimit = 128;
constexpr std::size_t kStagedBytes = 8 * 1024 * 1024;
constexpr auto kInitialBackoff = 50ms;
constexpr auto kMaxBackoff = 5s;
constexpr auto kCallbackDeadline = 30s;
constexpr auto kMaxDbId = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
thread_local const void* spool_worker = nullptr;

[[noreturn]] void invalid_record() {
    throw std::invalid_argument("invalid or oversized inbound spool metadata");
}

[[noreturn]] void marker_error() {
    throw std::runtime_error("inbound spool root identity is missing, invalid, or does not match configuration");
}

[[noreturn]] void io_error(const char* what) {
    throw std::system_error(errno, std::generic_category(), what);
}

class Fd {
public:
    explicit Fd(int fd) : fd_(fd) {}
    ~Fd() { if (fd_ >= 0) ::close(fd_); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int get() const { return fd_; }
    int release() { return std::exchange(fd_, -1); }
private:
    int fd_;
};

struct stat stat_fd(int fd) {
    struct stat info{};
    if (::fstat(fd, &info) != 0) io_error("stat inbound spool file");
    return info;
}

void check_regular(const struct stat& info) {
    if (!S_ISREG(info.st_mode) || info.st_nlink != 1 || info.st_size < 0) marker_error();
}

void sync_fd(int fd) {
    while (::fsync(fd) != 0) {
        if (errno != EINTR) io_error("sync inbound spool identity");
    }
}

// MySQL utf8mb4 accepts UTF-8 scalar values, including supplementary planes.
// Check the entire value, not just the prefix a DB display clip might keep.
bool valid_db_utf8(std::string_view value) {
    while (!value.empty()) {
        const auto lead = static_cast<unsigned char>(value.front());
        value.remove_prefix(1);
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return false; // Stray continuation, overlong lead or out of range.
        const std::size_t tails = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (value.size() < tails) return false;
        const auto second = static_cast<unsigned char>(value.front());
        // Reject overlong sequences, surrogate code points and values above U+10FFFF.
        if ((lead == 0xe0 && second < 0xa0) || (lead == 0xed && second >= 0xa0) ||
            (lead == 0xf0 && second < 0x90) || (lead == 0xf4 && second >= 0x90)) return false;
        for (unsigned char byte : value.substr(0, tails)) {
            if ((byte & 0xc0) != 0x80) return false;
        }
        value.remove_prefix(tails);
    }
    return true;
}

class Encoder {
public:
    void raw(std::string_view data) {
        if (data.size() > kMaxMetadata - bytes.size()) invalid_record();
        bytes.append(data);
    }
    template <class UInt> void number(UInt value) {
        char data[sizeof(UInt)];
        for (std::size_t i = sizeof(UInt); i != 0; --i) {
            data[i - 1] = static_cast<char>(value & 0xffu);
            value >>= 8;
        }
        raw({data, sizeof(UInt)});
    }
    void text(std::string_view value, std::size_t max_bytes) {
        if (value.size() > max_bytes) invalid_record();
        number<uint32_t>(static_cast<uint32_t>(value.size()));
        raw(value);
    }
    void db_text(std::string_view value, std::size_t max_bytes) {
        if (value.size() > max_bytes || !valid_db_utf8(value)) invalid_record();
        text(value, max_bytes);
    }
    std::string bytes;
};

class Decoder {
public:
    explicit Decoder(std::string_view bytes) : rest_(bytes) {
        if (bytes.size() > kMaxMetadata) invalid_record();
    }
    std::string_view raw(std::size_t size) {
        if (size > rest_.size()) invalid_record();
        const auto result = rest_.substr(0, size);
        rest_.remove_prefix(size);
        return result;
    }
    template <class UInt> UInt number() {
        UInt result = 0;
        for (unsigned char byte : raw(sizeof(UInt))) result = (result << 8) | byte;
        return result;
    }
    std::string_view text(std::size_t max) {
        const auto size = number<uint32_t>();
        if (size > max) invalid_record();
        return raw(size);
    }
    std::string_view db_text(std::size_t max, bool validate_utf8) {
        const auto value = text(max);
        if (validate_utf8 && !valid_db_utf8(value)) invalid_record();
        return value;
    }
    bool finished() const { return rest_.empty(); }
private:
    std::string_view rest_;
};

std::string sha256_hex(std::string_view bytes) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    if (!::SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest))
        throw std::runtime_error("could not hash inbound spool record");
    constexpr char hex[] = "0123456789abcdef";
    std::string result(2 * sizeof(digest), '\0');
    for (std::size_t i = 0; i < sizeof(digest); ++i) {
        result[2 * i] = hex[digest[i] >> 4];
        result[2 * i + 1] = hex[digest[i] & 0xf];
    }
    return result;
}

char ascii_lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool is_uuid(std::string_view value) {
    return value.size() == 32 && value.find_first_not_of('0') != std::string_view::npos &&
        std::all_of(value.begin(), value.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

bool nonnull(std::string_view value) { return value.find('\0') == std::string_view::npos; }

struct Identity {
    Identity(std::string uuid, std::string space, std::string domain)
        : uuid(std::move(uuid)), space(std::move(space)), domain(std::move(domain)) {
        std::transform(this->domain.begin(), this->domain.end(), this->domain.begin(), ascii_lower);
        if (!is_uuid(this->uuid) || this->space.empty() || this->space.size() > kMaxNamespace ||
            !nonnull(this->space) || this->domain.empty() || this->domain.size() > kMaxDomain ||
            this->domain.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") != std::string::npos)
            throw std::invalid_argument("invalid inbound spool UUID or namespace");
    }

    void encode(Encoder& bytes) const {
        bytes.text(uuid, 32);
        bytes.text(space, kMaxNamespace);
        bytes.text(domain, kMaxDomain);
    }

    bool matches(Decoder& bytes) const {
        return bytes.text(32) == uuid && bytes.text(kMaxNamespace) == space && bytes.text(kMaxDomain) == domain;
    }

    std::string marker_bytes() const {
        Encoder bytes;
        bytes.raw(kMarkerMagic);
        encode(bytes);
        return std::move(bytes.bytes);
    }

    bool local_address(std::string_view address) const {
        const auto at = address.find('@');
        if (!at || at == std::string_view::npos || !nonnull(address)) return false;
        address.remove_prefix(at + 1);
        return address.size() == domain.size() &&
            std::equal(address.begin(), address.end(), domain.begin(), [](char a, char b) { return ascii_lower(a) == b; });
    }

    std::string uuid, space, domain;
};

void read_marker(int root, const char* name, std::string_view expected, bool allow_newline = false) {
    Fd file(::openat(root, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (file.get() < 0) io_error(allow_newline ? "open .protorelay-inbound-spool-id" : "open inbound spool identity");
    const auto info = stat_fd(file.get());
    check_regular(info);
    const auto size = static_cast<uint64_t>(info.st_size);
    if (size != expected.size() && (!allow_newline || size != expected.size() + 1)) marker_error();
    std::string found(static_cast<std::size_t>(size), '\0');
    std::size_t total = 0;
    while (total < found.size()) {
        const auto got = ::read(file.get(), found.data() + total, found.size() - total);
        if (got < 0) {
            if (errno == EINTR) continue;
            io_error("read inbound spool identity");
        }
        if (got == 0) marker_error();
        total += static_cast<std::size_t>(got);
    }
    if (allow_newline && found.size() == expected.size() + 1 && found.back() == '\n') found.pop_back();
    if (found != expected) marker_error();
}

void require_publish_state(int root) {
    struct stat info{};
    if (::fstatat(root, kPublishState, &info, AT_SYMLINK_NOFOLLOW) != 0)
        io_error("inspect publish.state for initialized inbound spool");
    check_regular(info);
}

void create_marker(int root, std::string_view expected) {
    Fd scan(::openat(root, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (scan.get() < 0) io_error("open inbound spool root for scan");
    auto* dir = ::fdopendir(scan.get());
    if (!dir) io_error("scan inbound spool root");
    scan.release();
    const std::unique_ptr<DIR, decltype(&::closedir)> entries(dir, ::closedir);
    bool abandoned_temp = false;
    for (;;) {
        errno = 0;
        const auto* item = ::readdir(dir);
        if (!item) {
            if (errno) io_error("read inbound spool root");
            break;
        }
        const std::string_view name(item->d_name);
        if (name == "." || name == ".." || name == kPublishLock || name == kProvisionedId) continue;
        if (name != kMarkerTemp) marker_error(); // Never adopt an initialized journal.
        abandoned_temp = true;
    }
    if (abandoned_temp) {
        struct stat info{};
        if (::fstatat(root, kMarkerTemp, &info, AT_SYMLINK_NOFOLLOW) != 0) io_error("inspect inbound spool identity temp");
        check_regular(info);
        if (::unlinkat(root, kMarkerTemp, 0) != 0) io_error("remove incomplete inbound spool identity");
    }
    Fd file(::openat(root, kMarkerTemp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (file.get() < 0) io_error("create inbound spool identity");
    while (!expected.empty()) {
        const auto wrote = ::write(file.get(), expected.data(), expected.size());
        if (wrote < 0) {
            if (errno == EINTR) continue;
            io_error("write inbound spool identity");
        }
        if (!wrote) throw std::runtime_error("no progress writing inbound spool identity");
        expected.remove_prefix(static_cast<std::size_t>(wrote));
    }
    sync_fd(file.get());
    if (::renameat(root, kMarkerTemp, root, kMarker) != 0) io_error("install inbound spool identity");
    sync_fd(root);
}

std::unique_ptr<DurablePublishQueue> open_queue(const std::filesystem::path& path, const Identity& identity,
                                               DurablePublishQueueOptions options, DurablePublishIo io) {
    Fd root(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (root.get() < 0) io_error("open pre-existing inbound spool root");
    // Do not write even the lock file into an unmounted or unprovisioned root.
    read_marker(root.get(), kProvisionedId, identity.uuid, true);
    const auto expected = identity.marker_bytes();
    {
        // Same on-disk lock as DurablePublishQueue. Validate before it can
        // recover (and trim) anything. Never hold both locks at the handoff.
        Fd lock(::openat(root.get(), kPublishLock, O_RDWR | O_CREAT | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW, 0600));
        if (lock.get() < 0) io_error("open inbound spool lock");
        check_regular(stat_fd(lock.get()));
        while (::flock(lock.get(), LOCK_EX | LOCK_NB) != 0) {
            if (errno != EINTR) io_error("lock inbound spool root");
        }
        struct stat info{};
        if (::fstatat(root.get(), kMarker, &info, AT_SYMLINK_NOFOLLOW) == 0) {
            read_marker(root.get(), kMarker, expected);
            // Missing state is never fresh initialization under the same
            // UUID, even if a first startup crashed before creating state.
            require_publish_state(root.get());
            // A prior process could have exited immediately after rename.
            sync_fd(root.get());
        } else if (errno == ENOENT) {
            create_marker(root.get(), expected);
        } else {
            io_error("inspect inbound spool identity");
        }
    }
    auto queue = std::make_unique<DurablePublishQueue>(path, options, std::move(io));
    Fd reopened(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (reopened.get() < 0) io_error("reopen inbound spool root");
    const auto original = stat_fd(root.get()), current = stat_fd(reopened.get());
    if (original.st_dev != current.st_dev || original.st_ino != current.st_ino) marker_error();
    // Revalidate under the queue's lifetime lock.
    read_marker(reopened.get(), kProvisionedId, identity.uuid, true);
    read_marker(reopened.get(), kMarker, expected);
    require_publish_state(reopened.get());
    return queue;
}

bool db_id(uint64_t value) { return value && value <= kMaxDbId; }

bool locator_ok(std::string_view key) {
    return !key.empty() && nonnull(key) && !storage::is_pending_local_segment_key(key);
}

template <class T> T from_number(uint64_t value) {
    if (value > static_cast<uint64_t>(std::numeric_limits<T>::max())) invalid_record();
    return static_cast<T>(value);
}

// 地址的域 ∈ 本域集合（小写）
bool spool_domain_in(const std::vector<std::string>& domains, std::string_view address) {
    const auto at = address.find('@');
    if (!at || at == std::string_view::npos) return false;
    std::string d;
    d.reserve(address.size() - at - 1);
    for (auto it = address.begin() + at + 1; it != address.end(); ++it)
        d.push_back(static_cast<char>(ascii_lower(*it)));
    return std::find(domains.begin(), domains.end(), d) != domains.end();
}

struct RecipientSet {
    void validate_id(uint64_t id) {
        if (!db_id(id) || !recipients.insert(id).second) invalid_record();
    }

    void validate_address(std::string_view address) {
        std::string folded(address);
        std::transform(folded.begin(), folded.end(), folded.begin(), ascii_lower);
        if (!addresses.insert(std::move(folded)).second) invalid_record();
    }

    void validate_pins(const std::vector<std::string>& domains, const InboundSpoolTarget& target) {
        if (!db_id(target.user_id) || !db_id(target.mailbox_id) || !target.uidvalidity ||
            !spool_domain_in(domains, target.address) || !users.insert(target.user_id).second ||
            !mailboxes.insert(target.mailbox_id).second) invalid_record();
    }

    std::set<uint64_t> recipients, users, mailboxes;
    std::set<std::string> addresses;
};

bool valid_attempts(uint64_t value) { return value && value <= kMaxAttempts; }

void validate_relay_recipient(const std::vector<std::string>& domains, std::string_view address) {
    if (!repository::inbound_spool_queueable_recipient(address) || spool_domain_in(domains, address)) invalid_record();
}

void encode_pins(Encoder& out, const InboundSpoolTarget& target) {
    out.number<uint64_t>(target.user_id);
    out.number<uint64_t>(target.mailbox_id);
    out.number<uint32_t>(target.uidvalidity);
}

DurablePublishRecord encode_record(const ::mail& mail, const InboundSpoolEnvelope& envelope,
                                   const Identity& identity,
                                   const std::vector<std::string>& local_domains) {
    const auto& targets = envelope.targets;
    const auto& relays = envelope.relay_recipients;
    const bool legacy_local = envelope.publication == InboundSpoolPublication::local;
    const auto count = mail.to.size();
    if (!db_id(mail.id) || mail.send_time <= 0 || mail.box_id < 0 || mail.status < 0 || mail.save_sent_copy ||
        mail.deduplicated_inbound || !locator_ok(mail.body_path) || !nonnull(mail.from) ||
        !nonnull(mail.source_message_id) || !count || count > kMaxRecipients || mail.ids.size() != count ||
        targets.size() > count || relays.size() != count - targets.size() ||
        mail.attachments.size() > kMaxAttachments) invalid_record();
    Encoder out;
    out.raw(legacy_local ? kLocalRecordMagic : kEnvelopeRecordMagic);
    identity.encode(out);
    if (legacy_local) {
        if (!relays.empty()) invalid_record();
    } else {
        if (!valid_attempts(envelope.max_attempts) || mail.from.find_first_of("\r\n") != std::string::npos) invalid_record();
        switch (envelope.publication) {
        case InboundSpoolPublication::relay:
            if (!targets.empty()) invalid_record();
            out.number<uint32_t>(kRelayPublication);
            break;
        case InboundSpoolPublication::submission:
            out.number<uint32_t>(kSubmissionPublication);
            break;
        default:
            invalid_record();
        }
        out.number<uint32_t>(static_cast<uint32_t>(envelope.max_attempts));
    }
    out.number<uint64_t>(mail.id);
    out.db_text(mail.body_path, kMaxBodyPath);
    out.db_text(mail.from, kMaxAddress); // Empty is a valid reverse-path for bounces.
    out.text(mail.header, kMaxHeader); // Raw header bytes are not written to MySQL.
    out.db_text(mail.subject, kMaxSubject);
    out.db_text(mail.source_message_id, kMaxMessageId);
    out.number<uint64_t>(static_cast<uint64_t>(mail.send_time));
    out.number<uint32_t>(static_cast<uint32_t>(mail.box_id));
    out.number<uint32_t>(static_cast<uint32_t>(mail.status));
    out.number<uint32_t>(mail.mail_over ? 1 : 0);
    out.number<uint32_t>(static_cast<uint32_t>(count));
    RecipientSet unique;
    std::size_t target_index = 0, relay_index = 0;
    // Walk the accepted envelope, not the two subsets. V2 tags bind the
    // recipient IDs to their destinations without changing order on replay.
    for (std::size_t i = 0; i < count; ++i) {
        const auto& address = mail.to[i];
        unique.validate_id(mail.ids[i]);
        out.db_text(address, kMaxAddress);
        out.number<uint64_t>(mail.ids[i]);
        if (!legacy_local) unique.validate_address(address);
        if (target_index < targets.size() && targets[target_index].address == address) {
            const auto& target = targets[target_index++];
            unique.validate_pins(local_domains, target);
            if (!legacy_local) out.number<uint32_t>(kLocalRecipient);
            encode_pins(out, target);
        } else if (!legacy_local && relay_index < relays.size() && relays[relay_index] == address) {
            ++relay_index;
            validate_relay_recipient(local_domains, address);
            out.number<uint32_t>(kRelayRecipient);
        } else {
            invalid_record();
        }
    }
    if (target_index != targets.size() || relay_index != relays.size()) invalid_record();
    out.number<uint32_t>(static_cast<uint32_t>(mail.attachments.size()));
    for (const auto& item : mail.attachments) {
        // id/mail_id are DB-assigned, not initialized by normal SMTP; content
        // is already covered by the body locator. Do not read either here.
        if (item.upload_time < 0 || item.file_size > kMaxDbId || !nonnull(item.filepath)) invalid_record();
        out.db_text(item.filename, kMaxAttachmentField);
        out.db_text(item.filepath, kMaxAttachmentPath);
        out.number<uint64_t>(item.file_size);
        out.db_text(item.mime_type, kMaxAttachmentField);
        out.number<uint64_t>(static_cast<uint64_t>(item.upload_time));
    }
    // Exclude body, the independently stored/derivable MIME sidecar and all
    // process-only futures/flags. This payload is the receipt's hash input.
    return {mail.id, identity.space, mail.body_path, legacy_local ? kLocalVersion : kEnvelopeVersion,
            std::move(out.bytes)};
}

struct DecodedRecord {
    std::shared_ptr<const ::mail> message;
    InboundSpoolEnvelope envelope;
};

DecodedRecord decode_record(const DurablePublishRecord& record, const Identity& identity,
                           const std::vector<std::string>& local_domains) {
    // Keep v1 replay byte-exact. Do not reject a previously accepted record
    // before the repository has a chance to reconcile its immutable receipt.
    const bool legacy_local = record.metadata_version == kLocalVersion;
    if ((!legacy_local && record.metadata_version != kEnvelopeVersion) || record.storage_namespace != identity.space)
        invalid_record();
    Decoder in(record.metadata);
    const auto magic = legacy_local ? kLocalRecordMagic : kEnvelopeRecordMagic;
    if (in.raw(magic.size()) != magic || !identity.matches(in)) invalid_record();
    InboundSpoolEnvelope envelope;
    if (!legacy_local) {
        switch (in.number<uint32_t>()) {
        case kRelayPublication: envelope.publication = InboundSpoolPublication::relay; break;
        case kSubmissionPublication: envelope.publication = InboundSpoolPublication::submission; break;
        default: invalid_record();
        }
        const auto attempts = in.number<uint32_t>();
        if (!valid_attempts(attempts)) invalid_record();
        envelope.max_attempts = from_number<std::size_t>(attempts);
    }
    auto message = std::make_shared<::mail>();
    const auto id = in.number<uint64_t>();
    const auto locator = in.db_text(kMaxBodyPath, !legacy_local);
    if (!db_id(id) || id != record.mail_id || locator != record.body_locator || !locator_ok(locator)) invalid_record();
    message->id = from_number<std::size_t>(id);
    message->body_path = locator;
    message->from = in.db_text(kMaxAddress, !legacy_local);
    message->header = in.text(kMaxHeader);
    message->subject = in.db_text(kMaxSubject, !legacy_local);
    message->source_message_id = in.db_text(kMaxMessageId, !legacy_local);
    message->send_time = from_number<std::time_t>(in.number<uint64_t>());
    if (!message->send_time || !nonnull(message->from) || !nonnull(message->source_message_id) ||
        (!legacy_local && message->from.find_first_of("\r\n") != std::string::npos)) invalid_record();
    message->box_id = from_number<int>(in.number<uint32_t>());
    message->status = from_number<int>(in.number<uint32_t>());
    const auto complete = in.number<uint32_t>();
    if (complete > 1) invalid_record();
    message->mail_over = complete != 0;
    const auto count = in.number<uint32_t>();
    if (!count || count > kMaxRecipients) invalid_record();
    message->to.reserve(count);
    message->ids.reserve(count);
    RecipientSet unique;
    for (uint32_t i = 0; i < count; ++i) {
        auto address = std::string(in.db_text(kMaxAddress, !legacy_local));
        const auto recipient_id = in.number<uint64_t>();
        unique.validate_id(recipient_id);
        if (!legacy_local) unique.validate_address(address);
        const auto tag = legacy_local ? kLocalRecipient : in.number<uint32_t>();
        switch (tag) {
        case kLocalRecipient: {
            if (envelope.publication == InboundSpoolPublication::relay) invalid_record();
            InboundSpoolTarget target{address, in.number<uint64_t>(), in.number<uint64_t>(), in.number<uint32_t>()};
            unique.validate_pins(local_domains, target);
            envelope.targets.push_back(std::move(target));
            break;
        }
        case kRelayRecipient:
            validate_relay_recipient(local_domains, address);
            envelope.relay_recipients.push_back(address);
            break;
        default:
            invalid_record();
        }
        message->to.push_back(std::move(address));
        message->ids.push_back(from_number<std::size_t>(recipient_id));
    }
    const auto attachments = in.number<uint32_t>();
    if (attachments > kMaxAttachments) invalid_record();
    message->attachments.reserve(attachments);
    for (uint32_t i = 0; i < attachments; ++i) {
        ::attachment item{};
        item.mail_id = message->id;
        item.filename = in.db_text(kMaxAttachmentField, !legacy_local);
        item.filepath = in.db_text(kMaxAttachmentPath, !legacy_local);
        const auto size = in.number<uint64_t>();
        if (size > kMaxDbId || !nonnull(item.filepath)) invalid_record();
        item.file_size = from_number<std::size_t>(size);
        item.mime_type = in.db_text(kMaxAttachmentField, !legacy_local);
        item.upload_time = from_number<std::time_t>(in.number<uint64_t>());
        message->attachments.push_back(std::move(item));
    }
    if (!in.finished()) invalid_record();
    return {std::move(message), std::move(envelope)};
}

std::size_t frame_bytes(const DurablePublishRecord& record) {
    return kJournalHeaderBytes + record.storage_namespace.size() + record.body_locator.size() + record.metadata.size();
}

} // namespace

struct InboundDurableSpool::Impl : std::enable_shared_from_this<Impl> {
    struct Job {
        DurablePublishRecord record;
        DurableCompletion complete;
        std::size_t bytes = 0;
    };

    struct Receipt {
        InboundSpoolDisposition disposition = InboundSpoolDisposition::none;
        bool replayed = false;
        bool confirmed = false;
    };

    Impl(const std::filesystem::path& root, Identity identity, std::vector<std::string> domains,
         std::shared_ptr<repository::IPersistenceRepository> repository, VerifyBody verify,
         DurablePublishQueueOptions options, DurablePublishIo io, RemoveDeduplicatedBody remove_deduplicated_body)
        : identity(std::move(identity)), local_domains(std::move(domains)), repository(std::move(repository)),
          verify(std::move(verify)), options(options),
          remove_deduplicated_body(std::move(remove_deduplicated_body)) {
        if (!this->repository || !this->verify) throw std::invalid_argument("inbound spool requires repository and body verifier");
        queue = open_queue(root, this->identity, options, std::move(io));
        const auto recovered = queue->status();
        // Verify pending ownership and codec before serving SMTP. Production
        // only advances the contiguous FIFO, not sparse confirmations.
        auto through = recovered.published_through;
        while (through < recovered.written_through) {
            const auto page = queue->pending_sequences_after(through, recovered.written_through, 16, 2 * kReadBudget);
            if (page.empty()) invalid_record();
            const auto records = queue->read_pending_sequences(page);
            if (records.size() != page.size()) invalid_record();
            for (const auto& entry : records) {
                if (entry.sequence != ++through) invalid_record();
                (void)decode_record(entry.record, this->identity, this->local_domains);
            }
        }
        queue->reclaim_published_segments();
        journal = queue->status();
    }

    void start() {
        try {
            launch(&Impl::stage_worker);
            launch(&Impl::publish_worker);
        } catch (...) {
            stop();
            throw;
        }
    }

    void launch(void (Impl::*work)()) {
        {
            std::lock_guard lock(mutex);
            ++workers;
        }
        try {
            // Workers hold their own references. A completion is allowed to
            // release the facade or request shutdown without joining itself.
            std::thread([self = shared_from_this(), work] {
                spool_worker = self.get();
                ((*self).*work)();
                self->worker_done();
                spool_worker = nullptr;
            }).detach();
        } catch (...) {
            std::lock_guard lock(mutex);
            --workers;
            throw;
        }
    }

    void worker_done() {
        std::unique_ptr<DurablePublishQueue> retired;
        {
            std::lock_guard lock(mutex);
            if (workers > 1) {
                --workers;
                return;
            }
            retired = std::move(queue);
        }
        // No worker can use the queue now. Release its lifetime lock and
        // hook captures before shutdown returns, but outside our state lock.
        retired.reset();
        {
            std::lock_guard lock(mutex);
            --workers;
        }
        cv.notify_all();
    }

    void stop() {
        std::unique_lock lock(mutex);
        stopping = true;
        cv.notify_all();
        if (spool_worker != this) cv.wait(lock, [&] { return workers == 0; });
    }

    bool has_room(std::size_t bytes) const {
        return !stopping && !blocked && !journal.poisoned && staged < kStagedLimit &&
            bytes <= kStagedBytes - staged_bytes &&
            journal.written_through < std::numeric_limits<uint64_t>::max() - 1 - staged &&
            journal.written_through - journal.published_through + staged < options.max_pending_records &&
            bytes <= options.max_segment_bytes && journal.journal_bytes < options.max_journal_bytes &&
            staged_bytes <= options.max_journal_bytes - journal.journal_bytes &&
            bytes <= options.max_journal_bytes - journal.journal_bytes - staged_bytes;
    }

    bool can_admit() const {
        std::lock_guard lock(mutex);
        return has_room(kJournalHeaderBytes + identity.space.size() + 1);
    }

    bool try_stage_envelope(const std::shared_ptr<const ::mail>& message, const InboundSpoolEnvelope& envelope,
                            DurableCompletion complete) {
        if (!message || !complete) return false;
        {
            std::lock_guard lock(mutex);
            if (!has_room(kJournalHeaderBytes + identity.space.size() + 1)) return false;
            // Only retain a bounded encoding, never the producer's body, MIME
            // tree, credentials or other incidental session allocations.
            try {
                auto record = encode_record(*message, envelope, identity, local_domains);
                const auto bytes = frame_bytes(record);
                if (!has_room(bytes)) return false;
                // Allocate before moving the callback so allocation failure
                // cannot destroy a caller-owned capture under this lock.
                jobs.emplace_back();
                jobs.back().record = std::move(record);
                jobs.back().complete.swap(complete);
                jobs.back().bytes = bytes;
                ++staged;
                staged_bytes += bytes;
                ++admitted;
            } catch (...) {
                return false; // Ownership has not moved to the journal.
            }
        }
        cv.notify_all();
        return true;
    }

    InboundDurableSpoolStatus status() const {
        std::lock_guard lock(mutex);
        InboundDurableSpoolStatus result;
        result.written_through = journal.written_through;
        result.published_through = journal.published_through;
        result.journal_bytes = journal.journal_bytes;
        result.staged = staged;
        result.staged_bytes = staged_bytes;
        result.admitted = admitted;
        result.durable = durable;
        result.unconfirmed = unconfirmed;
        result.published = published;
        result.replayed = replayed;
        result.retries = retries;
        result.in_flight_sequence = in_flight;
        result.blocked_sequence = blocked_sequence;
        result.retrying = retrying;
        result.blocked = blocked;
        result.stopping = stopping;
        result.stopped = workers == 0;
        result.drained = !blocked && !staged && !in_flight && !unconfirmed &&
            journal.written_through == journal.published_through;
        result.error = error;
        return result;
    }

    bool block_locked(uint64_t sequence, const char* why) {
        if (blocked) return false;
        blocked = true;
        blocked_sequence = sequence;
        retrying = false;
        error = why;
        return true;
    }

    static void log_block(uint64_t sequence, const char* why) {
        try { LOG_PERSISTENT_QUEUE_WARN("Inbound spool blocked at sequence {}: {}", sequence, why); } catch (...) {}
    }

    void block(uint64_t sequence, const char* why) {
        bool first;
        {
            std::lock_guard lock(mutex);
            first = block_locked(sequence, why);
        }
        cv.notify_all();
        if (first) log_block(sequence, why);
    }

    void stage_worker() {
        for (;;) {
            Job job;
            bool may_append;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return stopping || !jobs.empty(); });
                if (jobs.empty()) return;
                job.record = std::move(jobs.front().record);
                job.complete.swap(jobs.front().complete);
                job.bytes = jobs.front().bytes;
                jobs.pop_front();
                may_append = !blocked;
            }
            bool ok = false;
            if (may_append) {
                std::lock_guard io_lock(disk_mutex);
                const char* failure = nullptr;
                uint64_t sequence = 0;
                {
                    std::lock_guard lock(mutex);
                    may_append = !blocked;
                    sequence = journal.written_through + 1;
                }
                if (may_append) {
                    try {
                        std::vector<DurablePublishRecord> records;
                        records.push_back(std::move(job.record));
                        ok = queue->append_batch(records).has_value();
                        if (ok) queue->reclaim_published_segments();
                        else failure = "journal capacity changed during reserved append";
                    } catch (...) {
                        failure = ok ? "journal reclaim failed after durable append" : "journal append outcome unconfirmed";
                    }
                }
                const auto latest = queue->status();
                bool first = false;
                {
                    std::lock_guard lock(mutex);
                    journal = latest;
                    if (failure) first = block_locked(sequence, failure);
                    finish_stage_locked(job, ok);
                }
                if (first) log_block(sequence, failure);
            } else {
                std::lock_guard lock(mutex);
                finish_stage_locked(job, false);
            }
            cv.notify_all();
            // Do not hold a journal or orchestration lock across user code,
            // including callback object destruction.
            try { job.complete(ok); } catch (...) {}
        }
    }

    void finish_stage_locked(const Job& job, bool ok) {
        --staged;
        staged_bytes -= job.bytes;
        if (ok) ++durable;
        else ++unconfirmed;
    }

    PersistenceRequest replay_request(const DurablePublishEntry& entry) const {
        auto decoded = decode_record(entry.record, identity, local_domains);
        PersistenceRequest request;
        request.options.local_domains = local_domains;
        request.options.max_attempts = decoded.envelope.max_attempts;
        const auto message = decoded.message;
        request.message = std::move(decoded.message);
        request.inbound_spool.emplace(repository::InboundSpoolReplay{
            identity.uuid, entry.sequence, sha256_hex(entry.record.metadata), std::move(decoded.envelope.targets),
            [verify = verify, message] {
                try { return verify(message->body_path, message->id); } catch (...) { return false; }
            },
            decoded.envelope.publication, std::move(decoded.envelope.relay_recipients)
        });
        return request;
    }

    void publish_worker() {
        auto backoff = kInitialBackoff;
        for (;;) {
            uint64_t sequence;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return stopping || (!blocked && journal.published_through < journal.written_through); });
                if (stopping) return;
                sequence = journal.published_through + 1;
            }
            PersistenceRequest request;
            try {
                std::vector<DurablePublishEntry> entries;
                {
                    std::lock_guard io_lock(disk_mutex);
                    entries = queue->read_pending(1, kReadBudget);
                }
                if (entries.size() != 1 || entries.front().sequence != sequence) invalid_record();
                request = replay_request(entries.front());
            } catch (...) {
                block(sequence, "could not read or decode FIFO head");
                continue;
            }

            // Retain this immutable FIFO head's locator and ID across repository dispatch.
            const auto message = request.message;
            uint64_t attempt;
            {
                std::lock_guard lock(mutex);
                if (stopping || blocked) continue;
                in_flight = sequence;
                attempt = ++attempt_number;
                outcome.reset();
            }
            auto finish = [weak = weak_from_this(), attempt](PersistenceResult result) {
                if (auto self = weak.lock()) {
                    {
                        std::lock_guard lock(self->mutex);
                        if (!self->in_flight || self->attempt_number != attempt || self->outcome) return;
                        const bool confirmed = result.transaction == repository::PersistenceTransaction::committed &&
                            ((result.inbound_spool == InboundSpoolDisposition::committed &&
                              result.disposition == repository::PersistenceDisposition::committed) ||
                             (result.inbound_spool == InboundSpoolDisposition::deduplicated &&
                              result.disposition == repository::PersistenceDisposition::deduplicated));
                        self->outcome.emplace(Receipt{result.inbound_spool, result.spool_replayed, confirmed});
                        self->in_flight = 0;
                    }
                    self->cv.notify_all();
                }
            };
            request.retry_cancelled = [weak = weak_from_this()] {
                if (auto self = weak.lock()) {
                    std::lock_guard lock(self->mutex);
                    return self->stopping || self->blocked;
                }
                return true;
            };
            bool dispatch_failed = false;
            try {
                repository->persist_async(std::move(request), finish);
            } catch (...) {
                // A throwing implementation might have handed the operation
                // to its database already. Only a real completion resolves it.
                dispatch_failed = true;
            }

            Receipt receipt;
            {
                std::unique_lock lock(mutex);
                if (!dispatch_failed) {
                    cv.wait_for(lock, kCallbackDeadline, [&] { return stopping || blocked || outcome.has_value(); });
                }
                if (!outcome) {
                    if (stopping) return; // An eventual receipt is discovered on restart.
                    if (blocked) continue;
                    lock.unlock();
                    block(sequence, dispatch_failed ? "repository dispatch threw without a receipt" :
                        "publication did not complete; reopen to reconcile its receipt");
                    continue; // Never run a concurrent attempt on a still outstanding call.
                }
                receipt = *outcome;
                if (blocked) continue;
            }

            const char* retry_reason = nullptr;
            if (receipt.disposition == InboundSpoolDisposition::committed) {
                if (!receipt.confirmed) {
                    block(sequence, "repository did not confirm an authoritative commit receipt");
                    continue;
                }
                confirm(sequence, receipt.replayed);
                backoff = kInitialBackoff;
            } else if (receipt.disposition == InboundSpoolDisposition::deduplicated) {
                if (!receipt.confirmed) {
                    block(sequence, "repository did not confirm an authoritative deduplication receipt");
                    continue;
                }
                if (!remove_deduplicated_body) {
                    block(sequence, "deduplicated body removal is not configured");
                    continue;
                }
                // The repository already confirmed this exact attempt's receipt.
                // A crash before checkpoint is safe: receipt-first replay does
                // not verify the body, and the remover accepts already absent.
                bool removed = false;
                try { removed = remove_deduplicated_body(message->body_path, message->id); } catch (...) {}
                if (removed) {
                    confirm(sequence, receipt.replayed);
                    backoff = kInitialBackoff;
                } else {
                    retry_reason = "deduplicated body removal not confirmed";
                }
            } else if (receipt.disposition == InboundSpoolDisposition::retry) {
                retry_reason = "repository requested publication retry";
            } else {
                block(sequence, receipt.disposition == InboundSpoolDisposition::conflict
                    ? "repository reported receipt or pinned destination conflict"
                    : "repository did not confirm an inbound spool receipt");
            }
            if (!retry_reason) continue;
            uint64_t count;
            {
                std::lock_guard lock(mutex);
                count = ++retries;
                retrying = !blocked;
                if (!blocked) error = retry_reason;
            }
            if ((count & (count - 1)) == 0) {
                try {
                    LOG_PERSISTENT_QUEUE_WARN("Inbound spool retry at sequence {} (total retries {}): {}",
                                              sequence, count, retry_reason);
                } catch (...) {}
            }
            std::unique_lock lock(mutex);
            cv.wait_for(lock, backoff, [&] { return stopping || blocked; });
            backoff = std::min(backoff * 2, std::chrono::duration_cast<decltype(backoff)>(kMaxBackoff));
        }
    }

    void confirm(uint64_t sequence, bool was_replayed) {
        uint64_t previous = 0;
        bool confirmed = false;
        const char* failure = nullptr;
        bool first = false;
        {
            std::lock_guard io_lock(disk_mutex);
            {
                std::lock_guard lock(mutex);
                if (blocked) return;
                previous = journal.published_through;
            }
            try {
                confirmed = queue->confirm_published({sequence}) == sequence;
                if (!confirmed) failure = "journal FIFO checkpoint advanced unexpectedly";
                else queue->reclaim_published_segments();
            } catch (...) {
                failure = confirmed ? "journal reclaim failed after checkpoint" : "journal checkpoint outcome unconfirmed";
            }
            const auto latest = queue->status();
            {
                std::lock_guard lock(mutex);
                journal = latest;
                if (confirmed) {
                    ++published;
                    if (was_replayed) ++replayed;
                    retrying = false;
                    error = "";
                }
                if (failure) first = block_locked(sequence, failure);
            }
        }
        cv.notify_all();
        if (first) log_block(sequence, failure);
        if (confirmed && (previous == 0 || was_replayed || sequence % 1024 == 0)) {
            try { LOG_PERSISTENT_QUEUE_INFO("Inbound spool checkpoint at sequence {}", sequence); } catch (...) {}
        }
    }

    // 地址域 ∈ 本域集合（大小写不敏感）。journal identity 仍是主域，
    // 这里判定所有本地收件域。
    bool local_domain_match(std::string_view address) const {
        const auto at = address.find('@');
        if (!at || at == std::string_view::npos) return false;
        auto rest = address.substr(at + 1);
        for (const auto& d : local_domains) {
            if (rest.size() != d.size()) continue;
            size_t i = 0;
            for (; i < rest.size(); ++i)
                if (ascii_lower(rest[i]) != d[i]) break;
            if (i == rest.size()) return true;
        }
        return false;
    }

    const Identity identity;
    // 收件域集合（小写）：journal 身份仍是主域单值（磁盘格式不动），
    // 集合只参与运行时本地/外部判定。声明在 identity 之后，构造列表同序。
    const std::vector<std::string> local_domains;
    const std::shared_ptr<repository::IPersistenceRepository> repository;
    const VerifyBody verify;
    const DurablePublishQueueOptions options;
    const RemoveDeduplicatedBody remove_deduplicated_body;
    std::unique_ptr<DurablePublishQueue> queue;
    // The stage and publish workers serialize journal I/O + its snapshot. No
    // caller or repository completion acquires this lock.
    std::mutex disk_mutex;
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::deque<Job> jobs;
    DurablePublishQueueStatus journal;
    std::size_t staged = 0, staged_bytes = 0, workers = 0;
    uint64_t admitted = 0, durable = 0, unconfirmed = 0, published = 0, replayed = 0, retries = 0;
    uint64_t blocked_sequence = 0, in_flight = 0, attempt_number = 0;
    std::optional<Receipt> outcome;
    bool stopping = false, blocked = false, retrying = false;
    const char* error = "";
};

InboundDurableSpool::InboundDurableSpool(std::filesystem::path root, std::string journal_uuid,
                                         std::string storage_namespace, std::vector<std::string> local_domains,
                                         std::shared_ptr<repository::IPersistenceRepository> repository,
                                         VerifyBody verify_body, DurablePublishQueueOptions options, DurablePublishIo io,
                                         RemoveDeduplicatedBody remove_deduplicated_body)
    : impl_(std::make_shared<Impl>(root,
                                   Identity(std::move(journal_uuid), std::move(storage_namespace),
                                            local_domains.empty() ? std::string{} : local_domains.front()),
                                   std::move(local_domains),
                                   std::move(repository), std::move(verify_body), options, std::move(io),
                                   std::move(remove_deduplicated_body))) {
    impl_->start();
}

InboundDurableSpool::~InboundDurableSpool() { impl_->stop(); }

bool InboundDurableSpool::try_stage(std::shared_ptr<const ::mail> message,
                                    std::vector<repository::InboundSpoolTarget> targets,
                                    DurableCompletion durable_completion) {
    InboundSpoolEnvelope envelope;
    envelope.targets = std::move(targets);
    return try_stage_envelope(std::move(message), envelope, std::move(durable_completion));
}

bool InboundDurableSpool::try_stage_envelope(std::shared_ptr<const ::mail> message,
                                             const InboundSpoolEnvelope& envelope,
                                             DurableCompletion durable_completion) {
    return impl_->try_stage_envelope(message, envelope, std::move(durable_completion));
}

bool InboundDurableSpool::can_admit() const { return impl_->can_admit(); }
InboundDurableSpoolStatus InboundDurableSpool::status() const { return impl_->status(); }

InboundDurableSpoolStatus InboundDurableSpool::shutdown() {
    impl_->stop();
    return impl_->status();
}

} // namespace mail_system::persist_storage
