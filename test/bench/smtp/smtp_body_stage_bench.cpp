#include "persistence_stage_bench.h"

#include "framework/storage/io_error.h"
#include "framework/storage/local_file_storage_provider.h"
#include "framework/storage/local_file_write_stream.h"
#include "framework/storage/local_storage_runtime.h"
#include "mail_system/back/storage/local_segment_provider.h"

#include <atomic>
#include <cerrno>
#include <deque>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <numeric>
#include <set>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

namespace {
using namespace stage_bench;
using namespace mail_system::storage;
namespace fs = std::filesystem;
using namespace std::chrono_literals;
constexpr unsigned kWindow = 64;

struct Scratch {
    Scratch() {
        const auto* path = std::getenv("AGENT_TMP_ROOT");
        require(path && !fs::is_symlink(fs::symlink_status(path)), "expected an owned worktree scratch root");
        const auto parent = fs::canonical(path);
        auto db = assigned_database();
        require(parent == fs::canonical("/tmp") / ("protorelay_agent_" + db.substr(11)), "unexpected worktree scratch path");
        struct stat st{};
        require(::stat(parent.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == ::getuid(),
                "scratch root must be an owned directory");
        require(fs::space(parent).available >= 128ULL * 1024 * 1024, "not enough scratch disk space");
        auto name = (parent / "body-stage-XXXXXX").string();
        require(::mkdtemp(name.data()) != nullptr, "cannot create scratch fixture");
        root = name;
    }
    ~Scratch() { std::error_code ignored; fs::remove_all(root, ignored); }
    fs::path root;
};

struct Directory {
    explicit Directory(const fs::path& path) : fd(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)) {
        require(fd >= 0, "cannot open directory for sync");
    }
    ~Directory() { ::close(fd); }
    Directory(const Directory&) = delete;
    Directory& operator=(const Directory&) = delete;
    int fd;
};

struct SyncCounts {
    int sync(int fd, bool directory) {
        auto& attempts = directory ? dir_attempts : file_attempts;
        auto& successes = directory ? dirs : files;
        attempts.fetch_add(1, std::memory_order_relaxed);
        const int r = ::fsync(fd);
        if (!r) successes.fetch_add(1, std::memory_order_relaxed);
        return r;
    }
    std::atomic<unsigned> file_attempts{0}, dir_attempts{0}, files{0}, dirs{0};
};

bool sync_directory(int fd, SyncCounts* counts = nullptr) {
    int result;
    do { result = counts ? counts->sync(fd, true) : ::fsync(fd); } while (result != 0 && errno == EINTR);
    return result == 0;
}

struct Completion {
    bool ok;
    Tick done;
    int error;
};
struct Pending {
    unsigned index;
    Tick admitted;
    std::unique_ptr<pr::IWriteStream> stream;
    std::future<Completion> result;
};

std::vector<std::string> bodies(unsigned count, bool mixed) {
    const unsigned sizes[] = {256, 4096, 8192, 12288};
    std::vector<std::string> result;
    result.reserve(count);
    for (unsigned i = 0; i < count; ++i) {
        auto mime = "Subject: fixture " + std::to_string(i) + "\r\nContent-Type: text/plain\r\n\r\n";
        mime.resize(sizes[mixed ? i % 4 : 0] - 2, static_cast<char>('a' + i % 26));
        result.push_back(mime + "\r\n");
    }
    return result;
}

Json run(std::string_view mode, bool mixed, unsigned count, unsigned batch, unsigned rate) {
    Scratch scratch;
    Directory parent(scratch.root.parent_path());
    require(sync_directory(parent.fd), "scratch root sync failed");
    pr::IoError error;
    const bool append = mode == "segment";
    const bool durable_names = mode == "file-dir";
    const auto target = scratch.root / (append ? "segments" : "files");
    fs::create_directory(target);
    Directory directory(target);
    Directory fixture(scratch.root);
    require(sync_directory(fixture.fd), "fixture directory sync failed");
    const auto payloads = bodies(count, mixed);
    const auto bytes = std::accumulate(payloads.begin(), payloads.end(), std::uint64_t{0},
                                       [](auto sum, const auto& data) { return sum + data.size(); });
    auto reader = std::make_shared<pr::storage::LocalFileStorageProvider>();
    SyncCounts counts;
    LocalSegmentStorageConfig segments;
    segments.root = target.string();
    segments.write_smtp = true;
    segments.max_batch_records = batch;
    std::shared_ptr<pr::LocalStorageRuntime> runtime;
    pr::LocalFileWriteStream::Operations file_ops;
    std::unique_ptr<LocalSegmentProvider> writer;
    if (append) {
        LocalSegmentIo io;
        io.sync = [&](int fd, bool dir) { return counts.sync(fd, dir); };
        writer = std::make_unique<LocalSegmentProvider>(reader, segments, io);
        require(writer->ensure_ready(error), "cannot initialize segment writer");
    } else {
        pr::LocalStorageRuntimeConfig config;
        config.max_pending_commits = 128; // The producer itself never submits more than 64.
        runtime = std::make_shared<pr::LocalStorageRuntime>(config);
        file_ops.fsync = [&](int fd) { return counts.sync(fd, false); };
    }

    std::deque<Pending> pending;
    std::vector<std::string> keys(count);
    std::vector<double> service, total;
    const Arrivals arrivals{Clock::now(), rate};
    auto last = arrivals.start;
    auto collect = [&] {
        auto& job = pending.front();
        require(job.result.wait_for(15s) == std::future_status::ready, "storage completion timed out");
        const auto result = job.result.get();
        if (!result.ok) throw std::runtime_error("storage commit failed, errno=" + std::to_string(result.error));
        last = std::max(last, result.done);
        service.push_back(ms(job.admitted, result.done));
        total.push_back(ms(rate ? arrivals.due(job.index) : job.admitted, result.done));
        if (append) keys[job.index] = dynamic_cast<ICommittedMailBodyLocator&>(*job.stream).committed_locator();
        pending.pop_front();
    };
    try {
        for (unsigned i = 0; i < count; ++i) {
            if (pending.size() == kWindow) collect();
            if (rate) std::this_thread::sleep_until(arrivals.due(i));
            const auto admitted = Clock::now();
            std::unique_ptr<pr::IWriteStream> stream;
            if (append) {
                stream = writer->open_write(writer->build_smtp_mail_body_key(i + 1), error);
            } else {
                keys[i] = (target / (std::to_string(i + 1) + ".mime")).string();
                stream = pr::LocalFileWriteStream::open(keys[i], error, runtime, file_ops);
            }
            require(stream && stream->write_at(0, payloads[i].data(), payloads[i].size(), error), "body open/write failed");
            auto completion = std::make_shared<std::promise<Completion>>();
            auto ready = completion->get_future();
            stream->commit_async([&, completion](bool ok, const pr::IoError& e) {
                int code = e.code;
                if (ok && durable_names && !sync_directory(directory.fd, &counts)) {
                    ok = false;
                    code = errno;
                }
                completion->set_value({ok, Clock::now(), code});
            });
            pending.push_back({i, admitted, std::move(stream), std::move(ready)});
        }
        while (!pending.empty()) collect();
    } catch (...) {
        if (writer) writer->close();
        if (runtime) runtime->shutdown();
        throw;
    }
    if (writer) {
        writer->close();
        const auto stats = writer->stats();
        require(stats.records == count && stats.file_syncs == counts.files && stats.dir_syncs == counts.dirs,
                "segment sync counters did not reconcile");
        segments.write_smtp = false;
        writer = std::make_unique<LocalSegmentProvider>(reader, segments);
        require(writer->ensure_ready(error), "cannot reopen segment reader");
    } else {
        runtime->shutdown();
        require(counts.files == count && counts.dirs == (durable_names ? count : 0), "file sync counters did not reconcile");
    }
    std::set<std::string> unique;
    for (unsigned i = 0; i < count; ++i) {
        std::string data;
        require(!keys[i].empty() && unique.insert(keys[i]).second, "missing/duplicate body locator");
        require((writer ? writer->read_all(keys[i], data, error) : reader->read_all(keys[i], data, error)) &&
                data == payloads[i], "body read-back differs from fixture");
    }
    const double elapsed = ms(arrivals.start, last) / 1000.0;
    return {{"mode", mode}, {"mixed", mixed}, {"messages", count}, {"offered_rate", rate}, {"window", kWindow},
            {"batch_limit", batch}, {"segment_wait_ms", append ? segments.batch_wait_ms : 0},
            {"bytes", bytes}, {"verified", unique.size()}, {"elapsed_s", elapsed}, {"messages_per_s", count / elapsed},
            {"file_syncs", counts.files.load()}, {"dir_syncs", counts.dirs.load()},
            {"file_sync_attempts", counts.file_attempts.load()}, {"dir_sync_attempts", counts.dir_attempts.load()},
            {"messages_per_file_sync", double(count) / counts.files.load()},
            {"admit_to_commit", percentiles(std::move(service))}, {"arrival_to_commit", percentiles(std::move(total))}};
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 6) throw std::runtime_error("usage: smtp_body_stage_bench file|file-dir|segment small|mixed count batch rate(0=pre-fed)");
    const std::string_view mode = argv[1], mix = argv[2];
    require((mode == "file" || mode == "file-dir" || mode == "segment") && (mix == "small" || mix == "mixed"),
            "invalid storage mode or workload");
    const auto count = number(argv[3], 1, 4096), batch = number(argv[4], 1, 32);
    const auto rate = number(argv[5], 0, 100'000);
    require((mode == "segment" || batch == 1) && (rate == 0 || rate >= 100), "invalid batch or pacing for storage mode");
    const auto result = run(mode, mix == "mixed", count, batch, rate);
    std::cout << "SMTP_BODY_STAGE " << result.dump() << '\n';
    return 0;
} catch (const std::exception& e) {
    std::cerr << "smtp_body_stage_bench: " << e.what() << '\n';
    return 1;
}
