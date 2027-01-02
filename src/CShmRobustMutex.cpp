#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include "CShmRobustMutex.h"

#include <atomic>
#include <new>
#include <stdexcept>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace DSS {

#ifndef _WIN32
namespace {
static constexpr uint64_t SHM_ROBUST_MTX_MAGIC = 0x4453524D54583031ULL; // "DSRMTX01"

static_assert(std::atomic<int64_t>::is_always_lock_free &&
              std::atomic<uint64_t>::is_always_lock_free &&
              std::atomic<uint32_t>::is_always_lock_free,
              "Shared mutex metadata requires process-independent atomics");
struct alignas(64) ShmRobustMutexBlock {
    uint64_t magic;
    std::atomic<uint32_t> init_state; // 0 = uninit, 2 = ready
    uint32_t reserved;
    std::atomic<int64_t> owner_pid;
    std::atomic<uint64_t> recovery_count;
    pthread_mutex_t mtx;
};

// PID is diagnostic data only. Keep the kernel robust lock and its owner
// death protocol unchanged. A forked child may use an inherited mapping
// without ever constructing another mutex, so invalidate in the child.
std::atomic<int64_t> processId{0};

void forgetParent() noexcept {
    processId.store(0, std::memory_order_relaxed);
}

int64_t ownerPid() noexcept {
    static const bool installed{::pthread_atfork(nullptr, nullptr, forgetParent) == 0};
    if (!installed) {
        return CShmRobustMutex::current_pid();
    }
    auto pid{processId.load(std::memory_order_relaxed)};
    if (pid == 0) {
        pid = CShmRobustMutex::current_pid();
        processId.store(pid, std::memory_order_relaxed);
    }
    return pid;
}
} // namespace
#endif

struct CShmRobustMutex::Impl {
    std::string raw_name;
    std::string sanitized_name;
    std::atomic<bool> last_recovered{false};
    std::atomic<int64_t> last_dead_pid{0};
    std::atomic<uint64_t> local_recovery_count{0};
    RecoveryCallback on_recover;

#ifdef _WIN32
    HANDLE handle = nullptr;
#else
    std::string shm_name;
    int fd = -1;
    ShmRobustMutexBlock* block = nullptr;
#endif

    explicit Impl(const std::string& name)
        : raw_name(name),
          sanitized_name(CShmRobustMutex::sanitize_name(name))
    {
        if (sanitized_name.empty()) {
            throw std::invalid_argument("CShmRobustMutex: mutex name must not be empty");
        }
        try {
            open_or_create();
        } catch (...) {
            // A failed constructor has no destructor. Closing the descriptor
            // also releases the POSIX initialization lock on every failure.
            close_res();
            throw;
        }
    }

    ~Impl() noexcept {
        close_res();
    }

    void record_normal_lock() noexcept {
        last_recovered.store(false, std::memory_order_relaxed);
    }

    void release_lock() noexcept {
#ifdef _WIN32
        if (handle != nullptr) {
            static_cast<void>(::ReleaseMutex(handle));
        }
#else
        if (block != nullptr) {
            block->owner_pid.store(0, std::memory_order_relaxed);
            static_cast<void>(::pthread_mutex_unlock(&block->mtx));
        }
#endif
    }

    void record_recovered_lock(int64_t dead_pid) {
        last_recovered.store(true, std::memory_order_relaxed);
        last_dead_pid.store(dead_pid, std::memory_order_relaxed);
        local_recovery_count.fetch_add(1, std::memory_order_relaxed);
        if (on_recover) {
            // A throwing callback runs before the caller can construct its lock guard.
            try {
                on_recover(dead_pid);
            } catch (...) {
                release_lock();
                throw;
            }
        }
    }

#ifndef _WIN32
    bool handle_posix_lock_result(int rc, const char* fn_name) {
        if (rc == 0) {
            block->owner_pid.store(ownerPid(), std::memory_order_relaxed);
            record_normal_lock();
            return false;
        }
        if (rc == EOWNERDEAD) {
            const int c_rc = ::pthread_mutex_consistent(&block->mtx);
            if (c_rc != 0) {
                static_cast<void>(::pthread_mutex_unlock(&block->mtx));
                throw std::runtime_error(std::string("CShmRobustMutex: pthread_mutex_consistent failed (errno=") +
                                         std::to_string(c_rc) + ")");
            }
            const int64_t dead_pid = block->owner_pid.exchange(ownerPid(), std::memory_order_relaxed);
            block->recovery_count.fetch_add(1, std::memory_order_relaxed);
            record_recovered_lock(dead_pid);
            return true;
        }
        throw std::runtime_error(std::string("CShmRobustMutex: ") + fn_name +
                                 " failed (errno=" + std::to_string(rc) + ")");
    }
#endif

