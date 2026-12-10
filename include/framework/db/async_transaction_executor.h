#pragma once

#include <condition_variable>
#include <cstddef>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace pr {

// Runs full synchronous transactions on dedicated DB workers. At most one
// waiting job per worker is buffered; submission never waits for space or runs
// a job on the caller. Destroying the owner drains accepted jobs.
class AsyncTransactionExecutor {
public:
    explicit AsyncTransactionExecutor(std::size_t concurrency)
        : state_(std::make_shared<State>(concurrency)) {
        if (concurrency == 0) throw std::invalid_argument("DB executor needs at least one worker");
        std::promise<void> started;
        auto ready = started.get_future();
        // A non-worker owns and joins the worker handles so a completion can
        // release the final submitter reference without joining itself.
        joiner_ = std::thread([state = state_, concurrency, started = std::move(started)]() mutable {
            std::vector<std::thread> workers;
            try {
                workers.reserve(concurrency);
                for (std::size_t i = 0; i < concurrency; ++i)
                    workers.emplace_back([state] { run(*state); });
            } catch (...) {
                state->stop();
                for (auto& worker : workers) worker.join();
                started.set_exception(std::current_exception());
                return;
            }
            started.set_value();
            for (auto& worker : workers) worker.join();
        });
        try {
            ready.get();
        } catch (...) {
            joiner_.join();
            throw;
        }
    }

    ~AsyncTransactionExecutor() {
        state_->stop();
        // On a worker only the supervisor is detached; it keeps the state
        // alive, drains the queue, and still joins every actual DB worker.
        if (current_state_ == state_.get()) joiner_.detach();
        else joiner_.join();
    }

    AsyncTransactionExecutor(const AsyncTransactionExecutor&) = delete;
    AsyncTransactionExecutor& operator=(const AsyncTransactionExecutor&) = delete;

    bool try_submit(std::function<void()> job) {
        if (!job) return false;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->stopping || state_->queue.size() == state_->capacity) return false;
            state_->queue.push(std::move(job));
        }
        state_->ready.notify_one();
        return true;
    }

private:
    struct State {
        explicit State(std::size_t capacity) : capacity(capacity) {}

        void stop() {
            {
                std::lock_guard<std::mutex> lock(mutex);
                stopping = true;
            }
            ready.notify_all();
        }

        const std::size_t capacity;
        std::mutex mutex;
        std::condition_variable ready;
        std::queue<std::function<void()>> queue;
        bool stopping = false;
    };

    static void run(State& state) {
        current_state_ = &state;
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(state.mutex);
                state.ready.wait(lock, [&] { return state.stopping || !state.queue.empty(); });
                if (state.queue.empty()) break;
                job = std::move(state.queue.front());
                state.queue.pop();
            }
            try { job(); } catch (...) { /* A throwing callback must not strand other jobs. */ }
        }
        current_state_ = nullptr;
    }

    inline static thread_local const State* current_state_ = nullptr;
    std::shared_ptr<State> state_;
    std::thread joiner_;
};

} // namespace pr
