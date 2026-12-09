#include "mail_system/back/storage/local_segment_provider.h"

#include "framework/log/log_macros.h"

#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <future>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mail_system::storage {
namespace {

using pr::IoError;
using Clock = std::chrono::steady_clock;
constexpr std::string_view kMagic = "PRLSREC1";
constexpr std::uint64_t kHeaderBytes = 32;
constexpr std::uint64_t kMaxRecordBytes = 256ULL * 1024 * 1024; // format limit, independent of writer settings
constexpr std::uint64_t kMaxOffset = std::numeric_limits<off_t>::max();
constexpr std::size_t kBlockBytes = 16 * 1024;
using Header = std::array<char, kHeaderBytes>;

class Fd {
public:
    explicit Fd(int fd = -1) noexcept : fd_(fd) {}
    ~Fd() { reset(); }
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        reset(std::exchange(other.fd_, -1));
        return *this;
    }
    int get() const noexcept { return fd_; }
    explicit operator bool() const noexcept { return fd_ >= 0; }
    void reset(int fd = -1) noexcept {
        if (fd_ >= 0) ::close(fd_);
        fd_ = fd;
    }
private:
    int fd_;
};

std::string nonce() {
    std::array<unsigned char, 16> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1)
        throw std::runtime_error("cannot generate local segment identifier");
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(2 * bytes.size());
    for (auto byte : bytes) {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}

std::string filename(std::string_view id) { return "segment-" + std::string(id) + ".dat"; }

bool valid_nonce(std::string_view token) {
    return token.size() == 32 && std::all_of(token.begin(), token.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

bool uint_token(std::string_view token, std::uint64_t& value) {
    if (token.empty() || token.size() > 20 || (token.size() > 1 && token[0] == '0')) return false;
    auto result = std::from_chars(token.data(), token.data() + token.size(), value);
    return result.ec == std::errc{} && result.ptr == token.data() + token.size();
}

std::string_view take_token(std::string_view& tail) {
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

bool parse_final(std::string_view key, Locator& loc) {
    if (!is_local_segment_key(key) || key.size() > kLocalSegmentKeyPrefix.size() + 32 + 3 * (1 + 20)) return false;
    key.remove_prefix(kLocalSegmentKeyPrefix.size());
    loc.segment_id = take_token(key);
    return valid_nonce(loc.segment_id) && uint_token(take_token(key), loc.offset) &&
        uint_token(take_token(key), loc.length) && uint_token(key, loc.mail_id) &&
        loc.length <= kMaxRecordBytes && loc.offset <= kMaxOffset - kHeaderBytes - loc.length;
}

bool parse_pending(std::string_view key, std::uint64_t& mail_id) {
    if (!is_pending_local_segment_key(key) || key.size() > kLocalSegmentPendingPrefix.size() + 20 + 1 + 32)
        return false;
    key.remove_prefix(kLocalSegmentPendingPrefix.size());
    return uint_token(take_token(key), mail_id) && valid_nonce(key);
}

std::string final_key(std::string_view segment, std::uint64_t offset,
                      std::uint64_t length, std::uint64_t mail_id) {
    return std::string(kLocalSegmentKeyPrefix) + std::string(segment) + '/' + std::to_string(offset) + '/' +
        std::to_string(length) + '/' + std::to_string(mail_id);
}

// Frame v1: magic[8], length:u64be, mail_id:u64be, CRC32C:u32be, zero:u32be,
// then exactly length raw MIME bytes. CRC covers the first 24 bytes and payload.
void put_be(char* dest, std::size_t n, std::uint64_t value) {
    while (n != 0) {
        dest[--n] = static_cast<char>(value & 0xFF);
        value >>= 8;
    }
}

std::uint64_t get_be(const char* src, std::size_t n) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i != n; ++i) value = (value << 8) | static_cast<unsigned char>(src[i]);
    return value;
}

constexpr std::array<std::uint32_t, 256> crc_table() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < table.size(); ++i) {
        auto r = i;
        for (int j = 0; j < 8; ++j) r = (r >> 1) ^ ((r & 1) ? 0x82F63B78U : 0U);
        table[i] = r;
    }
    return table;
}