    void open_or_create() {
#ifdef _WIN32
        std::string win_name;
        if (raw_name.rfind("Global\\", 0) == 0) {
            win_name = "Global\\dss_rmtx_" + CShmRobustMutex::sanitize_name(raw_name.substr(7));
        } else if (raw_name.rfind("Local\\", 0) == 0) {
            win_name = "Local\\dss_rmtx_" + CShmRobustMutex::sanitize_name(raw_name.substr(6));
        } else {
            win_name = "Local\\dss_rmtx_" + sanitized_name;
        }
        handle = ::CreateMutexA(nullptr, FALSE, win_name.c_str());
        if (!handle) {
            throw std::runtime_error("CShmRobustMutex: CreateMutexA failed (err=" +
                                     std::to_string(::GetLastError()) + ")");
        }
#else
        shm_name = "/dss_rmtx_" + sanitized_name;
        fd = ::shm_open(shm_name.c_str(), O_CREAT | O_RDWR, S_IRUSR | S_IWUSR);
        if (fd < 0) {
            throw std::runtime_error("CShmRobustMutex: shm_open failed for '" + shm_name +
                                     "' (errno=" + std::to_string(errno) + ")");
        }

        while (::flock(fd, LOCK_EX) != 0) {
            if (errno != EINTR) {
                const int err = errno;
                throw std::runtime_error("CShmRobustMutex: flock(LOCK_EX) failed (errno=" +
                                         std::to_string(err) + ")");
            }
        }

        struct stat st{};
        if (::fstat(fd, &st) != 0) {
            const int err = errno;
            throw std::runtime_error("CShmRobustMutex: fstat failed (errno=" + std::to_string(err) + ")");
        }

        constexpr size_t map_size = sizeof(ShmRobustMutexBlock);
        if (st.st_size == 0) {
            if (::ftruncate(fd, static_cast<off_t>(map_size)) != 0) {
                const int err = errno;
                throw std::runtime_error("CShmRobustMutex: ftruncate failed (errno=" + std::to_string(err) + ")");
            }
        } else if (st.st_size < static_cast<off_t>(map_size)) {
            // A surviving ready flag cannot validate a truncated pthread_mutex_t.
            throw std::runtime_error("CShmRobustMutex: truncated shared mutex");
        }

        // Reserve the backing page before the first access, even after interrupted creation.
        if (::posix_fallocate(fd, 0, static_cast<off_t>(map_size)) != 0) {
            throw std::runtime_error("CShmRobustMutex: cannot reserve shared memory");
        }
        void* mapped = ::mmap(nullptr, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapped == MAP_FAILED) {
            const int err = errno;
            throw std::runtime_error("CShmRobustMutex: mmap failed (errno=" + std::to_string(err) + ")");
        }
        if (mapped == nullptr) {
            static_cast<void>(::munmap(mapped, map_size));
            throw std::runtime_error("CShmRobustMutex: unusable null mapping");
        }
        block = static_cast<ShmRobustMutexBlock*>(mapped);
        const auto state = block->init_state.load(std::memory_order_acquire);
        const bool ready = (state == 2U) && (block->magic == SHM_ROBUST_MTX_MAGIC);
        const bool interrupted = (state == 0U) &&
            ((block->magic == 0U) || (block->magic == SHM_ROBUST_MTX_MAGIC));
        if (!ready && !interrupted) {
            throw std::runtime_error("CShmRobustMutex: incompatible shared mutex");
        }
        if (interrupted) {
            // The mapping owns this storage before and after construction.
            static_cast<void>(::new (mapped) ShmRobustMutexBlock{});
            block = std::launder(block);
            pthread_mutexattr_t attr{};
            if (::pthread_mutexattr_init(&attr) != 0) {
                throw std::runtime_error("CShmRobustMutex: pthread_mutexattr_init failed");
            }
            int result = ::pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
            if (result == 0) {
                result = ::pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
            }
            if (result == 0) {
                result = ::pthread_mutex_init(&block->mtx, &attr);
            }
            const int destroy_result = ::pthread_mutexattr_destroy(&attr);
            if (result != 0) {
                throw std::runtime_error("CShmRobustMutex: initialization failed (errno=" +
                                         std::to_string(result) + ")");
            }
            block->owner_pid.store(0, std::memory_order_relaxed);
            block->recovery_count.store(0, std::memory_order_relaxed);
            block->magic = SHM_ROBUST_MTX_MAGIC;
            block->init_state.store(2u, std::memory_order_release);
            // A valid initialized mutex must remain published even on cleanup failure.
            if (destroy_result != 0) {
                throw std::runtime_error("CShmRobustMutex: pthread_mutexattr_destroy failed");
            }
        }

        while (::flock(fd, LOCK_UN) != 0) {
            if (errno != EINTR) {
                throw std::runtime_error("CShmRobustMutex: failed to release initialization lock");
            }
        }
        // The mapping owns its lifetime independently of the descriptor.
        const int descriptor = std::exchange(fd, -1);
        if (::close(descriptor) != 0) {
            throw std::runtime_error("CShmRobustMutex: close failed");
        }
#endif
    }

