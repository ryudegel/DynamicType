#pragma once

#include "DssExport.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

DSS_PUSH_DLL_WARNINGS

namespace DSS {

class DSS_API CShmRobustMutex {
public:
    using RecoveryCallback = std::function<void(int64_t dead_owner_pid)>;

    explicit CShmRobustMutex(const std::string& name);
    ~CShmRobustMutex() noexcept;

    CShmRobustMutex(const CShmRobustMutex&) = delete;
    CShmRobustMutex& operator=(const CShmRobustMutex&) = delete;
    CShmRobustMutex(CShmRobustMutex&& other) noexcept;
    CShmRobustMutex& operator=(CShmRobustMutex&& other) noexcept;

    void set_recovery_callback(RecoveryCallback cb);

    // BasicLockable / Lockable interface
    void lock();
    bool lock_and_check_recovered();
    bool try_lock();
    bool try_lock_and_check_recovered(bool& out_recovered);
    void unlock() noexcept;

    // Non-template timed lock entry points implemented in CShmRobustMutex.cpp
    bool try_lock_for_ns(int64_t timeout_ns);
    bool try_lock_for_ns_and_check_recovered(int64_t timeout_ns, bool& out_recovered);

    template <typename Rep, typename Period>
    bool try_lock_for(const std::chrono::duration<Rep, Period>& timeout) {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(timeout).count();
        return try_lock_for_ns(static_cast<int64_t>(ns));
    }

    template <typename Rep, typename Period>
    bool try_lock_for_and_check_recovered(const std::chrono::duration<Rep, Period>& timeout,
                                          bool& out_recovered)
    {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(timeout).count();
        return try_lock_for_ns_and_check_recovered(static_cast<int64_t>(ns), out_recovered);
    }

    bool was_recovered() const noexcept;
    int64_t last_dead_owner_pid() const noexcept;
    uint64_t recovery_count() const noexcept;
    const std::string& name() const noexcept;

    // Opt-in, calling-thread counters for Topic CRUD guards only.
    static void enable_topic_timing(bool enabled) noexcept;
    static void reset_topic_timing() noexcept;
    static void topic_timing(uint64_t& acquisitions, uint64_t& wait_ns, uint64_t& hold_ns) noexcept;
    static bool topic_timing_enabled() noexcept;
    static void add_topic_timing(uint64_t wait_ns, uint64_t hold_ns) noexcept;

    static bool remove(const std::string& name) noexcept;
    static int64_t current_pid() noexcept;
    static std::string sanitize_name(const std::string& raw);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class CShmRobustLockGuard {
public:
    explicit CShmRobustLockGuard(CShmRobustMutex& mtx)
        : mtx_(mtx), recovered_(mtx.lock_and_check_recovered()) {}

    ~CShmRobustLockGuard() noexcept {
        mtx_.unlock();
    }

    CShmRobustLockGuard(const CShmRobustLockGuard&) = delete;
    CShmRobustLockGuard& operator=(const CShmRobustLockGuard&) = delete;

    bool recovered() const noexcept { return recovered_; }
    int64_t dead_owner_pid() const noexcept { return recovered_ ? mtx_.last_dead_owner_pid() : 0; }

private:
    CShmRobustMutex& mtx_;
    bool recovered_ = false;
};

} // namespace DSS

DSS_POP_DLL_WARNINGS
