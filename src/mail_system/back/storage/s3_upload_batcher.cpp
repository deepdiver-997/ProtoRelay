#include "mail_system/back/storage/s3_upload_batcher.h"

#include <algorithm>
#include <condition_variable>
#include <exception>
#include <list>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

namespace mail_system::storage {

class S3UploadBatcher::Impl {
    using Clock = std::chrono::steady_clock;

    struct Group {
        Group(Request&& value, Clock::time_point wait_until)
            : request(std::move(value)), deadline(wait_until) {}

        // A publication with no children participates in the initial batch.
        std::size_t initial_count() const {
            return std::max(std::size_t{1}, request.parts.size());
        }

        Request request;
        Clock::time_point deadline;
        std::size_t next_initial = 0;
        std::size_t sealed_initial = 0;
        std::size_t running = 0;
        bool publish_started = false;
        bool failed = false;
        IoError first_error;
    };

    using Groups = std::list<Group>;
    struct Job {
        Groups::iterator group;
        bool publish;
        Operation run;
    };

public:
    explicit Impl(Limits limits) : limits_(limits) {
        if (!limits_.max_groups || !limits_.max_active_uploads || !limits_.max_batch_objects ||
            limits_.batch_wait.count() < 0) {
            throw std::invalid_argument("S3UploadBatcher: invalid limits");
        }
        workers_.reserve(limits_.max_active_uploads);
        try {
            for (std::size_t i = 0; i < limits_.max_active_uploads; ++i) {
                workers_.emplace_back([this] { run_worker(); });
            }
        } catch (...) {
            close();
            throw;
        }
    }

    bool try_submit(Request&& request) {
        if (!request.publish || std::any_of(request.parts.begin(), request.parts.end(),
                                            [](const Operation& part) { return !part; })) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closing_ || group_count_ >= limits_.max_groups ||
                request.retained_bytes > limits_.max_buffered_bytes - retained_bytes_) {
                return false;
            }
            groups_.emplace_back(std::move(request), batch_deadline());
            ++group_count_;
            retained_bytes_ += groups_.back().request.retained_bytes;
        }
        changed_.notify_all();
        return true;
    }

    void close() {
        if (worker_owner_ == this) {
            throw std::logic_error("S3UploadBatcher: close requires an owner thread");
        }
        std::lock_guard<std::mutex> owner(close_mutex_);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closing_ = true;
        }
        changed_.notify_all();
        for (auto& worker : workers_) worker.join();
        workers_.clear();
    }