std::uint32_t update_crc(std::uint32_t crc, const char* data, std::size_t size) {
    static constexpr auto table = crc_table();
    while (size--) crc = table[(crc ^ static_cast<unsigned char>(*data++)) & 0xFF] ^ (crc >> 8);
    return crc;
}

bool pread_exact(int fd, char* dest, std::size_t size, std::uint64_t offset, IoError& error) {
    while (size != 0) {
        auto n = ::pread(fd, dest, size, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            error = IoError::from_errno("read local segment");
            return false;
        }
        if (n == 0) {
            error = IoError::retryable("truncated local segment", EIO);
            return false;
        }
        dest += n;
        size -= static_cast<std::size_t>(n);
        offset += static_cast<std::uint64_t>(n);
    }
    return true;
}

class Record {
public:
    bool open(int root, const std::string& key, IoError& error) {
        Locator loc;
        if (!parse_final(key, loc)) {
            error = IoError::permanent("invalid local segment locator", EINVAL);
            return false;
        }
        if (root < 0) {
            error = IoError::retryable("local segment root is not ready", EBUSY);
            return false;
        }
        fd_.reset(::openat(root, filename(loc.segment_id).c_str(),
                           O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        if (!fd_) {
            error = IoError::from_errno("open local segment");
            return false;
        }
        struct stat statbuf{};
        if (::fstat(fd_.get(), &statbuf) < 0) {
            error = IoError::from_errno("stat local segment");
            return false;
        }
        length = loc.length;
        payload_offset_ = loc.offset + kHeaderBytes;
        if (!S_ISREG(statbuf.st_mode) || statbuf.st_size < 0 ||
            payload_offset_ + length > static_cast<std::uint64_t>(statbuf.st_size)) {
            error = IoError::retryable("invalid or truncated local segment frame", EIO);
            return false;
        }
        if (!pread_exact(fd_.get(), header_.data(), header_.size(), loc.offset, error)) return false;
        if (std::string_view(header_.data(), kMagic.size()) != kMagic ||
            get_be(header_.data() + 8, 8) != length || get_be(header_.data() + 16, 8) != loc.mail_id ||
            get_be(header_.data() + 28, 4) != 0) {
            error = IoError::retryable("local segment frame header does not match locator", EIO);
            return false;
        }
        return true;
    }

    bool verify(char* output, IoError& error) const {
        std::array<char, kBlockBytes> scratch;
        auto crc = update_crc(~std::uint32_t{0}, header_.data(), 24);
        for (std::uint64_t offset = 0; offset < length;) {
            const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(scratch.size(), length - offset));
            char* const dest = output ? output + offset : scratch.data();
            if (!read(offset, dest, count, error)) return false;
            crc = update_crc(crc, dest, count);
            offset += count;
        }
        if (get_be(header_.data() + 24, 4) == ~crc) return true;
        error = IoError::retryable("local segment frame checksum mismatch", EIO);
        return false;
    }

    bool read(std::uint64_t offset, char* output, std::size_t count, IoError& error) const {
        return pread_exact(fd_.get(), output, count, payload_offset_ + offset, error);
    }

    std::uint64_t length = 0;
private:
    Fd fd_;
    Header header_{};
    std::uint64_t payload_offset_ = 0;
};

class Download final : public pr::IDownloadStream {
public:
    explicit Download(Record record) : record_(std::move(record)) {}
    std::uint64_t size() const override { return record_.length; }
    bool read_at(std::uint64_t offset, char* output, std::size_t limit, std::size_t& count,
                 IoError& error) override {
        count = 0;
        error = {};
        if (offset >= size() || limit == 0) return true;
        if (!output) {
            error = IoError::permanent("local segment download requires an output buffer", EINVAL);
            return false;
        }
        // Keep each syscall well below SSIZE_MAX even if given a very large buffer.
        const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(limit, size() - offset));
        if (!record_.read(offset, output, want, error)) return false;
        count = want;
        return true;
    }
private:
    Record record_;
};

struct Block {
    std::array<char, kBlockBytes> data;
    std::unique_ptr<Block> next;
};

enum class Phase { fresh, open, queued, done, discarded };

struct Attempt {
    explicit Attempt(std::uint64_t id) : mail_id(id) {}
    ~Attempt() { clear(); }

