#ifdef NDEBUG
#undef NDEBUG
#endif
#include "mail_system/back/storage/local_segment_provider.h"
#include "mail_system/back/storage/mail_body_writer.h"

#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace mail_system::storage;
using namespace std::chrono_literals;
using pr::IoError;
using pr::IWriteStream;

namespace {

namespace fs = std::filesystem;

struct TempRoot {
    TempRoot() {
        auto pattern = (fs::temp_directory_path() / "protorelay-local-segment-test-XXXXXX").string();
        const auto* result = ::mkdtemp(pattern.data());
        assert(result);
        parent = result;
        root = parent / "segments";
    }
    ~TempRoot() { fs::remove_all(parent); }

    LocalSegmentStorageConfig config() const {
        LocalSegmentStorageConfig cfg;
        cfg.root = root.string();
        cfg.write_smtp = true;
        cfg.batch_wait_ms = 0;
        return cfg;
    }

    fs::path parent, root;
};

struct Inner final : pr::storage::IStorageProvider, IMailObjectKeyLayout {
    std::string build_mail_body_key(std::uint64_t id) override { return "legacy/" + std::to_string(id); }
    std::string build_smtp_mail_body_key(std::uint64_t id) override { return "legacy-smtp/" + std::to_string(id); }
    std::string build_attachment_key(std::uint64_t id, const std::string& name) override {
        return "legacy-attachment/" + std::to_string(id) + '/' + name;
    }

    bool ensure_ready(IoError&) override { return true; }
    bool append_binary(const std::string& key, const char* data, std::size_t size, IoError&) override {
        objects[key].append(data, size);
        return true;
    }
    bool remove_object(const std::string& key, IoError&) override {
        ++removes;
        objects.erase(key);
        return true;
    }
    bool read_all(const std::string& key, std::string& data, IoError& error) override {
        ++reads;
        const auto it = objects.find(key);
        if (it == objects.end()) {
            error = IoError::permanent("missing fake legacy object", ENOENT);
            return false;
        }
        data = it->second;
        return true;
    }
    void async_read_all(const std::string& key, ReadAllCallback cb) override {
        ++async_reads;
        IStorageProvider::async_read_all(key, std::move(cb));
    }
    std::unique_ptr<pr::IDownloadStream> open_download(const std::string&, IoError& e) override {
        ++downloads;
        e = IoError::permanent("legacy download path");
        return nullptr;
    }

