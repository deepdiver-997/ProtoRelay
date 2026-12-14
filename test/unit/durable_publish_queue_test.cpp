#ifdef NDEBUG
#undef NDEBUG
#endif
#include "mail_system/back/persist_storage/durable_publish_queue.h"
#include "test_temp_dir.h"

#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

using namespace mail_system::persist_storage;

namespace {

namespace fs = std::filesystem;
constexpr auto unlimited_bytes = std::numeric_limits<std::size_t>::max();
constexpr auto nonce = "0123456789abcdef0123456789abcdef";
// One default record fits in a segment, but two do not.
constexpr DurablePublishQueueOptions rolling_options{128, 1024, 16};

template <typename Exception = std::exception, typename Fn>
void expect_throws(Fn fn) {
    try {
        fn();
    } catch (const Exception&) {
        return;
    }
    assert(false && "expected an exception");
}

DurablePublishRecord record(std::uint64_t id, std::size_t metadata_size = 3) {
    return {id, "shard-1", "../body.eml", 1, std::string(metadata_size, 'x')};
}

void expect_range(const std::optional<DurablePublishRange>& range,
                  std::uint64_t first, std::uint64_t last) {
    assert(range && range->first == first && range->last == last);
}

void expect_entries(const std::vector<DurablePublishEntry>& entries, std::uint64_t first,
                    const std::vector<DurablePublishRecord>& records) {
    assert(entries.size() == records.size());
    for (std::size_t i = 0; i < records.size(); ++i) {
        const auto& actual = entries[i].record;
        const auto& expected = records[i];
        assert(entries[i].sequence == first + i);
        assert(actual.mail_id == expected.mail_id);
        assert(actual.storage_namespace == expected.storage_namespace);
        assert(actual.body_locator == expected.body_locator);
        assert(actual.metadata_version == expected.metadata_version);
        assert(actual.metadata == expected.metadata);
    }
}

void expect_boundary(const DurablePublishQueue& queue, std::uint64_t written, std::uint64_t published) {
    const auto status = queue.status();
    assert(status.written_through == written && status.published_through == published);
}

void expect_unchanged(const DurablePublishQueue& queue, const DurablePublishQueueStatus& before) {
    const auto after = queue.status();
    assert(after.written_through == before.written_through);
    assert(after.published_through == before.published_through);
    assert(after.journal_bytes == before.journal_bytes);
    assert(after.segments == before.segments);
    assert(!after.poisoned);
}

fs::path segment_path(const fs::path& root, std::uint64_t first) {
    return root / ("publish-" + std::to_string(first) + ".log");
}

std::string read_file(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    assert(file.is_open());
    const std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    assert(!file.bad());
    return bytes;
}

void write_file(const fs::path& path, std::string_view bytes,
                std::ios::openmode mode = std::ios::trunc) {
    std::ofstream file(path, std::ios::binary | mode);
    assert(file.is_open());
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    file.close();
    assert(file);
}

// Write deliberately old or malformed snapshots with a valid CRC32C so the
// tests exercise decoding and boundary checks, not just the checksum guard.
void write_state(const fs::path& path, std::string bytes) {
    uint32_t crc = ~uint32_t{0};
    for (std::size_t i = 0; i < bytes.size() - 4; ++i) {
        crc ^= static_cast<unsigned char>(bytes[i]);
        for (unsigned bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ ((crc & 1) ? 0x82f63b78u : 0u);
    }
    crc = ~crc;
    for (unsigned i = 0; i < 4; ++i) bytes[bytes.size() - 1 - i] = static_cast<char>(crc >> (8 * i));
    write_file(path, bytes);
}

void opaque_locators_limits_and_replay() {
    const test_support::TestTempRoot tmp;
    const DurablePublishRecord split{42, "s3/shard-7", std::string("mail-split-v1/42-") + nonce,
                                     11, std::string("m\0\xff", 3)};
    const DurablePublishRecord local{7, "local-segments",
                                     std::string("local-segment-v1/") + nonce + "/64/120/7", 2, "local"};
    const DurablePublishRecord legacy{99, "files", (tmp.path() / "legacy files" / "99.eml").string(),
                                      9, "legacy"};
    {
        DurablePublishQueue queue(tmp.path());
        expect_boundary(queue, 0, 0);
        assert(queue.read_pending(10, unlimited_bytes).empty());

        auto pending = local;
        pending.body_locator = std::string("local-segment-v1/pending/7/") + nonce;
        const auto before = queue.status();
        expect_throws([&] { queue.append_batch({split, pending}); });
        expect_unchanged(queue, before);
        assert(queue.read_pending(10, unlimited_bytes).empty());

        expect_range(queue.append_batch({split, local, legacy}), 1, 3);
        expect_boundary(queue, 3, 0);
        expect_entries(queue.read_pending(10, unlimited_bytes), 1, {split, local, legacy});
        expect_entries(queue.read_pending(2, unlimited_bytes), 1, {split, local});
        expect_throws<std::length_error>([&] { queue.read_pending(10, 1); });
        expect_throws([&] { queue.checkpoint_published(4); });
        expect_boundary(queue, 3, 0);

        queue.checkpoint_published(1);
        queue.checkpoint_published(1);
        // A stale acknowledgement may be rejected or ignored, but cannot rewind.
        try {
            queue.checkpoint_published(0);
        } catch (const std::exception&) {
        }
        expect_boundary(queue, 3, 1);
        assert(!queue.status().poisoned);
        expect_entries(queue.read_pending(10, unlimited_bytes), 2, {local, legacy});
    }
    {
        DurablePublishQueue queue(tmp.path());
        expect_boundary(queue, 3, 1);
        expect_entries(queue.read_pending(10, unlimited_bytes), 2, {local, legacy});
        expect_range(queue.append_batch({split}), 4, 4);
        queue.checkpoint_published(4);
        assert(queue.read_pending(10, unlimited_bytes).empty());
    }
    DurablePublishQueue queue(tmp.path());
    expect_boundary(queue, 4, 4);
    expect_range(queue.append_batch({legacy}), 5, 5);
    expect_entries(queue.read_pending(10, unlimited_bytes), 5, {legacy});
}

void record_pressure_is_atomic() {
    const test_support::TestTempRoot tmp;
    DurablePublishQueue queue(tmp.path(), {256, 2048, 2});
    const auto a = record(10), b = record(20), c = record(30);
    expect_range(queue.append_batch({a}), 1, 1);
    const auto before = queue.status();
    const auto log = segment_path(tmp.path(), 1);
    const auto confirmed = read_file(log);
    DurablePublishPressure pressure{};
    assert(!queue.append_batch({b, c}, &pressure)); // one free slot is not enough for the batch
    assert(pressure == DurablePublishPressure::record_span);
    expect_unchanged(queue, before);
    assert(read_file(log) == confirmed);
    expect_entries(queue.read_pending(10, unlimited_bytes), 1, {a});
    expect_range(queue.append_batch({b}), 2, 2);
    assert(!queue.append_batch({c}));
    queue.checkpoint_published(1);
    expect_range(queue.append_batch({c}), 3, 3); // a checkpoint alone frees a record slot
    expect_entries(queue.read_pending(10, unlimited_bytes), 2, {b, c});
}

void byte_pressure_rolling_and_reclamation() {
    const test_support::TestTempRoot tmp;
    const auto root = tmp.path() / "journal";
    assert(fs::create_directory(root));
    const auto body = tmp.path() / "body.eml";
    const auto attachment = tmp.path() / "attachment.bin";
    write_file(body, "body contents");
    write_file(attachment, "attachment contents");

    constexpr DurablePublishQueueOptions options{256, 512, 16};
    // These encoded frames exactly fill one segment each, and two fill the journal.
    const auto a = record(10, 194), b = record(20, 194), c = record(30, 194);
    {
        DurablePublishQueue queue(root, options);
        const auto empty = queue.status();
        expect_throws([&] { queue.append_batch({a, b}); }); // oversized batch, not backpressure
        expect_unchanged(queue, empty);
        expect_range(queue.append_batch({a}), 1, 1);
        expect_range(queue.append_batch({b}), 2, 2);
        const auto full = queue.status();
        assert(full.segments == 2 && full.journal_bytes == options.max_journal_bytes);
        assert(fs::exists(segment_path(root, 1)) && fs::exists(segment_path(root, 2)));
        DurablePublishPressure pressure{};
        assert(!queue.append_batch({c}, &pressure));
        assert(pressure == DurablePublishPressure::retained_bytes);
        expect_unchanged(queue, full);
        assert(!fs::exists(segment_path(root, 3)));
        assert(queue.reclaim_published_segments() == 0); // sealed but still unpublished
        expect_entries(queue.read_pending(10, unlimited_bytes), 1, {a, b});

        queue.checkpoint_published(1);
        assert(queue.reclaim_published_segments() == 1);
        assert(!fs::exists(segment_path(root, 1)) && fs::exists(segment_path(root, 2)));
        assert(queue.status().segments == 1 && queue.status().journal_bytes < full.journal_bytes);
        expect_range(queue.append_batch({c}), 3, 3);
        queue.checkpoint_published(3);
        assert(queue.reclaim_published_segments() == 1);
        assert(!fs::exists(segment_path(root, 2)) && fs::exists(segment_path(root, 3)));
        assert(queue.reclaim_published_segments() == 0); // even a fully published current segment stays
    }
    DurablePublishQueue queue(root, options);
    expect_boundary(queue, 3, 3);
    assert(queue.read_pending(10, unlimited_bytes).empty());
    assert(read_file(body) == "body contents" && read_file(attachment) == "attachment contents");
    expect_range(queue.append_batch({a}), 4, 4);
}

void lower_limit_on_reopen_drains_existing_span() {
    const test_support::TestTempRoot tmp;
    const auto a = record(10), b = record(20), c = record(30), d = record(40);
    {
        DurablePublishQueue queue(tmp.path(), {256, 2048, 4});
        expect_range(queue.append_batch({a, b, c}), 1, 3);
        assert(queue.confirm_published({3}) == 0);
    }
    DurablePublishQueue queue(tmp.path(), {256, 2048, 1});
    const auto recovered = queue.status();
    expect_entries(queue.read_pending(10, unlimited_bytes), 1, {a, b});
    assert(!queue.append_batch({d}));
    expect_unchanged(queue, recovered);
    assert(queue.confirm_published({1}) == 1);
    assert(!queue.append_batch({d}));
    assert(queue.confirm_published({2}) == 3);
    expect_range(queue.append_batch({d}), 4, 4);
}

void exclusive_owner_lock() {
    const test_support::TestTempRoot tmp;
    {
        DurablePublishQueue owner(tmp.path());
        expect_throws([&] { DurablePublishQueue contender(tmp.path()); });
        expect_range(owner.append_batch({record(10)}), 1, 1);
    }
    DurablePublishQueue next_owner(tmp.path());
    expect_entries(next_owner.read_pending(10, unlimited_bytes), 1, {record(10)});
}

enum class StateMutation { append, checkpoint, sparse };

void injected_sync_failure(DurablePublishSync failure_at, StateMutation mutation) {
    const test_support::TestTempRoot tmp;
    const auto state = tmp.path() / "publish.state";
    const auto state_tmp = tmp.path() / "publish.state.tmp";
    const auto a = record(10), b = record(20), c = record(30), d = record(40);
    const auto e = record(50), f = record(60);
    std::string old_state;
    bool armed = false;
    bool failed = false;
    bool saw_state_file_sync = false;
    DurablePublishIo io;
    io.sync = [&](int fd, DurablePublishSync kind) {
        if (armed && kind == DurablePublishSync::state_file) {
            assert(fs::exists(state_tmp));
            saw_state_file_sync = true;
        }
        // Ignore any earlier directory sync, before the operation updates state.
        if (armed && kind == failure_at && (kind != DurablePublishSync::directory || saw_state_file_sync)) {
            if (kind == DurablePublishSync::directory) {
                assert(!fs::exists(state_tmp) && read_file(state) != old_state);
            }
            armed = false;
            failed = true;
            errno = EIO;
            return -1;
        }
        return ::fsync(fd);
    };
    {
        DurablePublishQueue owner(tmp.path(), {}, io);
        expect_range(owner.append_batch({a, b, c, d}), 1, 4);
        owner.checkpoint_published(1);
        old_state = read_file(state);
        armed = true;
        expect_throws([&] {
            if (mutation == StateMutation::sparse) owner.confirm_published({4});
            else if (mutation == StateMutation::checkpoint) owner.checkpoint_published(3);
            else owner.append_batch({e, f});
        });
        assert(failed && owner.status().poisoned);
        if (failure_at != DurablePublishSync::directory) assert(read_file(state) == old_state);
        expect_throws([&] { owner.append_batch({a}); });
        expect_throws([&] { owner.checkpoint_published(4); });
        expect_throws([&] { owner.reclaim_published_segments(); });
    }
    DurablePublishQueue recovered(tmp.path());
    const auto status = recovered.status();
    assert(!status.poisoned);
    const bool old_snapshot = read_file(state) == old_state;
    const auto replay = recovered.read_pending(10, unlimited_bytes);
    if (old_snapshot) {
        expect_boundary(recovered, 4, 1);
        expect_entries(replay, 2, {b, c, d});
    } else {
        assert(failure_at == DurablePublishSync::directory);
        if (mutation == StateMutation::sparse) {
            expect_boundary(recovered, 4, 1);
            expect_entries(replay, 2, {b, c});
        } else if (mutation == StateMutation::checkpoint) {
            expect_boundary(recovered, 4, 3);
            expect_entries(replay, 4, {d});
        } else {
            expect_boundary(recovered, 6, 1);
            expect_entries(replay, 2, {b, c, d, e, f});
        }
    }
    expect_range(recovered.append_batch({a}), status.written_through + 1, status.written_through + 1);
}

enum class InterruptedUpdate { rotation, hole_closure };
enum class SurvivingState { old_snapshot, new_snapshot };

void interrupted_state_replacement(InterruptedUpdate update, SurvivingState survives) {
    const test_support::TestTempRoot tmp;
    const auto state = tmp.path() / "publish.state";
    const auto state_tmp = tmp.path() / "publish.state.tmp";
    const auto a = record(10), b = record(20), c = record(30), d = record(40);
    const auto first = segment_path(tmp.path(), 1), second = segment_path(tmp.path(), 2);
    const auto rotated = segment_path(tmp.path(), 4);
    const bool rotation = update == InterruptedUpdate::rotation;
    const bool use_old = survives == SurvivingState::old_snapshot;
    std::string old_state, new_state;
    bool replacing = false;
    DurablePublishIo io;
    io.sync = [&](int fd, DurablePublishSync point) {
        if (point == DurablePublishSync::state_file && !old_state.empty()) replacing = true;
        if (replacing && point == DurablePublishSync::directory) {
            assert(!fs::exists(state_tmp)); // rename happened, directory fsync did not
            new_state = read_file(state);
            assert(new_state != old_state);
            errno = EIO;
            return -1;
        }
        return ::fsync(fd);
    };
    {
        DurablePublishQueue owner(tmp.path(), rolling_options, io);
        expect_range(owner.append_batch({a}), 1, 1);
        expect_range(owner.append_batch({b}), 2, 2);
        expect_range(owner.append_batch({c}), 3, 3);
        assert(owner.confirm_published({2}) == 0); // a hole prevents reclaiming either sealed segment
        old_state = read_file(state);
        expect_throws<std::system_error>([&] {
            if (rotation) owner.append_batch({d});
            else owner.confirm_published({1});
        });
        assert(!new_state.empty() && owner.status().poisoned);
        expect_throws([&] { owner.reclaim_published_segments(); });
        assert(fs::exists(first) && fs::exists(second) && fs::exists(rotated) == rotation);
    }
    // Choose the authoritative snapshot explicitly; reopening in this process
    // would always see the rename and would not exercise the old-state outcome.
    if (use_old) write_file(state, old_state);
    if (!rotation && !use_old) {
        // Even with no cleanup to do, recovery must sync the newly visible
        // checkpoint before it can expose an owner capable of reclaiming.
        bool attempted_sync = false;
        DurablePublishIo recovery_io;
        recovery_io.sync = [&](int fd, DurablePublishSync point) {
            if (point != DurablePublishSync::directory) return ::fsync(fd);
            attempted_sync = true;
            errno = EIO;
            return -1;
        };
        expect_throws<std::system_error>([&] { DurablePublishQueue rejected(tmp.path(), rolling_options, recovery_io); });
        assert(attempted_sync && read_file(state) == new_state);
        assert(fs::exists(first) && fs::exists(second));
    }

    DurablePublishQueue recovered(tmp.path(), rolling_options);
    const auto written = rotation && !use_old ? 4u : 3u;
    const bool has_hole = rotation || use_old;
    expect_boundary(recovered, written, has_hole ? 0 : 2);
    assert(!recovered.status().poisoned && fs::exists(rotated) == (written == 4));
    assert(read_file(state) == (use_old ? old_state : new_state));
    if (has_hole) {
        const auto expected = written == 4 ? std::vector<uint64_t>{1, 3, 4} : std::vector<uint64_t>{1, 3};
        assert(recovered.pending_sequences(10, unlimited_bytes) == expected);
        expect_entries(recovered.read_pending(1, unlimited_bytes), 1, {a});
        assert(recovered.reclaim_published_segments() == 0);
        assert(recovered.confirm_published({1}) == 2); // sequence 2's sparse bit survived
    }
    assert(recovered.reclaim_published_segments() == 2);
    assert(!fs::exists(first) && !fs::exists(second));
    assert(fs::exists(segment_path(tmp.path(), 3)) && recovered.reclaim_published_segments() == 0);
    const auto expected = written == 4 ? std::vector<DurablePublishRecord>{c, d} : std::vector<DurablePublishRecord>{c};
    expect_entries(recovered.read_pending(10, unlimited_bytes), 3, expected);
    expect_range(recovered.append_batch({record(50)}), written + 1, written + 1);
}

void torn_authoritative_files_are_not_recovered_as_uncommitted_data() {
    const test_support::TestTempRoot tmp;
    const auto state = tmp.path() / "publish.state", state_tmp = tmp.path() / "publish.state.tmp";
    const auto sealed = segment_path(tmp.path(), 1), active = segment_path(tmp.path(), 2);
    const auto orphan = segment_path(tmp.path(), 3);
    const auto a = record(10), b = record(20);
    {
        DurablePublishQueue queue(tmp.path(), rolling_options);
        expect_range(queue.append_batch({a}), 1, 1);
        expect_range(queue.append_batch({b}), 2, 2);
    }
    const auto original_state = read_file(state);
    write_file(state_tmp, original_state); // a valid non-authoritative snapshot is not a fallback
    write_file(orphan, "uncommitted segment");
    const std::map<fs::path, std::string> image{{state, original_state}, {state_tmp, original_state},
        {sealed, read_file(sealed)}, {active, read_file(active)}, {orphan, read_file(orphan)}};
    for (const auto& torn : {state, sealed, active}) {
        const auto& bytes = image.at(torn);
        const auto truncated = bytes.substr(0, bytes.size() - 1);
        write_file(torn, truncated);
        expect_throws([&] { DurablePublishQueue rejected(tmp.path(), rolling_options); });
        for (const auto& [path, original] : image) assert(read_file(path) == (path == torn ? truncated : original));
        write_file(torn, bytes);
    }
    DurablePublishQueue recovered(tmp.path(), rolling_options);
    expect_entries(recovered.read_pending(10, unlimited_bytes), 1, {a, b});
    assert(!fs::exists(orphan));
}

void reclaim_directory_sync_failure_recovers_partial_unlinks() {
    const test_support::TestTempRoot tmp;
    const auto first = segment_path(tmp.path(), 1), second = segment_path(tmp.path(), 2);
    const auto third = segment_path(tmp.path(), 3), fourth = segment_path(tmp.path(), 4);
    const auto state = tmp.path() / "publish.state";
    const auto a = record(10), b = record(20), c = record(30), d = record(40);
    std::string second_bytes, checkpoint;
    bool reclaiming = false, failed = false;
    DurablePublishIo io;
    io.sync = [&](int fd, DurablePublishSync point) {
        if (reclaiming && point == DurablePublishSync::directory) {
            assert(!fs::exists(first) && !fs::exists(second));
            assert(fs::exists(third) && fs::exists(fourth));
            failed = true;
            errno = EIO;
            return -1;
        }
        return ::fsync(fd);
    };
    {
        DurablePublishQueue owner(tmp.path(), rolling_options, io);
        expect_range(owner.append_batch({a}), 1, 1);
        expect_range(owner.append_batch({b}), 2, 2);
        expect_range(owner.append_batch({c}), 3, 3);
        expect_range(owner.append_batch({d}), 4, 4);
        assert(owner.confirm_published({1, 2, 4}) == 2);
        second_bytes = read_file(second);
        checkpoint = read_file(state);
        reclaiming = true;
        expect_throws<std::system_error>([&] { owner.reclaim_published_segments(); });
        assert(failed && owner.status().poisoned && read_file(state) == checkpoint);
        expect_throws([&] { owner.read_pending(10, unlimited_bytes); });
        expect_throws([&] { owner.reclaim_published_segments(); });
    }
    write_file(second, second_bytes); // model only the first unlink surviving
    DurablePublishQueue recovered(tmp.path(), rolling_options);
    expect_boundary(recovered, 4, 2);
    assert(!recovered.status().poisoned && recovered.status().segments == 3);
    expect_entries(recovered.read_pending(10, unlimited_bytes), 3, {c});
    assert(recovered.reclaim_published_segments() == 1);
    assert(!fs::exists(first) && !fs::exists(second) && fs::exists(third) && fs::exists(fourth));
    expect_range(recovered.append_batch({record(50)}), 5, 5);
}

void tail_truncation_failure_and_confirmed_corruption() {
    const test_support::TestTempRoot tmp;
    const auto log = segment_path(tmp.path(), 1);
    const auto a = record(10), b = record(20);
    {
        DurablePublishQueue queue(tmp.path());
        expect_range(queue.append_batch({a, b}), 1, 2);
        queue.checkpoint_published(1);
    }
    const auto state = tmp.path() / "publish.state";
    const auto authoritative = read_file(state);
    auto confirmed = read_file(log);
    assert(!confirmed.empty());
    constexpr auto tail = "unconfirmed junk";
    write_file(log, tail, std::ios::app);
    bool failed = false;
    DurablePublishIo io;
    io.sync = [&](int fd, DurablePublishSync point) {
        if (point != DurablePublishSync::segment) return ::fsync(fd);
        assert(read_file(log) == confirmed); // truncation happened, but its sync fails
        failed = true;
        errno = EIO;
        return -1;
    };
    expect_throws<std::system_error>([&] { DurablePublishQueue rejected(tmp.path(), {}, io); });
    assert(failed && read_file(state) == authoritative);
    write_file(log, tail, std::ios::app); // model the truncation not surviving
    {
        DurablePublishQueue queue(tmp.path());
        expect_boundary(queue, 2, 1);
        expect_entries(queue.read_pending(10, unlimited_bytes), 2, {b});
        assert(read_file(log) == confirmed);
    }
    // A byte inside the confirmed EOF must not be discarded as an unconfirmed tail.
    confirmed.back() ^= 1;
    write_file(log, confirmed);
    expect_throws([&] { DurablePublishQueue corrupt(tmp.path()); });
    assert(read_file(log) == confirmed);
}

void new_segment_directory_barrier_precedes_state() {
    const test_support::TestTempRoot tmp;
    const auto a = record(10, 174), b = record(20, 174);
    constexpr DurablePublishQueueOptions options{256, 512, 16};
    std::vector<DurablePublishSync> calls;
    bool reject_next_directory_sync = false;
    DurablePublishIo io;
    io.sync = [&](int fd, DurablePublishSync point) {
        calls.push_back(point);
        if (reject_next_directory_sync && point == DurablePublishSync::directory) {
            reject_next_directory_sync = false;
            errno = EIO;
            return -1;
        }
        return ::fsync(fd);
    };
    {
        DurablePublishQueue queue(tmp.path(), options, io);
        calls.clear();
        expect_range(queue.append_batch({a}), 1, 1);
        assert((calls == std::vector<DurablePublishSync>{DurablePublishSync::segment, DurablePublishSync::directory,
                                                        DurablePublishSync::state_file, DurablePublishSync::directory}));
        const auto old = read_file(tmp.path() / "publish.state");
        reject_next_directory_sync = true;
        expect_throws([&] { queue.append_batch({b}); });
        assert(queue.status().poisoned && fs::exists(segment_path(tmp.path(), 2)));
        assert(read_file(tmp.path() / "publish.state") == old);
    }
    DurablePublishQueue recovered(tmp.path(), options);
    expect_boundary(recovered, 1, 0);
    assert(!fs::exists(segment_path(tmp.path(), 2)));
    expect_range(recovered.append_batch({b}), 2, 2);
    expect_entries(recovered.read_pending(2, unlimited_bytes), 1, {a, b});
}

void missing_unpublished_segment_is_not_a_gap_to_skip() {
    const test_support::TestTempRoot tmp;
    constexpr DurablePublishQueueOptions options{256, 512, 16};
    {
        DurablePublishQueue queue(tmp.path(), options);
        expect_range(queue.append_batch({record(10, 174)}), 1, 1);
        expect_range(queue.append_batch({record(20, 174)}), 2, 2);
    }
    assert(fs::remove(segment_path(tmp.path(), 1)));
    expect_throws([&] { DurablePublishQueue corrupt(tmp.path(), options); });
}

void sparse_confirmations_replay_only_holes() {
    const test_support::TestTempRoot tmp;
    const auto state = tmp.path() / "publish.state";
    constexpr DurablePublishQueueOptions options{220, 4096, 9};
    const std::vector<uint64_t> holes{4, 5, 6, 7, 8};
    std::map<uint64_t, std::string> sink;
    const auto send = [&](uint64_t sequence) { sink.emplace(100 + sequence, record(100 + sequence).metadata); };
    {
        DurablePublishQueue queue(tmp.path(), options);
        expect_range(queue.append_batch({record(101), record(102), record(103)}), 1, 3);
        for (auto seq : {1, 2, 3}) send(seq);
        assert(queue.confirm_published({3, 1, 2}) == 3);
        for (uint64_t seq = 4; seq <= 10; seq += 3)
            expect_range(queue.append_batch({record(100 + seq), record(101 + seq), record(102 + seq)}), seq, seq + 2);
        for (auto seq : {9, 10, 11, 12}) send(seq);
        assert(queue.confirm_published({12, 9, 11, 10}) == 3);
        send(6); // Destination committed this one, but the confirmation did not survive.
        const auto before = read_file(state);
        assert(queue.confirm_published({3, 12, 12, 9}) == 3 && read_file(state) == before);
        expect_throws<std::invalid_argument>([&] { queue.confirm_published({4, 13}); });
        expect_throws<std::invalid_argument>([&] { queue.confirm_published({0}); });
        assert(read_file(state) == before);
        assert(queue.pending_sequences(99, unlimited_bytes) == holes);
        assert(!queue.append_batch({record(113)})); // span stays full even with four sparse completions
        assert(queue.reclaim_published_segments() == 1);
        assert(queue.reclaim_published_segments() == 0 && fs::exists(segment_path(tmp.path(), 10)));
    }
    DurablePublishQueue queue(tmp.path(), options);
    expect_boundary(queue, 12, 3);
    assert(queue.pending_sequences(99, unlimited_bytes) == holes);
    assert((queue.pending_sequences_after(3, 12, 2, unlimited_bytes) == std::vector<uint64_t>{4, 5}));
    assert((queue.pending_sequences_after(5, 7, 99, unlimited_bytes) == std::vector<uint64_t>{6, 7}));
    assert(queue.pending_sequences_after(8, 12, 99, unlimited_bytes).empty());
    assert(queue.pending_sequences_after(6, 6, 99, 1).empty());
    expect_throws<std::length_error>([&] { queue.pending_sequences_after(6, 12, 99, 1); });
    expect_entries(queue.read_pending_sequences({1, 5, 11}), 5, {record(105)});
    expect_throws<std::invalid_argument>([&] { queue.read_pending_sequences({7, 5}); });
    std::vector<uint64_t> checked;
    std::size_t already_committed = 0;
    for (const auto& entry : queue.read_pending(99, unlimited_bytes)) {
        checked.push_back(entry.sequence);
        const auto [it, inserted] = sink.emplace(entry.record.mail_id, entry.record.metadata);
        assert(it->second == entry.record.metadata);
        already_committed += !inserted;
    }
    assert(checked == holes && already_committed == 1 && sink.size() == 12);
    assert(queue.confirm_published(checked) == 12);
    assert(queue.reclaim_published_segments() == 2);
    expect_range(queue.append_batch({record(113)}), 13, 13);
    expect_entries(queue.read_pending(99, unlimited_bytes), 13, {record(113)});
}

void bitmap_rebases_across_bytes() {
    const test_support::TestTempRoot tmp;
    std::vector<DurablePublishRecord> payload;
    for (uint64_t seq = 1; seq <= 70; ++seq) payload.push_back(record(seq));
    std::vector<bool> complete(71);
    for (unsigned round = 0; round != 5; ++round) {
        DurablePublishQueue queue(tmp.path());
        if (round == 0) expect_range(queue.append_batch(payload), 1, 70);
        std::vector<uint64_t> confirm;
        for (uint64_t seq = 1; seq <= 70; ++seq) {
            if ((seq * 13 + 1) % 5 != round) continue;
            confirm.push_back(seq);
            complete[seq] = true;
        }
        // Exercise a full-byte-and-bit shift while higher sparse bits survive.
        if (round == 1) {
            queue.checkpoint_published(19);
            for (uint64_t seq = 1; seq <= 19; ++seq) complete[seq] = true;
        }
        uint64_t contiguous = 0;
        while (contiguous < 70 && complete[contiguous + 1]) ++contiguous;
        assert(queue.confirm_published(confirm) == contiguous);
        std::vector<uint64_t> expected;
        for (uint64_t seq = 1; seq <= 70; ++seq) if (!complete[seq]) expected.push_back(seq);
        assert(queue.pending_sequences(99, unlimited_bytes) == expected);
    }
    DurablePublishQueue queue(tmp.path());
    expect_boundary(queue, 70, 70);
}

void v1_state_migrates_without_rewriting_segments() {
    const test_support::TestTempRoot tmp;
    const auto state = tmp.path() / "publish.state";
    const auto log = segment_path(tmp.path(), 1);
    {
        DurablePublishQueue queue(tmp.path());
        expect_range(queue.append_batch({record(101), record(102), record(103)}), 1, 3);
        queue.checkpoint_published(1);
    }
    const auto before = read_file(log);
    auto old = read_file(state);
    assert(old.size() == 44 && old.substr(0, 8) == "PRPUBS02");
    old[7] = '1';
    write_state(state, old);
    {
        DurablePublishQueue queue(tmp.path());
        expect_entries(queue.read_pending(3, unlimited_bytes), 2, {record(102), record(103)});
        assert(read_file(state).substr(0, 8) == "PRPUBS01"); // no eager migration
        assert(queue.confirm_published({3}) == 1);
        assert(read_file(state).substr(0, 8) == "PRPUBS02" && read_file(log) == before);
    }
    DurablePublishQueue queue(tmp.path());
    expect_entries(queue.read_pending(3, unlimited_bytes), 2, {record(102)});
}

void invalid_bitmap_and_missing_completed_segment() {
    const test_support::TestTempRoot tmp;
    const auto state = tmp.path() / "publish.state";
    constexpr DurablePublishQueueOptions options{256, 1024, 16};
    {
        DurablePublishQueue queue(tmp.path(), options);
        for (uint64_t seq = 1; seq <= 3; ++seq)
            expect_range(queue.append_batch({record(seq, 174)}), seq, seq);
        assert(queue.confirm_published({2}) == 0);
    }
    const auto original = read_file(state);
    assert(original.size() == 45 && original[40] == 2);
    for (char bad : {char(0), char(3), char(0x0a)}) { // trailing zero, unnormalized prefix, beyond written
        auto corrupted = original;
        corrupted[40] = bad;
        write_state(state, corrupted);
        expect_throws([&] { DurablePublishQueue queue(tmp.path(), options); });
    }
    write_file(state, original);
    assert(fs::remove(segment_path(tmp.path(), 2))); // all records in this segment are marked, but above the hole
    expect_throws([&] { DurablePublishQueue queue(tmp.path(), options); });
}

void commit_then_reopen_uses_same_publication_identity() {
    const test_support::TestTempRoot tmp;
    const auto a = record(91), b = record(81);
    // Model a sink whose commits outlive the queue session. The queue doesn't
    // decide application-level idempotence or issue a DB probe for each read.
    std::map<uint64_t, std::string> published;
    {
        DurablePublishQueue queue(tmp.path());
        expect_range(queue.append_batch({a, b}), 1, 2);
        const auto first = queue.read_pending(1, unlimited_bytes).front().record;
        assert(published.emplace(first.mail_id, first.metadata).second);
        // Sink committed, but the process did not checkpoint that result.
    }
    DurablePublishQueue queue(tmp.path());
    const auto replay = queue.read_pending(2, unlimited_bytes);
    expect_entries(replay, 1, {a, b});
    assert(!published.emplace(replay[0].record.mail_id, replay[0].record.metadata).second);
    assert(published.emplace(replay[1].record.mail_id, replay[1].record.metadata).second);
    queue.checkpoint_published(replay.back().sequence);
    assert(queue.read_pending(2, unlimited_bytes).empty() && published.size() == 2);
}

void successful_commit_survives_exit_without_destructor() {
    const test_support::TestTempRoot tmp;
    const auto a = record(10), b = record(20);
    const auto child = ::fork();
    assert(child >= 0);
    if (child == 0) {
        try {
            DurablePublishQueue queue(tmp.path());
            expect_range(queue.append_batch({a, b}), 1, 2);
            queue.checkpoint_published(1);
            ::_exit(0);
        } catch (const std::exception&) {
            ::_exit(1);
        }
    }
    int status = 0;
    pid_t waited;
    do {
        waited = ::waitpid(child, &status, 0);
    } while (waited == -1 && errno == EINTR);
    assert(waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    DurablePublishQueue recovered(tmp.path());
    expect_boundary(recovered, 2, 1);
    expect_entries(recovered.read_pending(10, unlimited_bytes), 2, {b});
    expect_range(recovered.append_batch({a}), 3, 3);
}

} // namespace

int main() {
    opaque_locators_limits_and_replay();
    record_pressure_is_atomic();
    byte_pressure_rolling_and_reclamation();
    lower_limit_on_reopen_drains_existing_span();
    exclusive_owner_lock();
    injected_sync_failure(DurablePublishSync::segment, StateMutation::append);
    injected_sync_failure(DurablePublishSync::state_file, StateMutation::append);
    injected_sync_failure(DurablePublishSync::directory, StateMutation::append);
    injected_sync_failure(DurablePublishSync::state_file, StateMutation::checkpoint);
    injected_sync_failure(DurablePublishSync::directory, StateMutation::checkpoint);
    injected_sync_failure(DurablePublishSync::state_file, StateMutation::sparse);
    injected_sync_failure(DurablePublishSync::directory, StateMutation::sparse);
    for (const auto survives : {SurvivingState::old_snapshot, SurvivingState::new_snapshot}) {
        interrupted_state_replacement(InterruptedUpdate::rotation, survives);
        interrupted_state_replacement(InterruptedUpdate::hole_closure, survives);
    }
    torn_authoritative_files_are_not_recovered_as_uncommitted_data();
    reclaim_directory_sync_failure_recovers_partial_unlinks();
    tail_truncation_failure_and_confirmed_corruption();
    new_segment_directory_barrier_precedes_state();
    missing_unpublished_segment_is_not_a_gap_to_skip();
    sparse_confirmations_replay_only_holes();
    bitmap_rebases_across_bytes();
    v1_state_migrates_without_rewriting_segments();
    invalid_bitmap_and_missing_completed_segment();
    commit_then_reopen_uses_same_publication_identity();
    successful_commit_survives_exit_without_destructor();
}
