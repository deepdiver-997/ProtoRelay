#pragma once

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <system_error>

namespace mail_system::diagnostics {

enum class SmtpStage {
    data_end, storage_done, storage_owner, read_start, read_end, enqueued,
    dequeued, worker_start, checkout_start, checkout_end, begin, db_commit_start,
    db_done, finalize_start, ticket_done, ack_ready, count
};

// One sampled DATA transaction. Existing executor/queue handoffs publish the
// marks; atomics also allow a partial snapshot without racing late writers.
class SmtpPipelineTrace {
public:
    SmtpPipelineTrace() noexcept {
        for (auto& mark : marks_) mark.store(kMissing, std::memory_order_relaxed);
    }

    static std::shared_ptr<SmtpPipelineTrace> sample() {
        static const std::uint64_t every = []() -> std::uint64_t {
            const auto* env = std::getenv("PROTORELAY_SMTP_TIMING_EVERY");
            if (!env || !*env) return 0;
            const std::string_view text(env);
            std::uint64_t parsed = 0;
            const auto* end = text.data() + text.size();
            const auto result = std::from_chars(text.data(), end, parsed);
            return result.ec == std::errc{} && result.ptr == end ? parsed : 0;
        }();
        if (every == 0) return {};
        static std::atomic<std::uint64_t> sequence{0};
        if ((sequence.fetch_add(1, std::memory_order_relaxed) + 1) % every != 0) return {};
        try { return std::make_shared<SmtpPipelineTrace>(); }
        catch (const std::bad_alloc&) { return {}; }
    }

    static std::uint64_t now_us() noexcept {
        using namespace std::chrono;
        return static_cast<std::uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
    }

    void mark(SmtpStage stage) noexcept {
        const auto index = static_cast<std::size_t>(stage);
        // A primary retry replaces the checkout/begin marks with its own.
        if (index < marks_.size()) marks_[index].store(now_us(), std::memory_order_relaxed);
    }
    void add_write_us(std::uint64_t us) noexcept { write_us_.fetch_add(us, std::memory_order_relaxed); }
    void add_mailbox_us(std::uint64_t us) noexcept { mailbox_us_.fetch_add(us, std::memory_order_relaxed); }
    void note_retry() noexcept { retries_.fetch_add(1, std::memory_order_relaxed); }
    void note_deferred_mailbox() noexcept { deferred_mailbox_.fetch_add(1, std::memory_order_relaxed); }
    void note_primary_return() noexcept { primary_return_.store(now_us(), std::memory_order_relaxed); }
    void mark_finalizer(bool inline_local) noexcept {
        finalize_inline_.store(inline_local ? 1 : 0, std::memory_order_relaxed);
        mark(SmtpStage::finalize_start);
    }

    std::string finish_line() {
        if (finished_.exchange(true, std::memory_order_relaxed)) return {};

        std::array<std::uint64_t, kStageCount> times{};
        bool complete = true;
        for (std::size_t i = 0; i < times.size(); ++i) {
            times[i] = marks_[i].load(std::memory_order_relaxed);
            if (times[i] == kMissing || (i != 0 && !sane_delta(times[i - 1], times[i]))) complete = false;
        }
        using Stage = SmtpStage;
        const auto delta = [&times](Stage first, Stage last) -> std::int64_t {
            const auto a = times[static_cast<std::size_t>(first)];
            const auto b = times[static_cast<std::size_t>(last)];
            return sane_delta(a, b) ? static_cast<std::int64_t>(b - a) : -1;
        };
        complete = complete && delta(Stage::data_end, Stage::ack_ready) >= 0;

        std::string line = "SMTP_PIPE";
        line.reserve(360);
        const auto field = [&line](const char* key, auto value) {
            line += ' ';
            line += key;
            line += '=';
            line += std::to_string(value);
        };
        field("complete", static_cast<int>(complete));
        field("retry", retries_.load(std::memory_order_relaxed));
        field("data_write_us", write_us_.load(std::memory_order_relaxed));
        field("end_to_ack_us", delta(Stage::data_end, Stage::ack_ready));
        field("commit_us", delta(Stage::data_end, Stage::storage_done));
        field("storage_dispatch_us", delta(Stage::storage_done, Stage::storage_owner));
        field("reread_us", delta(Stage::read_start, Stage::read_end));
        field("pre_enqueue_us", delta(Stage::read_end, Stage::enqueued));
        field("queue_us", delta(Stage::enqueued, Stage::dequeued));
        field("worker_wait_us", delta(Stage::dequeued, Stage::worker_start));
        field("checkout_us", delta(Stage::checkout_start, Stage::checkout_end));
        field("pre_tx_us", delta(Stage::checkout_end, Stage::begin));
        field("tx_us", delta(Stage::begin, Stage::db_done));
        field("mailbox_us", mailbox_us_.load(std::memory_order_relaxed));
        field("db_commit_us", delta(Stage::db_commit_start, Stage::db_done));
        field("finalize_inline", finalize_inline_.load(std::memory_order_relaxed));
        field("finalize_wait_us", delta(Stage::db_done, Stage::finalize_start));
        field("finalize_us", delta(Stage::finalize_start, Stage::ticket_done));
        field("ticket_to_ack_us", delta(Stage::ticket_done, Stage::ack_ready));
        field("worker_setup_us", delta(Stage::worker_start, Stage::checkout_start));
        field("readback_setup_us", delta(Stage::storage_owner, Stage::read_start));
        field("deferred_mailbox", deferred_mailbox_.load(std::memory_order_relaxed));
        const auto returned = primary_return_.load(std::memory_order_relaxed);
        field("primary_released", static_cast<int>(returned < times[static_cast<std::size_t>(Stage::db_done)] &&
                                                   sane_delta(returned, times[static_cast<std::size_t>(Stage::db_done)])));
        return line;
    }

private:
    static constexpr auto kStageCount = static_cast<std::size_t>(SmtpStage::count);
    static constexpr auto kMissing = std::numeric_limits<std::uint64_t>::max();
    static bool sane_delta(std::uint64_t a, std::uint64_t b) noexcept {
        return a != kMissing && b != kMissing && b >= a &&
               b - a <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    }

    std::array<std::atomic<std::uint64_t>, kStageCount> marks_{};
    std::atomic<std::uint64_t> write_us_{0}, mailbox_us_{0}, retries_{0}, deferred_mailbox_{0};
    std::atomic<std::uint64_t> primary_return_{kMissing};
    std::atomic<int> finalize_inline_{-1};
    std::atomic<bool> finished_{false};
};

} // namespace mail_system::diagnostics