    void close_res() noexcept {
#ifdef _WIN32
        if (handle) {
            static_cast<void>(::CloseHandle(handle));
            handle = nullptr;
        }
#else
        if (block) {
            static_cast<void>(::munmap(block, sizeof(ShmRobustMutexBlock)));
            block = nullptr;
        }
        if (fd >= 0) {
            static_cast<void>(::close(fd));
            fd = -1;
        }
#endif
    }
};

CShmRobustMutex::CShmRobustMutex(const std::string& name)
    : impl_(std::make_unique<Impl>(name)) {}

CShmRobustMutex::~CShmRobustMutex() noexcept = default;
CShmRobustMutex::CShmRobustMutex(CShmRobustMutex&& other) noexcept = default;
CShmRobustMutex& CShmRobustMutex::operator=(CShmRobustMutex&& other) noexcept = default;

void CShmRobustMutex::set_recovery_callback(RecoveryCallback cb) {
    if (impl_) {
        impl_->on_recover = std::move(cb);
    }
}

void CShmRobustMutex::lock() {
    static_cast<void>(lock_and_check_recovered());
}

bool CShmRobustMutex::lock_and_check_recovered() {
    if (!impl_) {
        throw std::runtime_error("CShmRobustMutex: moved-from mutex");
    }
#ifdef _WIN32
    if (!impl_->handle) {
        throw std::runtime_error("CShmRobustMutex: mutex handle is not open");
    }
    const DWORD rc = ::WaitForSingleObject(impl_->handle, INFINITE);
    if (rc == WAIT_OBJECT_0) {
        impl_->record_normal_lock();
        return false;
    }
    if (rc == WAIT_ABANDONED) {
        impl_->record_recovered_lock(-1);
        return true;
    }
    throw std::runtime_error("CShmRobustMutex: WaitForSingleObject failed");
#else
    if (!impl_->block) {
        throw std::runtime_error("CShmRobustMutex: shared mutex is not mapped");
    }
    const int rc = ::pthread_mutex_lock(&impl_->block->mtx);
    return impl_->handle_posix_lock_result(rc, "pthread_mutex_lock");
#endif
}

bool CShmRobustMutex::try_lock() {
    bool recovered = false;
    return try_lock_and_check_recovered(recovered);
}

bool CShmRobustMutex::try_lock_and_check_recovered(bool& out_recovered) {
    out_recovered = false;
    if (!impl_) {
        return false;
    }
#ifdef _WIN32
    if (!impl_->handle) {
        return false;
    }
    const DWORD rc = ::WaitForSingleObject(impl_->handle, 0);
    if (rc == WAIT_OBJECT_0) {
        impl_->record_normal_lock();
        return true;
    }
    if (rc == WAIT_ABANDONED) {
        impl_->record_recovered_lock(-1);
        out_recovered = true;
        return true;
    }
    return false;
#else
    if (!impl_->block) {
        return false;
    }
    const int rc = ::pthread_mutex_trylock(&impl_->block->mtx);
    if (rc == EBUSY) {
        return false;
    }
    out_recovered = impl_->handle_posix_lock_result(rc, "pthread_mutex_trylock");
    return true;
#endif
}

