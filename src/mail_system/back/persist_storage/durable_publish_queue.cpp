#include "mail_system/back/persist_storage/durable_publish_queue.h"
#include "mail_system/back/storage/mail_body_key.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace mail_system::persist_storage {
namespace {

constexpr const char* kStateName = "publish.state";
constexpr const char* kTempName = "publish.state.tmp";
constexpr std::string_view kSegmentPrefix = "publish-";
constexpr std::string_view kSegmentSuffix = ".log";
constexpr std::string_view kStateMagicV1 = "PRPUBS01";
constexpr std::string_view kStateMagic = "PRPUBS02";
constexpr std::string_view kRecordMagic = "PRPUBR01";
constexpr std::size_t kStateHeaderBytes = 40;
constexpr std::size_t kStateBytes = kStateHeaderBytes + sizeof(uint32_t);
constexpr std::size_t kHeaderBytes = 44;
constexpr std::size_t kMaxNamespace = 1024;
constexpr std::size_t kMaxLocator = 16 * 1024;
constexpr std::size_t kMaxMetadata = 1024 * 1024;
constexpr std::size_t kMaxPending = 1024 * 1024;
constexpr uint64_t kMaxSequence = std::numeric_limits<uint64_t>::max() - 1;
constexpr uint64_t kMaxOffset = static_cast<uint64_t>(std::numeric_limits<off_t>::max());

class Fd {
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    ~Fd() { if (fd_ >= 0) ::close(fd_); }
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) {
            if (fd_ >= 0) ::close(fd_);
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }
    int get() const { return fd_; }
    int release() { return std::exchange(fd_, -1); }
private:
    int fd_;
};