    void clear() noexcept {
        // Destroy one block at a time regardless of configured message size.
        while (head) {
            auto next = std::move(head->next);
            head = std::move(next);
        }
        tail = nullptr;
        allocated = 0;
    }

    const std::uint64_t mail_id;
    std::size_t size = 0;
    std::size_t allocated = 0;
    std::unique_ptr<Block> head;
    Block* tail = nullptr;
    Phase phase = Phase::fresh;
    Attempt* prev_open = nullptr;
    Attempt* next_open = nullptr;
    Clock::time_point submitted;
    pr::IWriteStream::CommitCallback callback;
    bool canceled = false;
    std::atomic<bool> published{false};
    std::string key; // immutable after published.store(true)
};

struct Segment {
    Fd fd;
    std::string id;
    std::uint64_t end = 0;
};

int sync_fd(int fd) {
    int rc;
    do { rc = ::fsync(fd); } while (rc < 0 && errno == EINTR);
    return rc;
}

} // namespace

struct LocalSegmentProvider::State : std::enable_shared_from_this<State> {
    struct Stream;
    using Callback = pr::IWriteStream::CommitCallback;
    using Batch = std::vector<std::shared_ptr<Attempt>>;

    State(LocalSegmentStorageConfig settings, LocalSegmentIo hooks)
        : config(std::move(settings)), io(std::move(hooks)),
          batch_cap(std::min(config.max_batch_bytes, config.max_segment_bytes)),
          mail_cap(std::min<std::uint64_t>(config.max_mail_bytes,
              std::min(batch_cap, config.max_pending_bytes) >= kHeaderBytes ?
                  std::min(batch_cap, config.max_pending_bytes) - kHeaderBytes : 0)) {
        while (config.root.size() > 1 && config.root.back() == '/') config.root.pop_back();
        const auto leaf = std::filesystem::path(config.root).filename();
        if (leaf.empty() || leaf == "." || leaf == ".." || config.root.find('\0') != std::string::npos)
            throw std::invalid_argument("local segment storage requires a named root directory");
        if (config.write_smtp && (!config.max_batch_records || config.max_batch_records > 4096 ||
            config.max_segment_bytes > kMaxOffset || config.batch_wait_ms > 1000 ||
            !config.max_mail_bytes || config.max_mail_bytes > kMaxRecordBytes ||
            config.max_buffered_bytes < sizeof(Block) || !config.max_open_streams ||
            !config.max_pending_records || std::min(batch_cap, config.max_pending_bytes) <= kHeaderBytes)) {
            throw std::invalid_argument("invalid local segment writer limits");
        }
    }