    std::map<std::string, std::string> objects;
    int reads = 0;
    int removes = 0;
    int async_reads = 0;
    int downloads = 0;
};

template <typename T>
T wait(std::future<T>& result) {
    assert(result.wait_for(5s) == std::future_status::ready);
    return result.get();
}

struct Gate {
    std::promise<void> reached, released;
    std::future<void> arrival = reached.get_future(), proceed = released.get_future();
    void enter() { reached.set_value(); wait(proceed); }
    void wait_until_entered() { wait(arrival); }
    void release() { released.set_value(); }
};

using Result = std::pair<bool, IoError>;

std::future<Result> async(IWriteStream& stream) {
    auto completion = std::make_shared<std::promise<Result>>();
    auto future = completion->get_future();
    stream.commit_async([completion](bool ok, const IoError& error) { completion->set_value({ok, error}); });
    return future;
}

std::unique_ptr<IWriteStream> open(LocalSegmentProvider& provider, std::uint64_t id) {
    IoError error;
    auto stream = provider.open_write(provider.build_smtp_mail_body_key(id), error);
    assert(stream && error.code == 0);
    return stream;
}

std::string committed_key(IWriteStream& stream) {
    return dynamic_cast<ICommittedMailBodyLocator&>(stream).committed_locator();
}

void write(IWriteStream& stream, std::string_view data, std::uint64_t offset = 0) {
    IoError error;
    assert(stream.write_at(offset, data.data(), data.size(), error));
}

std::string commit(LocalSegmentProvider& provider, std::uint64_t id, std::string_view data) {
    IoError error;
    auto stream = open(provider, id);
    write(*stream, data);
    assert(stream->commit(error));
    const auto key = committed_key(*stream);
    assert(is_local_segment_key(key));
    return key;
}

std::string read(LocalSegmentProvider& provider, const std::string& key) {
    IoError error;
    std::string data;
    assert(provider.read_all(key, data, error));
    return data;
}

fs::path segment_file(const TempRoot& tmp, const std::string& key) {
    const auto start = key.find('/') + 1;
    const auto end = key.find('/', start);
    assert(end == start + 32);
    return tmp.root / ("segment-" + key.substr(start, end - start) + ".dat");
}

std::map<fs::path, std::uintmax_t> segment_files(const TempRoot& tmp) {
    std::map<fs::path, std::uintmax_t> files;
    for (const auto& entry : fs::directory_iterator(tmp.root)) {
        if (entry.path().extension() == ".dat") files.emplace(entry.path(), entry.file_size());
    }
    return files;
}

void batch_count_and_publication_barriers() {
    TempRoot tmp;
    Gate file_sync, dir_sync;
    LocalSegmentIo io;
    bool first_file = true;
    io.sync = [&](int fd, bool dir) {
        if (dir) dir_sync.enter();
        else if (std::exchange(first_file, false)) file_sync.enter();
        return ::fsync(fd);
    };
    auto cfg = tmp.config();
    cfg.max_batch_records = 2;
    LocalSegmentProvider provider(std::make_shared<Inner>(), cfg, io);
    IoError error;
    assert(provider.ensure_ready(error));
    auto first = open(provider, 1);
    auto second = open(provider, 2);
    auto third = open(provider, 3);
    auto fourth = open(provider, 4);
    const std::string mime("Subject: raw\r\n\r\n\0binary\xff\r\n", 26);
    write(*first, std::string_view(mime).substr(0, 13));
    write(*first, std::string_view(mime).substr(13), 13);
    write(*second, "two");
    write(*third, "three");
    write(*fourth, "four");

    std::promise<std::function<void()>> posted;
    auto handoff = posted.get_future();
    bool delivered = false;
    first->commit_async_on([&](auto completion) { posted.set_value(std::move(completion)); },
        [&](bool ok, const IoError&) { assert(ok); delivered = true; });
    file_sync.wait_until_entered();
    auto second_done = async(*second);
    auto third_done = async(*third);
    auto fourth_done = async(*fourth);
    fourth.reset(); // the accepted request still owns the MIME and callback
    assert(committed_key(*first).empty() && provider.stats().records == 0);
    assert(handoff.wait_for(0s) == std::future_status::timeout);
    file_sync.release();
    dir_sync.wait_until_entered();
    assert(committed_key(*first).empty() && provider.stats().file_syncs == 0);
    assert(handoff.wait_for(0s) == std::future_status::timeout);
    assert(second_done.wait_for(0s) == std::future_status::timeout);
    dir_sync.release();

    auto completion = wait(handoff);
    const auto first_key = committed_key(*first);
    assert(!first_key.empty() && !delivered);
    completion();
    assert(delivered);
    assert(wait(second_done).first && wait(third_done).first && wait(fourth_done).first);
    assert(read(provider, first_key) == mime);
    assert(read(provider, committed_key(*second)) == "two");
    assert(read(provider, committed_key(*third)) == "three");
    provider.close();
    const auto stats = provider.stats();
    assert(stats.records == 4 && stats.file_syncs == 3 && stats.dir_syncs == 1);
    assert(stats.buffered_bytes == 0 && stats.peak_buffered_bytes <= cfg.max_buffered_bytes);
    assert(segment_files(tmp).size() == 1);
}

void smtp_writer_delivers_final_locator_on_owner_handoff() {
    TempRoot tmp;
    auto inner = std::make_shared<Inner>();
    auto provider = make_local_segment_provider(inner, tmp.config());
    IoError error;
    assert(provider->ensure_ready(error));
    auto writer = MailBodyWriter::open_smtp(provider, 42, {});
    assert(writer->valid() && writer->write("hello", 5, error));

    std::promise<std::function<void()>> posted;
    auto handoff = posted.get_future();
    std::optional<CommittedMailBody> body;
    writer->commit_body_async([&](auto result, const IoError& err) {
        assert(result && err.code == 0 && writer->committed());
        body = std::move(result);
    }, [&](auto completion) { posted.set_value(std::move(completion)); });
    auto completion = wait(handoff);
    assert(!writer->committed() && !body);
    completion();
    assert(body && is_local_segment_key(body->locator) && !is_pending_local_segment_key(body->locator));
    assert(body->requires_provider && body->requires_confirmed_publication);
    assert(!body->skip_read_without_metadata_or_verification);
    assert(read(*provider, body->locator) == "hello" && inner->removes == 0);
    provider->close();
}

void batch_bytes_and_age() {
    TempRoot tmp;
    Gate file_sync;
    LocalSegmentIo io;
    bool first_file = true;
    io.sync = [&](int fd, bool dir) {
        if (!dir && std::exchange(first_file, false)) file_sync.enter();
        return ::fsync(fd);
    };
    auto cfg = tmp.config();
    cfg.max_batch_bytes = 72; // two 32-byte frames with four bytes of payload each
    cfg.batch_wait_ms = 10;
    LocalSegmentProvider provider(std::make_shared<Inner>(), cfg, io);
    IoError error;
    assert(provider.ensure_ready(error));
    auto seed = open(provider, 1), a = open(provider, 2), b = open(provider, 3), c = open(provider, 4);
    write(*seed, "seed");
    write(*a, "aaaa");
    write(*b, "bbbb");
    write(*c, "cccc");
    auto seed_done = async(*seed);
    file_sync.wait_until_entered(); // a lone non-full batch must progress at the age bound
    auto a_done = async(*a), b_done = async(*b), c_done = async(*c);
    file_sync.release();
    assert(wait(seed_done).first && wait(a_done).first && wait(b_done).first && wait(c_done).first);
    provider.close();
    const auto stats = provider.stats();
    assert(stats.records == 4 && stats.file_syncs == 3 && stats.dir_syncs == 1);
}

void rolling_restart_and_legacy_delegation() {
    TempRoot tmp;
    auto inner = std::make_shared<Inner>();
    auto cfg = tmp.config();
    cfg.max_segment_bytes = 71;
    auto writer = make_local_segment_provider(inner, cfg);
    IoError error;
    assert(writer->ensure_ready(error));
    const auto pending = writer->build_smtp_mail_body_key(7);
    assert(is_local_segment_key(pending) && pending != writer->build_smtp_mail_body_key(7));
    assert(!writer->append_binary(pending, "data", 4, error));
    assert(writer->remove_object(pending, error));
    assert(writer->build_mail_body_key(7) == "legacy/7");
    assert(writer->build_attachment_key(7, "name") == "legacy-attachment/7/name");
    assert(writer->append_binary("legacy/7", "old", 3, error));
    const auto first = commit(*writer, 7, "abc");
    const auto second = commit(*writer, 7, "defg");
    const auto third = commit(*writer, std::numeric_limits<std::uint64_t>::max(), "");
    assert(segment_file(tmp, first) == segment_file(tmp, second));
    assert(segment_file(tmp, first) != segment_file(tmp, third));
    assert(writer->stats().dir_syncs == 2);
    assert(writer->remove_object(first, error) && read(*writer, first) == "abc" && inner->removes == 0);

    auto contender = make_local_segment_provider(inner, cfg);
    assert(!contender->ensure_ready(error));
    assert(error.code == EWOULDBLOCK || error.code == EAGAIN);
    auto read_cfg = cfg;
    read_cfg.write_smtp = false;
    read_cfg.max_mail_bytes = 1; // historical reads do not depend on current writer limits
    auto reader = make_local_segment_provider(inner, read_cfg);
    assert(reader->ensure_ready(error));
    assert(reader->build_smtp_mail_body_key(7) == "legacy-smtp/7");
    assert(!reader->open_write(pending, error));
    assert(read(*reader, second) == "defg" && read(*reader, third).empty());
    const auto stream = reader->open_read(first, error);
    assert(stream && stream->view() == "abc");
    auto download = reader->open_download(second, error);
    assert(download && download->size() == 4);
    char chunk[8];
    std::size_t count = 0;
    assert(download->read_at(1, chunk, sizeof(chunk), count, error));
    assert(count == 3 && std::string_view(chunk, count) == "efg");
    assert(download->read_at(4, chunk, sizeof(chunk), count, error) && count == 0);
    std::uint64_t size = 0;
    assert(reader->object_size(second, size, error) && size == 4);
    assert(!reader->open_download("legacy/7", error) && inner->downloads == 1);
    assert(reader->open_read("legacy/7", error)->view() == "old");
    reader->async_read_all("legacy/7", [](bool ok, std::string data, const IoError&) { assert(ok && data == "old"); });
    assert(inner->async_reads == 1);
    assert(reader->remove_object("legacy/7", error) && inner->removes == 1);

    writer->close();
    writer->close();
    assert(!writer->open_write(pending, error));
    assert(contender->ensure_ready(error));
    const auto reopened = commit(*contender, 8, "after restart");
    assert(segment_file(tmp, third) != segment_file(tmp, reopened));
    assert(read(*reader, reopened) == "after restart");
    assert(read(*reader, second) == "defg");
}

void malformed_locators_and_damaged_frames_fail_closed() {
    TempRoot tmp;
    auto inner = std::make_shared<Inner>();
    const auto cfg = tmp.config();
    auto writer = make_local_segment_provider(inner, cfg);
    IoError error;
    assert(writer->ensure_ready(error));
    const auto good = commit(*writer, 1, "first");
    const auto corrupt = commit(*writer, 2, "second");
    const auto torn = commit(*writer, 3, "tail");
    auto invalid_length = corrupt;
    invalid_length.replace(invalid_length.rfind("/6/"), 3, "/5/");
    auto invalid_id = corrupt;
    invalid_id.back() = '1';
    const auto segment = corrupt.substr(0, corrupt.find('/', corrupt.find('/') + 1));
    const auto pending = writer->build_smtp_mail_body_key(3);
    const std::string traversal = "local-segment-v1/../../etc/passwd";
    const std::string oversized = segment + "/18446744073709551615/5/1";
    for (const auto& key : {traversal, oversized, invalid_length, invalid_id, pending}) {
        assert(is_local_segment_key(key));
        std::string out = "unchanged";
        assert(!writer->read_all(key, out, error) && out == "unchanged");
        assert(!writer->open_write(traversal, error));
    }
    assert(!writer->remove_object(traversal, error) && inner->removes == 0 && inner->reads == 0);
    writer->close();

    const auto file = segment_file(tmp, torn);
    assert(file == segment_file(tmp, good));
    const int fd = ::open(file.c_str(), O_WRONLY | O_CLOEXEC);
    assert(fd >= 0);
    assert(::pwrite(fd, "X", 1, 32 + 5 + 32 + 1) == 1); // payload byte, not frame header
    assert(::ftruncate(fd, static_cast<off_t>(fs::file_size(file)) - 1) == 0);
    assert(::close(fd) == 0);
    std::string out;
    std::uint64_t size = 0;
    assert(!writer->read_all(corrupt, out, error) && error.code == EIO);
    assert(!writer->object_size(corrupt, size, error));
    assert(!writer->open_download(corrupt, error));
    assert(!writer->read_all(torn, out, error) && error.code == EIO);
    assert(read(*writer, good) == "first");
}

void bounded_open_and_payload_allocation() {
    TempRoot tmp;
    auto cfg = tmp.config();
    cfg.max_open_streams = 2;
    cfg.max_mail_bytes = 20 * 1024;
    cfg.max_buffered_bytes = 34 * 1024; // room for two blocks including their links
    auto provider = make_local_segment_provider(std::make_shared<Inner>(), cfg);
    IoError error;
    assert(provider->ensure_ready(error));
    auto first = open(*provider, 1), second = open(*provider, 2);
    assert(!provider->open_write(provider->build_smtp_mail_body_key(3), error) && error.retryable());
    const std::string one(16 * 1024, 'a'), two(17 * 1024, 'b'), oversize(21 * 1024, 'c');
    write(*first, one);
    assert(!second->write_at(0, two.data(), two.size(), error) && error.retryable() && error.code == EBUSY);
    auto third = open(*provider, 3);
    write(*third, one);
    assert(provider->stats().buffered_bytes >= one.size() * 2);
    assert(!third->write_at(one.size(), "X", 1, error) && error.code == EBUSY);
    auto fourth = open(*provider, 4);
    assert(!fourth->write_at(0, oversize.data(), oversize.size(), error) && error.code == EFBIG && !error.retryable());
    assert(!fourth->commit(error) && committed_key(*fourth).empty());
    first->abort();
    assert(provider->stats().buffered_bytes == 0);
    assert(provider->stats().peak_buffered_bytes <= cfg.max_buffered_bytes);
    const auto key = commit(*provider, 5, two);
    assert(read(*provider, key) == two && provider->stats().buffered_bytes == 0);
}

void pending_limits_include_inflight(bool by_count) {
    TempRoot tmp;
    Gate fsync_gate;
    auto cfg = tmp.config();
    cfg.max_pending_records = by_count ? 1 : 8;
    cfg.max_pending_bytes = by_count ? 10000 : 75;
    LocalSegmentIo io;
    io.sync = [&](int fd, bool dir) {
        if (!dir) fsync_gate.enter();
        return ::fsync(fd);
    };
    LocalSegmentProvider provider(std::make_shared<Inner>(), cfg, io);
    IoError error;
    assert(provider.ensure_ready(error));
    auto one = open(provider, 1), two = open(provider, 2);
    write(*one, "12345678"); // 40 framed bytes
    write(*two, "abcd"); // 36 framed bytes
    auto accepted = async(*one);
    fsync_gate.wait_until_entered();
    auto rejected = async(*two);
    auto result = wait(rejected);
    assert(!result.first && result.second.retryable() && result.second.code == EBUSY);
    assert(committed_key(*two).empty());
    fsync_gate.release();
    assert(wait(accepted).first);
    assert(provider.stats().records == 1);
    provider.close();
}

enum class Fault { none, short_write, file_sync, directory_sync };

void io_failure_invalidates_batch_and_retires_segment(Fault fault) {
    TempRoot tmp;
    Gate seed_sync;
    auto cfg = tmp.config();
    cfg.max_batch_records = 2;
    if (fault == Fault::directory_sync) cfg.max_segment_bytes = 68;
    std::atomic<Fault> current{Fault::none};
    bool first_file = true, first_directory = true;
    LocalSegmentIo io;
    io.pwrite = [&](int fd, const void* data, std::size_t size, off_t offset) {
        auto expected = Fault::short_write;
        if (current.compare_exchange_strong(expected, Fault::none))
            return ::pwrite(fd, data, size - 1, offset);
        return ::pwrite(fd, data, size, offset);
    };
    io.sync = [&](int fd, bool dir) {
        if (!dir && std::exchange(first_file, false)) {
            seed_sync.enter();
        } else if (!dir || !std::exchange(first_directory, false)) {
            auto expected = dir ? Fault::directory_sync : Fault::file_sync;
            if (current.compare_exchange_strong(expected, Fault::none)) {
                errno = EIO;
                return -1;
            }
        }
        return ::fsync(fd);
    };
    LocalSegmentProvider provider(std::make_shared<Inner>(), cfg, io);
    IoError error;
    assert(provider.ensure_ready(error));
    auto seed = open(provider, 1), a = open(provider, 2), b = open(provider, 3);
    write(*seed, "seed");
    write(*a, "a");
    write(*b, "b");
    auto seed_done = async(*seed);
    seed_sync.wait_until_entered();
    auto a_done = async(*a), b_done = async(*b);
    current = fault;
    seed_sync.release();
    assert(wait(seed_done).first);
    const auto a_result = wait(a_done), b_result = wait(b_done);
    assert(!a_result.first && a_result.second.code == EIO);
    assert(!b_result.first && b_result.second.code == EIO);
    assert(committed_key(*a).empty() && committed_key(*b).empty());
    assert(current == Fault::none);
    const auto before = segment_files(tmp);
    assert(before.size() == (fault == Fault::directory_sync ? 2U : 1U));
    const auto recovery = commit(provider, 4, "retry");
    const auto after = segment_files(tmp);
    assert(after.size() == before.size() + 1 && !before.count(segment_file(tmp, recovery)));
    for (const auto& [path, length] : before) assert(after.at(path) == length);
    assert(read(provider, committed_key(*seed)) == "seed" && read(provider, recovery) == "retry");
    provider.close();
    const auto stats = provider.stats();
    assert(stats.records == 2 && stats.file_syncs == 2 && stats.dir_syncs == 2);
}

void shutdown_drains_and_releases_unsubmitted_buffers() {
    TempRoot tmp;
    Gate fsync_gate;
    auto cfg = tmp.config();
    LocalSegmentIo io;
    bool first_file = true;
    io.sync = [&](int fd, bool dir) {
        if (!dir && std::exchange(first_file, false)) fsync_gate.enter();
        return ::fsync(fd);
    };
    auto inner = std::make_shared<Inner>();
    LocalSegmentProvider provider(inner, cfg, io);
    IoError error;
    assert(provider.ensure_ready(error));
    auto a = open(provider, 1), b = open(provider, 2), c = open(provider, 3);
    write(*a, "a");
    write(*b, "b");
    write(*c, "unsubmitted");
    auto a_done = async(*a);
    fsync_gate.wait_until_entered();
    auto b_done = async(*b);
    auto closed = std::async(std::launch::async, [&] { provider.close(); });
    assert(closed.wait_for(0s) == std::future_status::timeout);
    fsync_gate.release();
    wait(closed);
    assert(wait(a_done).first && wait(b_done).first);
    assert(!c->commit(error) && committed_key(*c).empty());
    assert(provider.stats().buffered_bytes == 0);
    assert(c->write_at(11, "x", 1, error) == false);
    auto successor = make_local_segment_provider(inner, cfg);
    assert(successor->ensure_ready(error));
    assert(read(*successor, committed_key(*a)) == "a");
    assert(read(*successor, committed_key(*b)) == "b");
}

enum class RestartPoint { before_file_sync = 71, before_directory_sync = 72, after_commit = 73 };

void restart_after_interrupted_append(RestartPoint stop) {
    TempRoot tmp;
    auto cfg = tmp.config();
    auto inner = std::make_shared<Inner>();
    IoError error;
    std::string published;
    {
        LocalSegmentProvider original(inner, cfg);
        assert(original.ensure_ready(error));
        published = commit(original, 1, "previously published");
        original.close();
    }

    const auto child = ::fork();
    assert(child >= 0);
    if (child == 0) {
        ::alarm(8);
        IWriteStream* pending = nullptr;
        bool file_synced = false;
        LocalSegmentIo injected;
        injected.sync = [&](int fd, bool directory) -> int {
            if (!pending || !committed_key(*pending).empty()) ::_exit(75);
            if (directory) {
                if (!file_synced) ::_exit(76);
                if (stop == RestartPoint::before_directory_sync) ::_exit(static_cast<int>(stop));
            } else if (stop == RestartPoint::before_file_sync) {
                ::_exit(static_cast<int>(stop));
            }
            const auto result = ::fsync(fd);
            if (!directory && result == 0) file_synced = true;
            return result;
        };
        LocalSegmentProvider writer(inner, cfg, std::move(injected));
        if (!writer.ensure_ready(error)) ::_exit(74);
        auto stream = open(writer, 2);
        pending = stream.get();
        write(*stream, "not published to the database");
        // Exit without destructor/close. Process restart preserves what is
        // visible on this filesystem; it does not simulate power loss.
        if (!stream->commit(error) || !is_local_segment_key(committed_key(*stream))) ::_exit(77);
        ::_exit(stop == RestartPoint::after_commit ? static_cast<int>(stop) : 78);
    }
    int status = 0;
    pid_t waited;
    do { waited = ::waitpid(child, &status, 0); } while (waited == -1 && errno == EINTR);
    assert(waited == child && WIFEXITED(status) && WEXITSTATUS(status) == static_cast<int>(stop));
    const auto old_files = segment_files(tmp);
    assert(old_files.size() == 2);
    LocalSegmentProvider reopened(inner, cfg);
    assert(reopened.ensure_ready(error));
    const auto next = commit(reopened, 3, "new segment");
    const auto files = segment_files(tmp);
    assert(files.size() == 3 && !old_files.count(segment_file(tmp, next)));
    for (const auto& [path, bytes] : old_files) assert(files.at(path) == bytes);
    assert(read(reopened, published) == "previously published" && read(reopened, next) == "new segment");
}

} // namespace

int main() {
    batch_count_and_publication_barriers();
    smtp_writer_delivers_final_locator_on_owner_handoff();
    batch_bytes_and_age();
    rolling_restart_and_legacy_delegation();
    malformed_locators_and_damaged_frames_fail_closed();
    bounded_open_and_payload_allocation();
    pending_limits_include_inflight(true);
    pending_limits_include_inflight(false);
    io_failure_invalidates_batch_and_retires_segment(Fault::short_write);
    io_failure_invalidates_batch_and_retires_segment(Fault::file_sync);
    io_failure_invalidates_batch_and_retires_segment(Fault::directory_sync);
    shutdown_drains_and_releases_unsubmitted_buffers();
    restart_after_interrupted_append(RestartPoint::before_file_sync);
    restart_after_interrupted_append(RestartPoint::before_directory_sync);
    restart_after_interrupted_append(RestartPoint::after_commit);
}