[[noreturn]] void io_error(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

[[noreturn]] void corrupt(const char* detail) {
    throw std::runtime_error(std::string("invalid durable publish journal: ") + detail);
}

uint64_t regular_file_size(int fd) {
    struct stat st{};
    if (::fstat(fd, &st) != 0) io_error("fstat publish journal file");
    if (!S_ISREG(st.st_mode) || st.st_size < 0 || st.st_nlink != 1) corrupt("expected privately owned regular files");
    return static_cast<uint64_t>(st.st_size);
}

Fd open_file(int root, const char* name, int flags) {
    Fd fd(::openat(root, name, flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600));
    if (fd.get() < 0) io_error("open publish journal file");
    regular_file_size(fd.get());
    return fd;
}

void read_exact(int fd, char* out, std::size_t size, uint64_t offset) {
    while (size != 0) {
        const auto got = ::pread(fd, out, size, static_cast<off_t>(offset));
        if (got < 0) {
            if (errno == EINTR) continue;
            io_error("read publish journal file");
        }
        if (got == 0) corrupt("unexpected EOF in durable range");
        out += got;
        size -= static_cast<std::size_t>(got);
        offset += static_cast<uint64_t>(got);
    }
}

void write_exact(int fd, std::string_view bytes, uint64_t offset) {
    while (!bytes.empty()) {
        const auto count = std::min<std::size_t>(bytes.size(), std::numeric_limits<ssize_t>::max());
        const auto wrote = ::pwrite(fd, bytes.data(), count, static_cast<off_t>(offset));
        if (wrote < 0) {
            if (errno == EINTR) continue;
            io_error("write publish journal file");
        }
        if (wrote == 0) throw std::system_error(EIO, std::generic_category(), "no progress writing publish journal file");
        bytes.remove_prefix(static_cast<std::size_t>(wrote));
        offset += static_cast<uint64_t>(wrote);
    }
}

template <typename Uint>
void put(char* out, Uint value) {
    for (std::size_t i = sizeof(Uint); i != 0; --i) {
        out[i - 1] = static_cast<char>(value & 0xff);
        value >>= 8;
    }
}

template <typename Uint>
Uint get(const char* bytes) {
    Uint value = 0;
    for (std::size_t i = 0; i < sizeof(Uint); ++i)
        value = (value << 8) | static_cast<unsigned char>(bytes[i]);
    return value;
}

constexpr auto crc_table() {
    std::array<uint32_t, 256> table{};
    for (uint32_t i = 0; i < table.size(); ++i) {
        auto n = i;
        for (unsigned bit = 0; bit < 8; ++bit) n = (n >> 1) ^ ((n & 1) ? 0x82f63b78u : 0u);
        table[i] = n;
    }
    return table;
}

uint32_t checksum(std::string_view first, std::string_view second = {}) {
    static constexpr auto table = crc_table();
    uint32_t crc = ~uint32_t{0};
    for (auto bytes : {first, second}) {
        for (unsigned char byte : bytes) crc = (crc >> 8) ^ table[(crc ^ byte) & 0xff];
    }
    return ~crc;
}

struct State {
    uint64_t written = 0;
    uint64_t active_first = 0;
    uint64_t active_end = 0;
    uint64_t published = 0;
    // Bit 0 (LSB of byte 0) is published + 1. Trailing zero bytes are omitted.
    std::string completed;

    bool marked(uint64_t sequence) const {
        const auto bit = sequence - published - 1; // caller checks sequence > published
        return bit / 8 < completed.size() &&
            (static_cast<unsigned char>(completed[bit / 8]) & (1u << (bit % 8)));
    }

    void mark(uint64_t sequence) {
        const auto bit = sequence - published - 1;
        if (bit / 8 >= completed.size()) completed.resize(bit / 8 + 1, '\0');
        completed[bit / 8] |= static_cast<char>(1u << (bit % 8));
    }

    void advance(uint64_t through) {
        while (through < written && marked(through + 1)) ++through;
        const auto skip = through - published;
        if (!skip) return;
        published = through;
        const auto bytes = skip / 8;
        const auto bits = skip % 8;
        if (bytes >= completed.size()) {
            completed.clear();
            return;
        }
        for (std::size_t i = 0; i < completed.size() - bytes; ++i) {
            const auto pos = i + bytes;
            unsigned value = static_cast<unsigned char>(completed[pos]) >> bits;
            if (bits && pos + 1 < completed.size())
                value |= static_cast<unsigned char>(completed[pos + 1]) << (8 - bits);
            completed[i] = static_cast<char>(value & 0xff);
        }
        completed.resize(completed.size() - bytes);
        while (!completed.empty() && completed.back() == '\0') completed.pop_back();
    }
};

std::string encode_state(const State& state) {
    std::string bytes(kStateBytes + state.completed.size(), '\0');
    std::memcpy(bytes.data(), kStateMagic.data(), kStateMagic.size());
    put(bytes.data() + 8, state.written);
    put(bytes.data() + 16, state.active_first);
    put(bytes.data() + 24, state.active_end);
    put(bytes.data() + 32, state.published);
    std::copy(state.completed.begin(), state.completed.end(), bytes.begin() + kStateHeaderBytes);
    const auto footer = bytes.size() - sizeof(uint32_t);
    put(bytes.data() + footer, checksum({bytes.data(), footer}));
    return bytes;
}

State decode_state(std::string_view bytes) {
    const auto* in = bytes.data();
    const auto magic = bytes.substr(0, 8);
    const auto footer = bytes.size() - sizeof(uint32_t);
    if ((magic != kStateMagic && (magic != kStateMagicV1 || bytes.size() != kStateBytes)) ||
        checksum(bytes.substr(0, footer)) != get<uint32_t>(in + footer)) corrupt("state checksum or version");
    State state{get<uint64_t>(in + 8), get<uint64_t>(in + 16), get<uint64_t>(in + 24), get<uint64_t>(in + 32), {}};
    if (state.written > kMaxSequence || state.published > state.written || state.written - state.published > kMaxPending ||
        (state.written == 0 && (state.active_first != 0 || state.active_end != 0)) ||
        (state.written != 0 && (state.active_first == 0 || state.active_first > state.written ||
                                state.active_end < kHeaderBytes || state.active_end > kMaxOffset))) corrupt("state boundaries");
    const auto bitmap = bytes.substr(kStateHeaderBytes, footer - kStateHeaderBytes);
    if (!bitmap.empty()) {
        const auto span = state.written - state.published;
        const auto max_bytes = (span + 7) / 8;
        if (bitmap.size() > max_bytes || bitmap.back() == '\0' || (bitmap.front() & 1) ||
            (bitmap.size() == max_bytes && span % 8 &&
             (static_cast<unsigned char>(bitmap.back()) >> (span % 8)))) corrupt("state completion bitmap");
        state.completed = bitmap;
    }
    return state;
}

bool valid_record(const DurablePublishRecord& record) {
    return record.mail_id != 0 && record.metadata_version != 0 &&
           !record.storage_namespace.empty() && record.storage_namespace.size() <= kMaxNamespace &&
           !record.body_locator.empty() && record.body_locator.size() <= kMaxLocator &&
           record.metadata.size() <= kMaxMetadata && !storage::is_pending_local_segment_key(record.body_locator);
}

std::size_t encoded_bytes(const DurablePublishRecord& record) {
    return kHeaderBytes + record.storage_namespace.size() + record.body_locator.size() + record.metadata.size();
}

void encode_record(char* out, uint64_t sequence, const DurablePublishRecord& record) {
    std::memcpy(out, kRecordMagic.data(), kRecordMagic.size());
    put(out + 8, sequence);
    put(out + 16, record.mail_id);
    put(out + 24, record.metadata_version);
    put(out + 28, static_cast<uint32_t>(record.storage_namespace.size()));
    put(out + 32, static_cast<uint32_t>(record.body_locator.size()));
    put(out + 36, static_cast<uint32_t>(record.metadata.size()));
    auto* body = out + kHeaderBytes;
    for (const auto* text : {&record.storage_namespace, &record.body_locator, &record.metadata}) {
        std::memcpy(body, text->data(), text->size());
        body += text->size();
    }
    put(out + 40, checksum({out, 40}, {out + kHeaderBytes, encoded_bytes(record) - kHeaderBytes}));
}

struct Frame {
    DurablePublishEntry entry;
    std::size_t bytes;
};

Frame read_frame(int fd, uint64_t offset, uint64_t end) {
    if (offset > end || end - offset < kHeaderBytes) corrupt("short durable record header");
    std::array<char, kHeaderBytes> header{};
    auto* in = header.data();
    read_exact(fd, in, header.size(), offset);
    if (std::string_view(in, 8) != kRecordMagic) corrupt("record version");
    const std::size_t space = get<uint32_t>(in + 28), locator = get<uint32_t>(in + 32), meta = get<uint32_t>(in + 36);
    if (space == 0 || space > kMaxNamespace || locator == 0 || locator > kMaxLocator || meta > kMaxMetadata)
        corrupt("record length");
    const auto size = space + locator + meta;
    if (size > end - offset - kHeaderBytes) corrupt("short durable record payload");
    std::string payload(size, '\0');
    read_exact(fd, payload.data(), size, offset + kHeaderBytes);
    if (checksum({in, 40}, payload) != get<uint32_t>(in + 40)) corrupt("record checksum");
    DurablePublishRecord record{get<uint64_t>(in + 16), payload.substr(0, space), payload.substr(space, locator),
                                get<uint32_t>(in + 24), payload.substr(space + locator)};
    if (!valid_record(record)) corrupt("record fields");
    return {{get<uint64_t>(in + 8), std::move(record)}, size + kHeaderBytes};
}

std::string segment_name(uint64_t sequence) {
    return std::string(kSegmentPrefix) + std::to_string(sequence) + std::string(kSegmentSuffix);
}

std::vector<uint64_t> find_segments(int root) {
    Fd fd(::openat(root, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (fd.get() < 0) io_error("open publish journal directory for scan");
    auto* dir = ::fdopendir(fd.get());
    if (!dir) io_error("scan publish journal directory");
    fd.release();
    const std::unique_ptr<DIR, decltype(&::closedir)> owner(dir, ::closedir);
    std::vector<uint64_t> segments;
    for (;;) {
        errno = 0;
        const auto* ent = ::readdir(dir);
        if (!ent) {
            if (errno) io_error("read publish journal directory");
            break;
        }
        const std::string_view name(ent->d_name);
        if (name.size() < kSegmentPrefix.size() + kSegmentSuffix.size() ||
            name.substr(0, kSegmentPrefix.size()) != kSegmentPrefix ||
            name.substr(name.size() - kSegmentSuffix.size()) != kSegmentSuffix) continue;
        const auto digits = name.substr(kSegmentPrefix.size(), name.size() - kSegmentPrefix.size() - kSegmentSuffix.size());
        uint64_t sequence = 0;
        const auto end = digits.data() + digits.size();
        const auto parsed = std::from_chars(digits.data(), end, sequence);
        if (parsed.ec != std::errc{} || parsed.ptr != end || sequence == 0 || sequence > kMaxSequence || digits.front() == '0')
            corrupt("segment filename");
        segments.push_back(sequence);
    }
    std::sort(segments.begin(), segments.end());
    return segments;
}

} // namespace

struct DurablePublishQueue::Impl {
    struct Segment { uint64_t last; uint64_t bytes; };
    struct FrameRef { uint64_t segment; uint64_t offset; std::size_t bytes; };

    Impl(const std::filesystem::path& root, DurablePublishQueueOptions limits, DurablePublishIo hooks)
        : options(limits), io(std::move(hooks)) {
        if (options.max_segment_bytes < kHeaderBytes + 2 || options.max_segment_bytes > kMaxOffset ||
            options.max_segment_bytes > std::numeric_limits<std::size_t>::max() ||
            options.max_journal_bytes / 2 < options.max_segment_bytes || options.max_pending_records == 0 ||
            options.max_pending_records > kMaxPending) throw std::invalid_argument("invalid publish journal limits");
        dir = Fd(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (dir.get() < 0) io_error("open publish journal directory");
        lock = open_file(dir.get(), ".publish.lock", O_RDWR | O_CREAT);
        while (::flock(lock.get(), LOCK_EX | LOCK_NB) != 0) {
            if (errno != EINTR) io_error("lock publish journal");
        }
        recover();
    }

    void sync(int fd, DurablePublishSync point) const {
        while ((io.sync ? io.sync(fd, point) : ::fsync(fd)) != 0) {
            if (errno != EINTR) io_error("sync publish journal");
        }
    }

    bool exists_regular(const char* name) const {
        struct stat st{};
        if (::fstatat(dir.get(), name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
            if (!S_ISREG(st.st_mode) || st.st_nlink != 1) corrupt("unexpected journal file type");
            return true;
        }
        if (errno == ENOENT) return false;
        io_error("inspect publish journal file");
    }

    void remove_file(const char* name) const {
        if (!exists_regular(name)) corrupt("journal file disappeared");
        if (::unlinkat(dir.get(), name, 0) != 0) io_error("remove publish journal file");
    }

    void store_state(const State& next) const {
        if (exists_regular(kTempName)) remove_file(kTempName);
        auto file = open_file(dir.get(), kTempName, O_WRONLY | O_CREAT | O_EXCL);
        const auto bytes = encode_state(next);
        write_exact(file.get(), {bytes.data(), bytes.size()}, 0);
        sync(file.get(), DurablePublishSync::state_file);
        if (::renameat(dir.get(), kTempName, dir.get(), kStateName) != 0) io_error("replace publish journal state");
        sync(dir.get(), DurablePublishSync::directory);
    }

    void recover() {
        const auto names = find_segments(dir.get());
        if (!exists_regular(kStateName)) {
            if (!names.empty()) corrupt("missing state for existing segments");
            store_state(state);
            return;
        }
        auto file = open_file(dir.get(), kStateName, O_RDONLY);
        const auto state_size = regular_file_size(file.get());
        if (state_size < kStateBytes || state_size > kStateBytes + (kMaxPending + 7) / 8) corrupt("state file size");
        std::string bytes(static_cast<std::size_t>(state_size), '\0');
        read_exact(file.get(), bytes.data(), bytes.size(), 0);
        state = decode_state(bytes);

        uint64_t next = state.published + 1;
        uint64_t previous_last = 0;
        uint64_t active_size = 0;
        for (auto first : names) {
            if (first > state.active_first) break; // Newer files were never made authoritative.
            if (first <= previous_last) corrupt("overlapping segments");
            const bool is_active = first == state.active_first;
            auto segment = open_file(dir.get(), segment_name(first).c_str(), is_active ? O_RDWR : O_RDONLY);
            const auto size = regular_file_size(segment.get());
            const auto limit = is_active ? state.active_end : size;
            if (!limit || size < limit) corrupt("invalid segment size");
            uint64_t sequence = first;
            for (uint64_t offset = 0; offset < limit;) {
                const auto frame = read_frame(segment.get(), offset, limit);
                if (frame.entry.sequence != sequence || sequence > state.written) corrupt("invalid record sequence");
                if (sequence > state.published) {
                    if (sequence != next++) corrupt("gap in unreclaimed records");
                    if (!state.marked(sequence)) pending.emplace_hint(pending.end(), sequence, FrameRef{first, offset, frame.bytes});
                }
                ++sequence;
                offset += frame.bytes;
            }
            previous_last = sequence - 1;
            if (journal_bytes > std::numeric_limits<uint64_t>::max() - limit) corrupt("segment size overflow");
            journal_bytes += limit;
            segments.emplace(first, Segment{previous_last, limit});
            if (is_active) {
                if (previous_last != state.written) corrupt("active segment does not reach durable boundary");
                active_size = size;
                active = std::move(segment);
            }
        }
        if ((state.written && active.get() < 0) || next != state.written + 1)
            corrupt("missing committed records");

        // Only discard bytes proven to be after the authoritative state. A short
        // read or bad CRC inside that state is corruption, not an incomplete tail.
        if (active_size > state.active_end) {
            while (::ftruncate(active.get(), static_cast<off_t>(state.active_end)) != 0) {
                if (errno != EINTR) io_error("trim uncommitted publish journal tail");
            }
            sync(active.get(), DurablePublishSync::segment);
        }
        for (auto first : names) {
            if (first <= state.active_first) continue;
            remove_file(segment_name(first).c_str());
        }
        // A process may have seen the new state even if it exited before the
        // directory sync. Make that checkpoint durable before allowing reclaim.
        sync(dir.get(), DurablePublishSync::directory);
    }

    void ensure_usable() const {
        if (poisoned) throw std::runtime_error("publish journal outcome uncertain; reopen required");
    }

    std::vector<uint64_t> select_pending(std::size_t max_records, std::size_t max_bytes,
                                         uint64_t after = 0, uint64_t through = kMaxSequence) const {
        if (max_records == 0 || max_bytes == 0) throw std::invalid_argument("invalid publish read budget");
        auto it = pending.upper_bound(after);
        if (it == pending.end() || it->first > through) return {};
        if (it->second.bytes > max_bytes)
            throw std::length_error("publish read budget does not fit the oldest record");
        std::vector<uint64_t> selected;
        selected.reserve(std::min(max_records, pending.size()));
        for (; it != pending.end(); ++it) {
            const auto& [sequence, ref] = *it;
            if (sequence > through || selected.size() == max_records || ref.bytes > max_bytes) break;
            selected.push_back(sequence);
            max_bytes -= ref.bytes;
        }
        return selected;
    }

    std::vector<DurablePublishEntry> load_pending(const std::vector<uint64_t>& sequences) {
        std::vector<DurablePublishEntry> result;
        result.reserve(std::min(sequences.size(), pending.size()));
        Fd segment;
        uint64_t current = 0;
        try {
            for (auto sequence : sequences) {
                const auto it = pending.find(sequence);
                if (it == pending.end()) continue;
                const auto& ref = it->second;
                if (ref.segment != current) {
                    segment = open_file(dir.get(), segment_name(ref.segment).c_str(), O_RDONLY);
                    current = ref.segment;
                }
                auto frame = read_frame(segment.get(), ref.offset, ref.offset + ref.bytes);
                if (frame.entry.sequence != sequence || frame.bytes != ref.bytes) corrupt("record no longer matches its index");
                result.push_back(std::move(frame.entry));
            }
        } catch (...) {
            poisoned = true;
            throw;
        }
        return result;
    }

    void store_completions(State next) {
        try {
            store_state(next);
        } catch (...) {
            poisoned = true;
            throw;
        }
        state = std::move(next);
        pending.erase(pending.begin(), pending.upper_bound(state.published));
    }

    mutable std::mutex mutex;
    const DurablePublishQueueOptions options;
    const DurablePublishIo io;
    Fd dir, lock, active;
    State state;
    uint64_t journal_bytes = 0;
    bool poisoned = false;
    std::map<uint64_t, Segment> segments;
    std::map<uint64_t, FrameRef> pending;
};

DurablePublishQueue::DurablePublishQueue(const std::filesystem::path& root,
                                         DurablePublishQueueOptions options, DurablePublishIo io)
    : impl_(std::make_unique<Impl>(root, options, std::move(io))) {}

DurablePublishQueue::~DurablePublishQueue() = default;

std::optional<DurablePublishRange> DurablePublishQueue::append_batch(const std::vector<DurablePublishRecord>& records,
                                                                   DurablePublishPressure* pressure) {
    if (pressure) *pressure = DurablePublishPressure::none;
    auto& q = *impl_;
    std::lock_guard<std::mutex> guard(q.mutex);
    q.ensure_usable();
    if (records.empty()) throw std::invalid_argument("empty publish batch");
    uint64_t size = 0;
    for (const auto& record : records) {
        if (!valid_record(record)) throw std::invalid_argument("invalid durable publish record");
        if (encoded_bytes(record) > q.options.max_segment_bytes - size)
            throw std::length_error("publish batch exceeds the journal segment limit");
        size += encoded_bytes(record);
    }
    if (records.size() > q.options.max_pending_records || size > q.options.max_journal_bytes)
        throw std::length_error("publish batch exceeds the journal capacity");
    if (q.state.written - q.state.published > q.options.max_pending_records - records.size()) {
        if (pressure) *pressure = DurablePublishPressure::record_span;
        return std::nullopt;
    }
    if (q.journal_bytes > q.options.max_journal_bytes - size) {
        if (pressure) *pressure = DurablePublishPressure::retained_bytes;
        return std::nullopt;
    }
    if (records.size() > kMaxSequence - q.state.written) throw std::length_error("publish sequence exhausted");

    const auto first = q.state.written + 1;
    const auto last = q.state.written + records.size();
    const bool roll = !q.state.active_first || q.state.active_end > q.options.max_segment_bytes - size;
    const auto active_first = roll ? first : q.state.active_first;
    const auto begin = roll ? 0 : q.state.active_end;
    auto next = q.state;
    next.written = last;
    next.active_first = active_first;
    next.active_end = begin + size;
    std::string bytes(size, '\0');
    uint64_t offset = 0;
    for (std::size_t i = 0; i < records.size(); ++i) {
        encode_record(bytes.data() + offset, first + i, records[i]);
        offset += encoded_bytes(records[i]);
    }

    try {
        if (roll) q.active = open_file(q.dir.get(), segment_name(active_first).c_str(), O_RDWR | O_CREAT | O_EXCL);
        write_exact(q.active.get(), bytes, begin);
        q.sync(q.active.get(), DurablePublishSync::segment);
        // Either state may survive an interrupted rename. The new state may
        // only name a segment whose directory entry is already durable.
        if (roll) q.sync(q.dir.get(), DurablePublishSync::directory);
        q.store_state(next);
        q.segments[active_first] = {last, next.active_end};
        offset = begin;
        for (std::size_t i = 0; i < records.size(); ++i) {
            const auto length = encoded_bytes(records[i]);
            q.pending.emplace_hint(q.pending.end(), first + i, Impl::FrameRef{active_first, offset, length});
            offset += length;
        }
        q.journal_bytes += size;
        q.state = std::move(next);
    } catch (...) {
        q.poisoned = true;
        throw;
    }
    return DurablePublishRange{first, last};
}

std::vector<DurablePublishEntry> DurablePublishQueue::read_pending(std::size_t max_records, std::size_t max_bytes) const {
    auto& q = *impl_;
    std::lock_guard<std::mutex> guard(q.mutex);
    q.ensure_usable();
    return q.load_pending(q.select_pending(max_records, max_bytes));
}

std::vector<uint64_t> DurablePublishQueue::pending_sequences(std::size_t max_records, std::size_t max_bytes) const {
    const auto& q = *impl_;
    std::lock_guard<std::mutex> guard(q.mutex);
    q.ensure_usable();
    return q.select_pending(max_records, max_bytes);
}

std::vector<uint64_t> DurablePublishQueue::pending_sequences_after(uint64_t after, uint64_t through,
                                                                    std::size_t max_records,
                                                                    std::size_t max_bytes) const {
    const auto& q = *impl_;
    std::lock_guard<std::mutex> guard(q.mutex);
    q.ensure_usable();
    return q.select_pending(max_records, max_bytes, after, through);
}

std::vector<DurablePublishEntry> DurablePublishQueue::read_pending_sequences(const std::vector<uint64_t>& sequences) const {
    auto& q = *impl_;
    std::lock_guard<std::mutex> guard(q.mutex);
    q.ensure_usable();
    uint64_t previous = 0;
    for (auto sequence : sequences) {
        if (sequence <= previous || sequence > q.state.written)
            throw std::invalid_argument("publish read requires increasing durable sequences");
        previous = sequence;
    }
    return q.load_pending(sequences);
}

uint64_t DurablePublishQueue::confirm_published(const std::vector<uint64_t>& sequences) {
    auto& q = *impl_;
    std::lock_guard<std::mutex> guard(q.mutex);
    q.ensure_usable();
    for (auto sequence : sequences) {
        if (sequence == 0 || sequence > q.state.written)
            throw std::invalid_argument("publish confirmation outside the durable range");
    }
    auto next = q.state;
    bool changed = false;
    for (auto sequence : sequences) {
        if (sequence > next.published && !next.marked(sequence)) {
            next.mark(sequence);
            changed = true;
        }
    }
    if (!changed) return q.state.published;
    next.advance(next.published);
    q.store_completions(std::move(next));
    for (auto sequence : sequences) {
        if (sequence > q.state.published) q.pending.erase(sequence);
    }
    return q.state.published;
}

void DurablePublishQueue::checkpoint_published(uint64_t sequence) {
    auto& q = *impl_;
    std::lock_guard<std::mutex> guard(q.mutex);
    q.ensure_usable();
    if (sequence < q.state.published || sequence > q.state.written)
        throw std::invalid_argument("publish checkpoint outside the durable range");
    if (sequence == q.state.published) return;
    auto next = q.state;
    next.advance(sequence);
    q.store_completions(std::move(next));
}

std::size_t DurablePublishQueue::reclaim_published_segments() {
    auto& q = *impl_;
    std::lock_guard<std::mutex> guard(q.mutex);
    q.ensure_usable();
    std::size_t removed = 0;
    try {
        // The checkpoint's rename + directory sync completed before any unlink.
        auto first = q.segments.begin();
        while (first != q.segments.end() && first->first != q.state.active_first && first->second.last <= q.state.published) {
            q.remove_file(segment_name(first->first).c_str());
            q.journal_bytes -= first->second.bytes;
            first = q.segments.erase(first);
            ++removed;
        }
        if (removed) q.sync(q.dir.get(), DurablePublishSync::directory);
    } catch (...) {
        q.poisoned = true;
        throw;
    }
    return removed;
}

DurablePublishQueueStatus DurablePublishQueue::status() const {
    const auto& q = *impl_;
    std::lock_guard<std::mutex> guard(q.mutex);
    return {q.state.written, q.state.published, q.journal_bytes, q.segments.size(), q.poisoned};
}

} // namespace mail_system::persist_storage