    bool initialize(IoError& error) {
        std::lock_guard<std::mutex> guard(mu);
        if (closing) {
            error = IoError::retryable("local segment provider is closed", ECANCELED);
            return false;
        }
        if (root) return true;
        if (!config.write_smtp) {
            root.reset(::open(config.root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            if (root) return true;
            error = IoError::from_errno("open local segment root", config.root);
            return false;
        }
        const std::filesystem::path path(config.root);
        const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
        const auto leaf = path.filename();
        Fd parent_fd(::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (!parent_fd) {
            error = IoError::from_errno("open local segment root parent", parent.string());
            return false;
        }
        if (::mkdirat(parent_fd.get(), leaf.c_str(), 0700) != 0 && errno != EEXIST) {
            error = IoError::from_errno("create local segment root", config.root);
            return false;
        }
        Fd dir(::openat(parent_fd.get(), leaf.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (!dir) {
            error = IoError::from_errno("open local segment root", config.root);
            return false;
        }
        Fd ownership(::openat(dir.get(), ".writer.lock",
                              O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600));
        if (!ownership) {
            error = IoError::from_errno("open local segment writer lock", config.root);
            return false;
        }
        struct stat lock_info{};
        if (::fstat(ownership.get(), &lock_info) < 0) {
            error = IoError::from_errno("stat local segment writer lock", config.root);
            return false;
        }
        if (!S_ISREG(lock_info.st_mode)) {
            error = IoError::permanent("local segment writer lock is not a regular file", EINVAL);
            return false;
        }
        int rc;
        do { rc = ::flock(ownership.get(), LOCK_EX | LOCK_NB); } while (rc < 0 && errno == EINTR);
        if (rc != 0) {
            error = IoError::from_errno("acquire local segment writer lock", config.root);
            return false;
        }
        // Also sync an existing root's parent: a previous provisioning attempt
        // may have failed just after mkdir. Configured ancestors must already exist.
        if (sync_fd(parent_fd.get()) < 0) {
            error = IoError::from_errno("sync local segment root parent", parent.string());
            return false;
        }
        Batch batch;
        batch.reserve(config.max_batch_records);
        root = std::move(dir);
        owner = std::move(ownership);
        try {
            std::thread worker([self = shared_from_this(), batch = std::move(batch)]() mutable {
                self->run(batch);
            });
            // State is held by the worker until it has drained and released the
            // lock. close() waits on the predicate below, except on the worker itself.
            worker.detach();
            worker_running = true;
        } catch (const std::system_error& ex) {
            root.reset();
            owner.reset();
            error = IoError::retryable(ex.what(), ex.code().value());
            return false;
        }
        return true;
    }

    int root_fd() const {
        std::lock_guard<std::mutex> guard(mu);
        return root.get(); // never reset after successful initialization
    }

    void register_open(Attempt& a) noexcept {
        a.phase = Phase::open;
        a.next_open = open_head;
        if (open_head) open_head->prev_open = &a;
        open_head = &a;
        ++open_count;
    }

    void unlink_open(Attempt& a) noexcept {
        if (a.prev_open) a.prev_open->next_open = a.next_open;
        else open_head = a.next_open;
        if (a.next_open) a.next_open->prev_open = a.prev_open;
        a.prev_open = a.next_open = nullptr;
    }

    void free_buffer(Attempt& a) noexcept {
        counters.buffered_bytes -= a.allocated;
        a.clear();
    }

    void discard_open(Attempt& a) noexcept {
        unlink_open(a);
        free_buffer(a);
        --open_count;
        a.phase = Phase::discarded;
    }

    bool buffer(Attempt& a, std::uint64_t offset, const char* data, std::size_t size, IoError& error) {
        std::lock_guard<std::mutex> guard(mu);
        if (closing || a.phase != Phase::open) {
            error = IoError::retryable("local segment stream is not writable", ECANCELED);
            return false;
        }
        if (offset != a.size || (size && !data)) {
            discard_open(a);
            error = IoError::permanent("invalid local segment stream write", EINVAL);
            return false;
        }
        if (size > mail_cap - a.size) {
            discard_open(a);
            error = IoError::permanent("local segment mail size limit exceeded", EFBIG);
            return false;
        }
        const auto need_blocks = ((a.size + size + kBlockBytes - 1) / kBlockBytes) -
            a.allocated / sizeof(Block);
        if (need_blocks > (config.max_buffered_bytes - counters.buffered_bytes) / sizeof(Block)) {
            discard_open(a);
            error = IoError::retryable("local segment buffer budget exhausted", EBUSY);
            return false;
        }
        try {
            while (size) {
                const auto in_block = a.size % kBlockBytes;
                if (in_block == 0) {
                    std::unique_ptr<Block> block(new Block);
                    auto* const tail = block.get();
                    if (a.tail) a.tail->next = std::move(block);
                    else a.head = std::move(block);
                    a.tail = tail;
                    a.allocated += sizeof(Block);
                    counters.buffered_bytes += sizeof(Block);
                    counters.peak_buffered_bytes = std::max(counters.peak_buffered_bytes, counters.buffered_bytes);
                }
                const auto copied = std::min(size, kBlockBytes - in_block);
                std::memcpy(a.tail->data.data() + in_block, data, copied);
                data += copied;
                size -= copied;
                a.size += copied;
            }
        } catch (const std::bad_alloc&) {
            discard_open(a);
            error = IoError::retryable("cannot allocate local segment buffer", ENOMEM);
            return false;
        }
        error = {};
        return true;
    }

    bool submit(const std::shared_ptr<Attempt>& a, Callback& cb, bool synchronous, IoError& error) {
        std::lock_guard<std::mutex> guard(mu);
        if (synchronous && worker_id == std::this_thread::get_id()) {
            error = IoError::retryable("cannot wait for a commit on the local segment writer", EDEADLK);
            return false;
        }
        if (closing || !worker_running || a->phase != Phase::open) {
            error = IoError::retryable("local segment commit unavailable", ECANCELED);
            return false;
        }
        const auto bytes = kHeaderBytes + a->size;
        if (pending_records >= config.max_pending_records || bytes > config.max_pending_bytes - pending_bytes) {
            discard_open(*a);
            error = IoError::retryable("local segment commit queue is full", EBUSY);
            return false;
        }
        try {
            queue.push_back(a);
        } catch (const std::bad_alloc&) {
            discard_open(*a);
            error = IoError::retryable("cannot enqueue local segment commit", ENOMEM);
            return false;
        }
        unlink_open(*a);
        a->phase = Phase::queued;
        a->callback = std::move(cb);
        a->submitted = Clock::now();
        ++pending_records;
        pending_bytes += bytes;
        cv.notify_one();
        return true;
    }

    void discard(Attempt& a, bool explicit_abort) noexcept {
        std::lock_guard<std::mutex> guard(mu);
        if (a.phase == Phase::open) discard_open(a);
        else if (a.phase == Phase::queued && explicit_abort) a.canceled = true;
    }

    void close() noexcept {
        std::unique_lock<std::mutex> lock(mu);
        closing = true;
        while (open_head) discard_open(*open_head);
        cv.notify_all();
        if (worker_id != std::this_thread::get_id()) cv.wait(lock, [&] { return !worker_running; });
    }

    bool take_batch(Batch& batch, std::uint64_t& bytes) {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return closing || !queue.empty(); });
        if (queue.empty()) return false;
        const auto deadline = queue.front()->submitted + std::chrono::milliseconds(config.batch_wait_ms);
        for (;;) {
            bytes = 0;
            std::size_t count = 0;
            while (count < queue.size() && count < config.max_batch_records) {
                const auto next = kHeaderBytes + queue[count]->size;
                if (next > batch_cap - bytes) break;
                bytes += next;
                ++count;
            }
            if (closing || Clock::now() >= deadline || count < queue.size() ||
                count == config.max_batch_records || bytes == batch_cap) {
                for (std::size_t i = 0; i < count; ++i) {
                    batch.push_back(std::move(queue.front()));
                    queue.pop_front();
                }
                return true;
            }
            cv.wait_until(lock, deadline);
        }
    }

    bool new_segment(Segment& segment, IoError& error) {
        segment.fd.reset();
        segment.end = 0;
        for (int attempt = 0; attempt < 8; ++attempt) {
            segment.id = nonce();
            segment.fd.reset(::openat(root.get(), filename(segment.id).c_str(),
                                      O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
            if (segment.fd) return true;
            if (errno != EEXIST) break;
        }
        error = IoError::from_errno("create local segment", config.root);
        return false;
    }

    bool write_once(int fd, const void* data, std::size_t size, std::uint64_t offset, IoError& error) {
        ssize_t result;
        do {
            result = io.pwrite ? io.pwrite(fd, data, size, static_cast<off_t>(offset)) :
                ::pwrite(fd, data, size, static_cast<off_t>(offset));
        } while (result < 0 && errno == EINTR);
        if (result == static_cast<ssize_t>(size)) return true;
        error = result < 0 ? IoError::from_errno("write local segment frame") :
            IoError::retryable("short local segment frame write", EIO);
        return false;
    }

    bool sync(int fd, bool directory, IoError& error) {
        int rc;
        do { rc = io.sync ? io.sync(fd, directory) : ::fsync(fd); } while (rc < 0 && errno == EINTR);
        if (rc == 0) return true;
        error = IoError::from_errno(directory ? "sync local segment directory" : "sync local segment data");
        return false;
    }

    bool persist(Segment& segment, const Batch& batch, std::uint64_t bytes,
                 bool& created, IoError& error) {
        created = !segment.fd || bytes > config.max_segment_bytes - segment.end;
        if (created && !new_segment(segment, error)) return false;
        auto offset = segment.end;
        for (const auto& a : batch) {
            Header header{};
            std::memcpy(header.data(), kMagic.data(), kMagic.size());
            put_be(header.data() + 8, 8, a->size);
            put_be(header.data() + 16, 8, a->mail_id);
            auto crc = update_crc(~std::uint32_t{0}, header.data(), 24);
            auto left = a->size;
            for (auto* block = a->head.get(); block; block = block->next.get()) {
                const auto n = std::min(left, kBlockBytes);
                crc = update_crc(crc, block->data.data(), n);
                left -= n;
            }
            put_be(header.data() + 24, 4, ~crc);
            a->key = final_key(segment.id, offset, a->size, a->mail_id);
            if (!write_once(segment.fd.get(), header.data(), header.size(), offset, error)) return false;
            offset += header.size();
            left = a->size;
            for (auto* block = a->head.get(); block; block = block->next.get()) {
                const auto n = std::min(left, kBlockBytes);
                if (!write_once(segment.fd.get(), block->data.data(), n, offset, error)) return false;
                offset += n;
                left -= n;
            }
        }
        if (!sync(segment.fd.get(), false, error) || (created && !sync(root.get(), true, error))) return false;
        segment.end = offset;
        return true;
    }

    void run(Batch& batch) noexcept {
        {
            std::lock_guard<std::mutex> guard(mu);
            worker_id = std::this_thread::get_id();
        }
        Segment segment;
        std::uint64_t bytes = 0;
        while (take_batch(batch, bytes)) {
            bool created = false;
            bool ok = false;
            IoError error;
            try {
                ok = persist(segment, batch, bytes, created, error);
            } catch (...) {
                error.code = EIO;
            }
            // Do not truncate, unlink or ever append to a poisoned segment.
            if (!ok) segment.fd.reset();
            {
                std::lock_guard<std::mutex> guard(mu);
                if (ok) {
                    ++counters.file_syncs;
                    if (created) ++counters.dir_syncs;
                }
                pending_bytes -= bytes;
                pending_records -= batch.size();
                open_count -= batch.size();
                for (const auto& a : batch) {
                    free_buffer(*a);
                    a->phase = Phase::done;
                    if (ok && !a->canceled) {
                        ++counters.records;
                        a->published.store(true, std::memory_order_release);
                    }
                }
            }
            for (const auto& a : batch) {
                auto cb = std::move(a->callback);
                try {
                    if (cb) {
                        if (a->canceled) cb(false, IoError::retryable("local segment commit canceled", ECANCELED));
                        else cb(ok, error);
                    }
                } catch (...) {
                    // A completion must not prevent remaining commits from draining.
                }
            }
            batch.clear();
        }
        segment.fd.reset();
        std::lock_guard<std::mutex> guard(mu);
        owner.reset();
        try {
            LOG_SERVER_INFO("Local segment stats records={} file_syncs={} dir_syncs={} peak_buffered_bytes={}",
                            counters.records, counters.file_syncs, counters.dir_syncs, counters.peak_buffered_bytes);
        } catch (...) {
            // Shutdown must release ownership even if logging is unavailable.
        }
        worker_running = false;
        worker_id = {};
        cv.notify_all();
    }

    LocalSegmentStorageConfig config;
    LocalSegmentIo io;
    const std::uint64_t batch_cap;
    const std::uint64_t mail_cap;
    mutable std::mutex mu;
    std::condition_variable cv;
    bool closing = false;
    bool worker_running = false;
    std::thread::id worker_id;
    Fd root;
    Fd owner;
    Attempt* open_head = nullptr;
    std::size_t open_count = 0;
    std::size_t pending_records = 0;
    std::uint64_t pending_bytes = 0;
    std::deque<std::shared_ptr<Attempt>> queue;
    LocalSegmentStats counters;
};

struct LocalSegmentProvider::State::Stream final : pr::IWriteStream, ILocalSegmentCommittedKey {
    Stream(std::weak_ptr<State> state, std::uint64_t mail_id)
        : state_(std::move(state)), attempt_(std::make_shared<Attempt>(mail_id)) {}

    ~Stream() override {
        // Once accepted, the commit owns its state independently of this handle.
        if (auto state = state_.lock()) state->discard(*attempt_, false);
    }

    bool write_at(std::uint64_t offset, const char* data, std::size_t size, IoError& error) override {
        if (auto state = state_.lock()) return state->buffer(*attempt_, offset, data, size, error);
        error = IoError::retryable("local segment writer no longer exists", ECANCELED);
        return false;
    }

    bool commit(IoError& error) override {
        if (attempt_->published.load(std::memory_order_acquire)) {
            error = {};
            return true;
        }
        auto state = state_.lock();
        if (!state) {
            error = IoError::retryable("local segment writer no longer exists", ECANCELED);
            return false;
        }
        using Result = std::pair<bool, IoError>;
        auto completed = std::make_shared<std::promise<Result>>();
        auto done = completed->get_future();
        CommitCallback cb = [completed](bool ok, const IoError& err) {
            Result result;
            result.first = ok;
            try { result.second = err; }
            catch (...) { result.first = false; result.second.code = ENOMEM; }
            completed->set_value(std::move(result));
        };
        if (!state->submit(attempt_, cb, true, error)) return false;
        auto result = done.get();
        error = std::move(result.second);
        return result.first;
    }

    void commit_async(CommitCallback cb) override {
        if (attempt_->published.load(std::memory_order_acquire)) {
            if (cb) cb(true, {});
            return;
        }
        IoError error;
        if (auto state = state_.lock()) {
            if (state->submit(attempt_, cb, false, error)) return;
        } else {
            error = IoError::retryable("local segment writer no longer exists", ECANCELED);
        }
        if (cb) cb(false, error);
    }

    void abort() noexcept override {
        if (auto state = state_.lock()) state->discard(*attempt_, true);
    }

    std::string committed_key() const override {
        if (!attempt_->published.load(std::memory_order_acquire)) return {};
        return attempt_->key;
    }

    std::weak_ptr<State> state_;
    std::shared_ptr<Attempt> attempt_;
};

LocalSegmentProvider::LocalSegmentProvider(std::shared_ptr<pr::storage::IStorageProvider> inner,
                                           const LocalSegmentStorageConfig& config, LocalSegmentIo io)
    : inner_(std::move(inner)), state_(std::make_shared<State>(config, std::move(io))) {
    if (!inner_) throw std::invalid_argument("local segment provider requires an inner storage provider");
}

LocalSegmentProvider::~LocalSegmentProvider() { close(); }
void LocalSegmentProvider::close() noexcept { state_->close(); }

LocalSegmentStats LocalSegmentProvider::stats() const {
    std::lock_guard<std::mutex> guard(state_->mu);
    return state_->counters;
}

std::string LocalSegmentProvider::build_mail_body_key(std::uint64_t id) {
    return storage::build_mail_body_key(inner_, id);
}

std::string LocalSegmentProvider::build_smtp_mail_body_key(std::uint64_t id) {
    if (state_->config.write_smtp) return std::string(kLocalSegmentPendingPrefix) + std::to_string(id) + '/' + nonce();
    auto* layout = dynamic_cast<IMailObjectKeyLayout*>(inner_.get());
    if (!layout) throw std::logic_error("inner provider does not implement mail object key layout");
    return layout->build_smtp_mail_body_key(id);
}

std::string LocalSegmentProvider::build_attachment_key(std::uint64_t id, const std::string& name) {
    return storage::build_attachment_key(inner_, id, name);
}

bool LocalSegmentProvider::ensure_ready(IoError& error) {
    error = {};
    return inner_->ensure_ready(error) && state_->initialize(error);
}

bool LocalSegmentProvider::load_metadata(const std::string& key, const std::string& name, std::string& value) {
    // Segment locators (including provisional or malformed ones) are not paths.
    if (!is_local_segment_key(key)) {
        if (auto* cache = dynamic_cast<pr::storage::IObjectMetadataCache*>(inner_.get()))
            return cache->load_metadata(key, name, value);
    }
    value.clear();
    return false;
}

bool LocalSegmentProvider::save_metadata(const std::string& key, const std::string& name,
                                         const std::string& value) {
    if (is_local_segment_key(key)) return false;
    auto* cache = dynamic_cast<pr::storage::IObjectMetadataCache*>(inner_.get());
    return cache && cache->save_metadata(key, name, value);
}

bool LocalSegmentProvider::append_binary(const std::string& key, const char* data, std::size_t size, IoError& error) {
    if (!is_local_segment_key(key)) return inner_->append_binary(key, data, size, error);
    error = IoError::permanent("local segment writes require a provisional write stream", EINVAL);
    return false;
}

bool LocalSegmentProvider::remove_object(const std::string& key, IoError& error) {
    if (!is_local_segment_key(key)) return inner_->remove_object(key, error);
    Locator loc;
    std::uint64_t mail_id = 0;
    if (!parse_pending(key, mail_id) && !parse_final(key, loc)) {
        error = IoError::permanent("invalid local segment key", EINVAL);
        return false;
    }
    // Metadata controls visibility. Retain all frames (and any orphaned tails).
    error = {};
    return true;
}

std::unique_ptr<pr::IWriteStream> LocalSegmentProvider::open_write(const std::string& key, IoError& error) {
    if (!is_local_segment_key(key)) return inner_->open_write(key, error);
    std::uint64_t mail_id = 0;
    if (!parse_pending(key, mail_id) || !state_->config.write_smtp) {
        error = IoError::permanent("local segment writes require an enabled provisional key", EINVAL);
        return nullptr;
    }
    std::lock_guard<std::mutex> guard(state_->mu);
    if (state_->closing || !state_->worker_running || state_->open_count >= state_->config.max_open_streams) {
        error = IoError::retryable("local segment stream admission is full or closed", EBUSY);
        return nullptr;
    }
    auto stream = std::make_unique<State::Stream>(state_, mail_id);
    state_->register_open(*stream->attempt_);
    error = {};
    return stream;
}

bool LocalSegmentProvider::read_all(const std::string& key, std::string& out, IoError& error) {
    if (!is_local_segment_key(key)) return inner_->read_all(key, out, error);
    error = {};
    Record record;
    if (!record.open(state_->root_fd(), key, error)) return false;
    std::string data(static_cast<std::size_t>(record.length), '\0');
    if (!record.verify(data.data(), error)) return false;
    out = std::move(data);
    return true;
}

std::unique_ptr<pr::IReadStream> LocalSegmentProvider::open_read(const std::string& key, IoError& error) {
    if (!is_local_segment_key(key)) return inner_->open_read(key, error);
    return IStorageProvider::open_read(key, error);
}

std::unique_ptr<pr::IDownloadStream> LocalSegmentProvider::open_download(const std::string& key, IoError& error) {
    if (!is_local_segment_key(key)) return inner_->open_download(key, error);
    error = {};
    Record record;
    if (!record.open(state_->root_fd(), key, error) || !record.verify(nullptr, error)) return nullptr;
    return std::make_unique<Download>(std::move(record));
}

bool LocalSegmentProvider::object_size(const std::string& key, std::uint64_t& size, IoError& error) {
    if (!is_local_segment_key(key)) return inner_->object_size(key, size, error);
    error = {};
    Record record;
    if (!record.open(state_->root_fd(), key, error) || !record.verify(nullptr, error)) return false;
    size = record.length;
    return true;
}

void LocalSegmentProvider::async_open_read(const std::string& key, OpenReadCallback cb) {
    if (!is_local_segment_key(key)) inner_->async_open_read(key, std::move(cb));
    else IStorageProvider::async_open_read(key, std::move(cb));
}

void LocalSegmentProvider::async_read_all(const std::string& key, ReadAllCallback cb) {
    if (!is_local_segment_key(key)) inner_->async_read_all(key, std::move(cb));
    else IStorageProvider::async_read_all(key, std::move(cb));
}

void LocalSegmentProvider::async_object_size(const std::string& key, ObjectSizeCallback cb) {
    if (!is_local_segment_key(key)) inner_->async_object_size(key, std::move(cb));
    else IStorageProvider::async_object_size(key, std::move(cb));
}

std::shared_ptr<LocalSegmentProvider> make_local_segment_provider(
    std::shared_ptr<pr::storage::IStorageProvider> inner, const LocalSegmentStorageConfig& config) {
    return std::make_shared<LocalSegmentProvider>(std::move(inner), config);
}

} // namespace mail_system::storage