bool CShmRobustMutex::try_lock_for_ns(int64_t timeout_ns) {
    bool recovered = false;
    return try_lock_for_ns_and_check_recovered(timeout_ns, recovered);
}

bool CShmRobustMutex::try_lock_for_ns_and_check_recovered(int64_t timeout_ns, bool& out_recovered) {
    out_recovered = false;
    if (!impl_) {
        return false;
    }
    if (timeout_ns <= 0) {
        return try_lock_and_check_recovered(out_recovered);
    }
#ifdef _WIN32
    if (!impl_->handle) {
        return false;
    }
    // Round positive submillisecond tails up without overflowing INT64_MAX.
    const int64_t ms = 1LL + ((timeout_ns - 1LL) / 1000000LL);
    const DWORD wait_ms = (ms >= static_cast<int64_t>(INFINITE - 1U))
                              ? static_cast<DWORD>(INFINITE - 1U)
                              : static_cast<DWORD>(ms);
    const DWORD rc = ::WaitForSingleObject(impl_->handle, wait_ms);
    if (rc == WAIT_OBJECT_0) {
        impl_->record_normal_lock();
        return true;
    }
    if (rc == WAIT_ABANDONED) {
        impl_->record_recovered_lock(-1);
        out_recovered = true;
        return true;
    }
    return false;
#else
    if (!impl_->block) {
        return false;
    }
    struct timespec abs_ts{};
    if (::clock_gettime(CLOCK_REALTIME, &abs_ts) != 0) {
        throw std::runtime_error("CShmRobustMutex: clock_gettime failed");
    }
    const int64_t add_sec = timeout_ns / 1000000000LL;
    const int64_t add_nsec = timeout_ns % 1000000000LL;
    abs_ts.tv_sec += static_cast<time_t>(add_sec);
    abs_ts.tv_nsec += static_cast<long>(add_nsec);
    if (abs_ts.tv_nsec >= 1000000000L) {
        abs_ts.tv_sec += 1;
        abs_ts.tv_nsec -= 1000000000L;
    }
    const int rc = ::pthread_mutex_timedlock(&impl_->block->mtx, &abs_ts);
    if (rc == ETIMEDOUT) {
        return false;
    }
    out_recovered = impl_->handle_posix_lock_result(rc, "pthread_mutex_timedlock");
    return true;
#endif
}

void CShmRobustMutex::unlock() noexcept {
    if (impl_) {
        impl_->release_lock();
    }
}

bool CShmRobustMutex::was_recovered() const noexcept {
    return impl_ ? impl_->last_recovered.load(std::memory_order_relaxed) : false;
}

int64_t CShmRobustMutex::last_dead_owner_pid() const noexcept {
    return impl_ ? impl_->last_dead_pid.load(std::memory_order_relaxed) : 0;
}

uint64_t CShmRobustMutex::recovery_count() const noexcept {
    if (!impl_) {
        return 0;
    }
#ifdef _WIN32
    return impl_->local_recovery_count.load(std::memory_order_relaxed);
#else
    return impl_->block ? impl_->block->recovery_count.load(std::memory_order_relaxed)
                        : impl_->local_recovery_count.load(std::memory_order_relaxed);
#endif
}

const std::string& CShmRobustMutex::name() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->raw_name : kEmpty;
}

bool CShmRobustMutex::remove(const std::string& name) noexcept {
#ifdef _WIN32
    static_cast<void>(name);
    return true;
#else
    try {
        const std::string san = sanitize_name(name);
        if (san.empty()) {
            return false;
        }
        const std::string shm_p = "/dss_rmtx_" + san;
        return (::shm_unlink(shm_p.c_str()) == 0 || errno == ENOENT);
    } catch (...) {
        return false;
    }
#endif
}

int64_t CShmRobustMutex::current_pid() noexcept {
#ifdef _WIN32
    return static_cast<int64_t>(::GetCurrentProcessId());
#else
    return static_cast<int64_t>(::getpid());
#endif
}

std::string CShmRobustMutex::sanitize_name(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (const char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
            out.push_back(c);
        } else {
            out.push_back('_');
        }
    }
    if (out.size() > 180) {
        out.resize(180);
    }
    return out;
}

} // namespace DSS