private:
    Clock::time_point batch_deadline() const {
        const auto max_wait = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::duration::max());
        if (limits_.batch_wait > max_wait) return Clock::time_point::max();
        const auto wait = std::chrono::duration_cast<Clock::duration>(limits_.batch_wait);
        const auto now = Clock::now();
        return now > Clock::time_point::max() - wait ? Clock::time_point::max() : now + wait;
    }

    // Called under mutex_. The deadline belongs to the oldest eligible request,
    // not the last admission, so continuing arrivals cannot delay a partial batch.
    bool seal_batch(std::optional<Clock::time_point>& deadline) {
        std::size_t objects = 0;
        for (const auto& group : groups_) {
            if (group.failed || group.next_initial == group.initial_count()) continue;
            objects += std::min(group.initial_count() - group.next_initial,
                                limits_.max_batch_objects - objects);
            if (!deadline || group.deadline < *deadline) deadline = group.deadline;
            if (objects == limits_.max_batch_objects) break;
        }
        if (!objects || (!closing_ && objects < limits_.max_batch_objects &&
                         Clock::now() < *deadline)) {
            return false;
        }
        // Seal membership before dispatch; a later admission cannot take one of
        // these slots. Store ranges in the groups, not in an extra per-part queue.
        for (auto& group : groups_) {
            if (group.failed) continue;
            const auto take = std::min(group.initial_count() - group.next_initial, objects);
            group.sealed_initial = group.next_initial + take;
            objects -= take;
            if (!objects) break;
        }
        return true;
    }

    std::optional<Job> start_initial_job() {
        for (auto it = groups_.begin(); it != groups_.end(); ++it) {
            auto& group = *it;
            if (group.failed || group.next_initial == group.sealed_initial) continue;
            const auto index = group.next_initial++;
            ++group.running;
            // Rotate a dispatched group so large requests cannot monopolize the
            // front of subsequent batches, and interleave the sealed groups.
            groups_.splice(groups_.end(), groups_, it);
            if (group.request.parts.empty()) {
                group.publish_started = true;
                return Job{it, true, std::move(group.request.publish)};
            }
            return Job{it, false, std::move(group.request.parts[index])};
        }
        return std::nullopt;
    }

    std::optional<Job> wait_for_job() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!closing_ || !groups_.empty()) {
            // A successful first phase unblocks publication immediately, without
            // waiting for another batch or for unrelated mail to finish.
            for (auto it = groups_.begin(); it != groups_.end(); ++it) {
                auto& group = *it;
                if (!group.request.parts.empty() && !group.failed && !group.publish_started &&
                    !group.running && group.next_initial == group.request.parts.size()) {
                    group.publish_started = true;
                    ++group.running;
                    return Job{it, true, std::move(group.request.publish)};
                }
            }
            if (auto job = start_initial_job()) return job;
            std::optional<Clock::time_point> deadline;
            if (seal_batch(deadline)) return start_initial_job();
            if (deadline) changed_.wait_until(lock, *deadline);
            else changed_.wait(lock);
        }
        return std::nullopt;
    }

    static bool invoke(Operation& run, IoError& error) {
        try {
            return run(error);
        } catch (const std::exception& exception) {
            error = IoError::retryable(exception.what());
        } catch (...) {
            error = IoError::retryable("S3 upload operation threw");
        }
        return false;
    }

    void run_worker() {
        worker_owner_ = this;
        Groups finished;
        while (auto job = wait_for_job()) {
            IoError error;
            const bool ok = invoke(job->run, error);
            job->run = nullptr; // release the upload closure before retiring its group
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto& group = *job->group;
                if (!ok && !group.failed) {
                    group.failed = true;
                    group.first_error = std::move(error);
                }
                if (--group.running == 0 && (group.failed || job->publish)) {
                    finished.splice(finished.end(), groups_, job->group);
                }
            }
            changed_.notify_all();
            if (!finished.empty()) {
                auto& group = finished.front();
                const auto bytes = group.request.retained_bytes;
                try {
                    if (group.request.complete) {
                        group.request.complete(!group.failed, group.first_error);
                    }
                } catch (...) {
                    // User completion must not strand capacity or kill a worker.
                }
                finished.clear(); // release all captures outside the scheduler mutex
                std::lock_guard<std::mutex> lock(mutex_);
                --group_count_;
                retained_bytes_ -= bytes;
            }
        }
        worker_owner_ = nullptr;
    }

    static thread_local const Impl* worker_owner_;
    const Limits limits_;
    std::mutex close_mutex_;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool closing_ = false;
    std::size_t group_count_ = 0;
    std::size_t retained_bytes_ = 0;
    Groups groups_;
    std::vector<std::thread> workers_;
};

thread_local const S3UploadBatcher::Impl* S3UploadBatcher::Impl::worker_owner_ = nullptr;

S3UploadBatcher::S3UploadBatcher() : S3UploadBatcher(Limits{}) {}
S3UploadBatcher::S3UploadBatcher(Limits limits) : impl_(std::make_unique<Impl>(limits)) {}
S3UploadBatcher::~S3UploadBatcher() { close(); }

bool S3UploadBatcher::try_submit(Request request) {
    return impl_->try_submit(std::move(request));
}

void S3UploadBatcher::close() { impl_->close(); }

} // namespace mail_system::storage
