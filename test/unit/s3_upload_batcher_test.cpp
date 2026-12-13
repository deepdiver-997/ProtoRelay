#ifdef NDEBUG
#undef NDEBUG
#endif
#include "mail_system/back/storage/s3_upload_batcher.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <future>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

using mail_system::storage::S3UploadBatcher;
using pr::IoError;
using namespace std::chrono_literals;

namespace {

template <typename T>
T get(std::future<T>& future) {
    assert(future.wait_for(5s) == std::future_status::ready);
    return future.get();
}

struct Gate {
    std::promise<void> enter_signal;
    std::promise<void> release_signal;
    std::future<void> entered = enter_signal.get_future();
    std::future<void> released = release_signal.get_future();

    void block() {
        enter_signal.set_value();
        get(released);
    }

    void wait() { get(entered); }
    void release() { release_signal.set_value(); }
};

bool success(IoError&) { return true; }

void concurrent_uploads_are_limited_across_requests() {
    Gate first, second;
    std::promise<void> third_started;
    auto started = third_started.get_future();
    std::atomic<int> active{0};
    std::atomic<int> publications{0};
    std::atomic<int> completions{0};
    S3UploadBatcher::Limits limits;
    limits.max_active_uploads = 2;
    limits.max_batch_objects = 2;
    limits.batch_wait = 0ms;
    S3UploadBatcher batcher(limits);

    auto submit = [&](S3UploadBatcher::Operation upload) {
        // Publication observes this flag only after the child operation returns.
        auto settled = std::make_shared<std::atomic<bool>>(false);
        assert(batcher.try_submit({1,
            {[&, upload = std::move(upload), settled](IoError& error) {
                assert(++active <= 2);
                auto ok = upload(error);
                *settled = true;
                --active;
                return ok;
            }},
            [&, settled](IoError&) {
                assert(++active <= 2);
                assert(*settled);
                ++publications;
                --active;
                return true;
            },
            [&](bool ok, const IoError&) { assert(ok); ++completions; }}));
    };

    submit([&](IoError&) { first.block(); return true; });
    submit([&](IoError&) { second.block(); return true; });
    first.wait();
    second.wait();
    assert(active == 2 && publications == 0);
    submit([&](IoError&) { third_started.set_value(); return true; });
    assert(started.wait_for(40ms) == std::future_status::timeout);
    first.release();
    get(started);
    second.release();
    batcher.close();
    assert(active == 0 && publications == 3 && completions == 3);
}

void backpressure_covers_running_and_completing_requests() {
    Gate first, callback, second;
    std::atomic<int> completions{0};
    S3UploadBatcher::Limits limits;
    limits.max_groups = 2;
    limits.max_buffered_bytes = 10;
    limits.max_active_uploads = 1;
    limits.max_batch_objects = 1;
    S3UploadBatcher batcher(limits);
    auto rejected = [](std::size_t bytes) {
        return S3UploadBatcher::Request{bytes, {},
            [](IoError&) { assert(false); return true; },
            [](bool, const IoError&) { assert(false); }};
    };
    assert(!batcher.try_submit(rejected(std::numeric_limits<std::size_t>::max())));
    assert(batcher.try_submit({7, {}, [&](IoError&) { first.block(); return true; },
        [&](bool ok, const IoError&) { assert(ok); callback.block(); ++completions; }}));
    first.wait();
    assert(!batcher.try_submit(rejected(4))); // only the byte limit is exceeded
    assert(batcher.try_submit({3, {}, [&](IoError&) { second.block(); return true; },
        [&](bool ok, const IoError&) { assert(ok); ++completions; }}));
    assert(!batcher.try_submit(rejected(0))); // only the group limit is exceeded
    first.release();
    callback.wait();
    assert(!batcher.try_submit(rejected(0)));
    callback.release();
    second.wait(); // the sole worker has released the first reservation
    assert(batcher.try_submit({7, {}, success,
        [&](bool ok, const IoError&) { assert(ok); ++completions; }}));
    second.release();
    batcher.close();
    assert(completions == 3);
}

void object_threshold_releases_cross_request_batch() {
    std::promise<void> first_done, second_done;
    auto first = first_done.get_future();
    auto second = second_done.get_future();
    S3UploadBatcher::Limits limits;
    limits.max_batch_objects = 2;
    limits.batch_wait = 20s;
    S3UploadBatcher batcher(limits);
    assert(batcher.try_submit({1, {success}, success,
        [&](bool ok, const IoError&) { assert(ok); first_done.set_value(); }}));
    assert(first.wait_for(40ms) == std::future_status::timeout);
    // The no-children publication counts as one initial upload. The publication
    // for the first request then runs without waiting for another batch.
    assert(batcher.try_submit({1, {}, success,
        [&](bool ok, const IoError&) { assert(ok); second_done.set_value(); }}));
    get(first);
    get(second);
    batcher.close();
}

void partial_batch_runs_at_its_deadline() {
    using Clock = std::chrono::steady_clock;
    std::promise<Clock::time_point> started;
    auto time = started.get_future();
    S3UploadBatcher::Limits limits;
    limits.max_batch_objects = 3;
    limits.batch_wait = 100ms;
    S3UploadBatcher batcher(limits);
    const auto before = Clock::now();
    assert(batcher.try_submit({1, {}, [&](IoError&) {
        started.set_value(Clock::now());
        return true;
    }, {}}));
    assert(get(time) - before >= limits.batch_wait);
    batcher.close();
}

void large_request_spans_batches_and_publishes_last() {
    int settled = 0;
    bool published = false;
    bool completed = false;
    S3UploadBatcher::Limits limits;
    limits.max_active_uploads = 1;
    limits.max_batch_objects = 2;
    S3UploadBatcher batcher(limits);
    S3UploadBatcher::Request request;
    request.retained_bytes = 1;
    request.parts.resize(5, [&](IoError&) { ++settled; return true; });
    request.publish = [&](IoError&) { assert(settled == 5); published = true; return true; };
    request.complete = [&](bool ok, const IoError&) { assert(ok && published); completed = true; };
    assert(batcher.try_submit(std::move(request)));
    batcher.close();
    assert(settled == 5 && published && completed);
}

void failed_parts_settle_before_completion_without_poisoning_neighbors() {
    Gate failing, slow;
    std::promise<IoError> failed_done;
    auto failed = failed_done.get_future();
    std::promise<void> other_done;
    auto other = other_done.get_future();
    std::atomic<bool> slow_settled{false};
    S3UploadBatcher::Limits limits;
    limits.max_active_uploads = 2;
    limits.max_batch_objects = 5;
    limits.batch_wait = 20s;
    S3UploadBatcher batcher(limits);
    assert(batcher.try_submit({1, {
        [&](IoError& error) {
            failing.block();
            error = IoError::permanent("child rejected", 403);
            return false;
        },
        [&](IoError&) { slow.block(); slow_settled = true; return true; },
        [](IoError&) { assert(false); return true; }, // never assigned after failure
    }, [](IoError&) { assert(false); return true; }, // manifest must not be published
        [&](bool ok, const IoError& error) {
            assert(!ok && slow_settled);
            failed_done.set_value(error);
        }}));
    // Seal both requests in one batch. Round-robin dispatch leaves the second
    // request's last child queued while the first request's two gates hold.
    assert(batcher.try_submit({1, {success, success}, success,
        [&](bool ok, const IoError&) { assert(ok); other_done.set_value(); }}));
    failing.wait();
    slow.wait();
    assert(other.wait_for(0ms) == std::future_status::timeout);
    failing.release();
    get(other); // a worker saw the failure and still finished mail in the same batch
    assert(failed.wait_for(0ms) == std::future_status::timeout);
    slow.release();
    const auto error = get(failed);
    assert(!error.retryable() && error.code == 403 && error.message == "child rejected");
    batcher.close();
}

void publication_failure_and_throwing_callbacks_do_not_kill_worker() {
    std::promise<IoError> failed_done;
    auto failed = failed_done.get_future();
    std::promise<void> next_done;
    auto next = next_done.get_future();
    S3UploadBatcher::Limits limits;
    limits.max_active_uploads = 1;
    limits.batch_wait = 0ms;
    S3UploadBatcher batcher(limits);
    assert(batcher.try_submit({1, {success},
        [](IoError&) -> bool { throw std::runtime_error("upload failed"); },
        [&](bool ok, const IoError& error) {
            assert(!ok);
            failed_done.set_value(error);
            throw std::runtime_error("callback failed");
        }}));
    const auto error = get(failed);
    assert(error.retryable() && error.message == "upload failed");
    assert(batcher.try_submit({1, {}, success,
        [&](bool ok, const IoError&) { assert(ok); next_done.set_value(); }}));
    get(next);
    batcher.close();
}

void close_flushes_pending_batch_and_drains_callbacks() {
    Gate callback;
    S3UploadBatcher::Limits limits;
    limits.batch_wait = 20s;
    S3UploadBatcher batcher(limits);
    assert(batcher.try_submit({1, {}, success,
        [&](bool ok, const IoError&) { assert(ok); callback.block(); }}));
    auto closed = std::async(std::launch::async, [&] { batcher.close(); });
    callback.wait();
    assert(!batcher.try_submit({1, {}, [](IoError&) { assert(false); return true; },
                                [](bool, const IoError&) { assert(false); }}));
    assert(closed.wait_for(40ms) == std::future_status::timeout);
    callback.release();
    get(closed);
    batcher.close();
}

} // namespace

int main() {
    concurrent_uploads_are_limited_across_requests();
    backpressure_covers_running_and_completing_requests();
    object_threshold_releases_cross_request_batch();
    partial_batch_runs_at_its_deadline();
    large_request_spans_batches_and_publishes_last();
    failed_parts_settle_before_completion_without_poisoning_neighbors();
    publication_failure_and_throwing_callbacks_do_not_kill_worker();
    close_flushes_pending_batch_and_drains_callbacks();
}
