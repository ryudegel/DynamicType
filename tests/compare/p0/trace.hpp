#pragma once
// Test DLL and its single-threaded client share a batch of counters. Neither
// file is part of dss_core. Never put the instrumentation into a shared segment.
#include "CShmRobustMutex.h"
#include "DssExport.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>

namespace p0 {
using Clock = std::chrono::steady_clock;
using Point = Clock::time_point;
enum Part : std::size_t {
    Encode, SchemaCheck, Acquire, Hash, Index, Copy, Create, Decode, Append, Release, Parts
};

inline std::int64_t ns(Point first, Point last) noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(last - first).count();
}

struct Batch final {
    std::array<std::int64_t, Parts> duration{};
    std::array<std::size_t, Parts> hits{};
    std::int64_t accounted{};
    std::int64_t held{};

    void add(Part p, std::int64_t elapsed) noexcept {
        duration[p] += elapsed;
        ++hits[p];
        accounted += elapsed;
    }
};
extern DSS_API Batch stats;

// Subtract every nested measurement once. In particular, Boost's index walk
// may invoke the hasher, decoder and result callback before it returns.
class Scope final {
public:
    explicit Scope(Part p) noexcept : part_(p), before_(stats.accounted), start_(Clock::now()) {}
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    ~Scope() noexcept {
        const auto elapsed = ns(start_, Clock::now());
        stats.add(part_, elapsed - (stats.accounted - before_));
    }
private:
    Part part_;
    std::int64_t before_;
    Point start_;
};

template<class F>
decltype(auto) measure(Part p, F action) {
    const Scope scope{p};
    return action();
}

// Keep the original RAII guard and destruction order. Hold time is an
// overlapping diagnostic, measured from acquisition until just before release.
class Guard final {
public:
    explicit Guard(DSS::CShmRobustMutex& mutex) {
        const auto start = Clock::now();
        guard_.emplace(mutex);
        locked_ = Clock::now();
        stats.add(Acquire, ns(start, locked_));
    }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
    ~Guard() noexcept {
        const auto end = Clock::now();
        guard_.reset();
        stats.add(Release, ns(end, Clock::now()));
        stats.held += ns(locked_, end);
    }
private:
    std::optional<DSS::CShmRobustLockGuard> guard_{};
    Point locked_{};
};

inline void header(std::ostream& out) {
    out << ",encode_ns,schema_ns,acquire_ns,hash_ns,index_ns,copy_ns,create_ns,"
           "decode_ns,append_ns,release_ns,other_ns,held_ns";
}

inline void write(std::ostream& out, std::size_t calls, double wall, bool condition, bool dynamic) {
    const auto rows = calls * (condition ? 4U : 1U);
#if defined(DSS_REFERENCE_STORE)
    const auto copies = (!condition && !dynamic) ? calls : 0U;
#else
    const auto copies = rows;
#endif
    const std::array<std::size_t, Parts> expected{
        calls, dynamic ? calls : 0U, calls, calls, calls, copies, (condition && dynamic) ? rows : 0U,
        rows, condition ? rows : 0U, calls};
    const auto n = static_cast<double>(calls);
    for (std::size_t i = 0U; i < Parts; ++i) {
        if ((stats.hits[i] != expected[i]) || (stats.duration[i] < 0)) {
            throw std::runtime_error("Incorrect phase coverage at column " + std::to_string(i));
        }
        out << ',';
        if (stats.hits[i] != 0U) {
            out << static_cast<double>(stats.duration[i]) / n;
        }
    }
    const auto other = wall - static_cast<double>(stats.accounted) / n;
    const auto held = static_cast<double>(stats.held) / n;
    if (other < 0.0 || held < 0.0 || held > wall) {
        throw std::runtime_error("Invalid exclusive or lock timing");
    }
    out << ',' << other << ',' << held;
}
} // namespace p0
