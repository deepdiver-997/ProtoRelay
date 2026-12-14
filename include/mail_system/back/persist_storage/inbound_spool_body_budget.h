#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <utility>

namespace mail_system::persist_storage {

// Limit transient DATA spilling separately from the journal's metadata budget.
class InboundSpoolBodyBudget {
public:
    static constexpr std::uint64_t max_body_bytes = 10u * 1024u * 1024u;

    InboundSpoolBodyBudget(std::filesystem::path body_root, std::filesystem::path journal_root)
        : body_root_(std::move(body_root)), journal_root_(std::move(journal_root)) {}

    bool try_acquire() {
        const auto count = active_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= max_uploads) {
            std::error_code error;
            const auto body = std::filesystem::space(body_root_, error);
            if (!error && body.available >= min_free_bytes + count * max_body_bytes) {
                const auto journal = std::filesystem::space(journal_root_, error);
                if (!error && journal.available >= min_free_bytes) return true;
            }
        }
        release();
        return false;
    }

    void release() { active_.fetch_sub(1, std::memory_order_relaxed); }
    std::uint64_t active() const { return active_.load(std::memory_order_relaxed); }

private:
    static constexpr std::uint64_t max_uploads = 16;
    static constexpr std::uint64_t min_free_bytes = 256u * 1024u * 1024u;
    const std::filesystem::path body_root_, journal_root_;
    std::atomic<std::uint64_t> active_{0};
};

} // namespace mail_system::persist_storage
