#undef NDEBUG
#include <cassert>

#include "framework/db/async_transaction_executor.h"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>

namespace {

using namespace std::chrono_literals;
using pr::AsyncTransactionExecutor;

void test_bounded_queue_and_drain() {
    const auto caller = std::this_thread::get_id();
    std::promise<std::thread::id> entered;
    std::promise<void> release;
    auto entered_future = entered.get_future();
    auto release_future = release.get_future();
    std::atomic<int> executions{0};
    {
        AsyncTransactionExecutor executor(1);
        assert(!executor.try_submit({}));
        assert(executor.try_submit([&] {
            entered.set_value(std::this_thread::get_id());
            release_future.wait();
            ++executions;
            throw std::runtime_error("injected completion failure");
        }));
        assert(entered_future.wait_for(5s) == std::future_status::ready);
        assert(entered_future.get() != caller);
        assert(executor.try_submit([&] { ++executions; }));
        assert(!executor.try_submit([&] { executions += 100; }));
        release.set_value();
    }
    assert(executions == 2);
}

void test_worker_initiated_shutdown_drains() {
    std::promise<void> entered;
    std::promise<void> release;
    auto entered_future = entered.get_future();
    auto release_future = release.get_future();
    auto drained = std::make_shared<std::promise<void>>();
    auto drained_future = drained->get_future();
    auto executor = std::make_unique<AsyncTransactionExecutor>(1);
    assert(executor->try_submit([&] {
        entered.set_value();
        release_future.wait();
        executor.reset();
    }));
    assert(entered_future.wait_for(5s) == std::future_status::ready);
    assert(executor->try_submit([drained] { drained->set_value(); }));
    release.set_value();
    assert(drained_future.wait_for(5s) == std::future_status::ready);
    assert(!executor);
}

} // namespace

int main() {
    test_bounded_queue_and_drain();
    test_worker_initiated_shutdown_drains();
}
