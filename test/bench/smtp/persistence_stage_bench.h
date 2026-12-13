#pragma once

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <regex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <nlohmann/json.hpp>

namespace stage_bench {
using Clock = std::chrono::steady_clock;
using Tick = Clock::time_point;
using Json = nlohmann::json;

inline void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

inline unsigned number(std::string_view text, unsigned min, unsigned max) {
    unsigned n = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), n);
    require(parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && n >= min && n <= max,
            "numeric benchmark argument outside bounds");
    return n;
}

inline std::string assigned_database() {
    const auto* db = std::getenv("AGENT_DB");
    require(db && std::regex_match(db, std::regex("mail_agent_[1-9][0-9]*")), "source the worktree .agent-env first");
    return db;
}

inline double ms(Tick from, Tick to) { return std::chrono::duration<double, std::milli>(to - from).count(); }

inline Json percentiles(std::vector<double> samples) {
    require(!samples.empty(), "empty timing samples");
    std::sort(samples.begin(), samples.end());
    const auto value = [&](double quantile) {
        return samples[static_cast<std::size_t>(std::ceil(samples.size() * quantile)) - 1];
    };
    return {{"p50_ms", value(.50)}, {"p99_ms", value(.99)}};
}

// The schedule is finite and deterministic. It needs no producer thread that
// could steal CPU from a measured writer. Overload appears as scheduled wait.
struct Arrivals {
    Tick start;
    unsigned rate; // zero: pre-fed; no artificial collection delay

    Tick due(unsigned index) const {
        return rate ? start + std::chrono::nanoseconds(1'000'000'000ULL * index / rate) : start;
    }

    unsigned group(unsigned begin, unsigned available) const {
        if (!rate) return available;
        const auto deadline = std::min(due(begin + available - 1), due(begin) + std::chrono::milliseconds(1));
        std::this_thread::sleep_until(deadline);
        const auto now = Clock::now();
        unsigned ready = 1;
        while (ready < available && due(begin + ready) <= now) ++ready;
        return ready;
    }
};
} // namespace stage_bench
