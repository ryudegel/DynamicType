#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include "CShmEventBus.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cstring>
#include <type_traits>
#include <limits>
#include <new>
#include <stdexcept>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace DSS {

namespace {

static constexpr uint64_t SHM_EVBUS_MAGIC = 0x4453455642555331ULL; // "DSEVBUS1"
static constexpr uint32_t SHM_EVBUS_VERSION = 2U;

struct alignas(64) ShmEventBusHeader {
    uint64_t magic;
    uint32_t version;
    uint32_t capacity;
    uint32_t max_data_bytes;
    uint32_t slot_stride;
    std::atomic<uint32_t> init_state; // 0 = uninit, 2 = ready
    uint32_t reserved0;
    std::atomic<uint64_t> write_seq;
    std::atomic<uint64_t> in_progress_seq;
    std::atomic<uint32_t> doorbell_epoch;
    std::atomic<uint32_t> crashed_writer_recoveries;
    // Explicit tail storage keeps the V2 offsets and 128-byte extent on MSVC.
    std::array<uint64_t, 9U> reserved_tail;
};
static_assert(sizeof(ShmEventBusHeader) == 128, "ShmEventBusHeader must be 128 bytes");

// Readers do not hold the writer mutex. Sequence checks detect an overwrite,
// but every overlapping field and byte access must also be atomic in C++17.
using SharedByte = std::atomic<uint8_t>;
static_assert(sizeof(std::atomic<uint32_t>) == 4U && alignof(std::atomic<uint32_t>) >= 4U,
              "Futex requires an aligned 32-bit word");
static_assert(sizeof(SharedByte) == 1U && alignof(SharedByte) == 1U &&
              SharedByte::is_always_lock_free && std::atomic<uint16_t>::is_always_lock_free &&
              std::atomic<uint32_t>::is_always_lock_free && std::atomic<uint64_t>::is_always_lock_free &&
              std::atomic<int64_t>::is_always_lock_free, "IPC requires lock-free atomics");

struct alignas(64) ShmEventSlotHeader {
    std::atomic<uint64_t> seq; // Seqlock: odd = writing, even = committed (event_seq * 2)
    std::atomic<uint64_t> event_seq;
    std::atomic<uint64_t> timestamp_ns;
    std::atomic<int64_t> sender_pid;
    std::atomic<uint64_t> topic_hash;
    std::atomic<uint16_t> event_type;
    std::atomic<uint16_t> user_code;
    std::atomic<uint32_t> topic_len;
    std::atomic<uint32_t> key_len;
    std::atomic<uint32_t> payload_len;
    uint64_t reserved;
};
static_assert(sizeof(ShmEventSlotHeader) == 64, "ShmEventSlotHeader must be 64 bytes");

constexpr uint32_t max_capacity = uint32_t{1U} << 31U;
constexpr uint32_t max_slot_bytes = std::numeric_limits<uint32_t>::max() -
    static_cast<uint32_t>(sizeof(ShmEventSlotHeader)) - 63U;

bool valid_layout(uint32_t capacity, uint32_t payload, uint32_t stride, uint64_t limit) noexcept {
    const auto total = sizeof(ShmEventBusHeader) + static_cast<uint64_t>(capacity) * stride;
    return (capacity >= CShmEventBus::MIN_CAPACITY) && ((capacity & (capacity - 1U)) == 0U) &&
           (payload >= 64U) && (payload <= max_slot_bytes) && ((payload % 64U) == 0U) &&
           (stride == (sizeof(ShmEventSlotHeader) + payload)) &&
           (total <= limit) && (total <= std::numeric_limits<size_t>::max());
}

template<class Byte>
void write_bytes(SharedByte* destination, const Byte* source, size_t length) noexcept {
    static_assert(std::is_same_v<Byte, char> || std::is_same_v<Byte, uint8_t>);
    for (size_t i = 0U; i < length; ++i) {
        uint8_t value{0U};
        static_cast<void>(std::memcpy(&value, &source[i], sizeof(value)));
        destination[i].store(value, std::memory_order_relaxed);
    }
}

template<class Byte>
void read_bytes(Byte* destination, const SharedByte* source, size_t length) noexcept {
    static_assert(std::is_same_v<Byte, char> || std::is_same_v<Byte, uint8_t>);
    for (size_t i = 0U; i < length; ++i) {
        const uint8_t value{source[i].load(std::memory_order_relaxed)};
        static_cast<void>(std::memcpy(&destination[i], &value, sizeof(value)));
    }
}

uint32_t next_power_of_two(uint32_t v) noexcept {
    if (v <= 1U) {
        return 1U;
    }
    --v;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1U;
}

uint32_t align_up_u32(uint32_t v, uint32_t align) noexcept {
    return (v + align - 1u) & ~(align - 1u);
}

uint64_t now_wall_ns() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

struct EventBusState {
    std::string raw_name;
    std::string sanitized_name;
    CShmRobustMutex write_mtx;

    uint32_t capacity = 0;
    uint32_t capacity_mask = 0;
    uint32_t max_data_bytes = 0;
    uint32_t slot_stride = 0;
    size_t mapped_bytes = 0;

    ShmEventBusHeader* hdr = nullptr;
    uint8_t* slots_base = nullptr;

#ifdef _WIN32
    static constexpr size_t WIN_DOORBELL_PHASES = 8;
    HANDLE map_handle = nullptr;
    std::array<HANDLE, WIN_DOORBELL_PHASES> doorbell_events{};
#else
    std::string shm_name;
    int fd = -1;
#endif

    EventBusState(const std::string& bus_name, uint32_t cap, uint32_t max_data)
        : raw_name(bus_name),
          sanitized_name(CShmRobustMutex::sanitize_name(bus_name)),
          write_mtx(bus_name + "_evbus_v2_wmtx")
    {
        if (sanitized_name.empty()) {
            throw std::invalid_argument("CShmEventBus: bus_name must not be empty");
        }
        if ((cap > max_capacity) || (max_data > max_slot_bytes)) {
            throw std::invalid_argument("CShmEventBus: capacity or slot size overflow");
        }
        const uint32_t req_cap = next_power_of_two(std::max(cap, CShmEventBus::MIN_CAPACITY));
        const uint32_t req_data = align_up_u32(std::max<uint32_t>(max_data, 64u), 64u);
        // If event creation or name allocation fails, the destructor of this
        // partially constructed state will not run. Cleanup is idempotent.
        try {
            open_or_create(req_cap, req_data);
        } catch (...) {
            close_res();
            throw;
        }
    }

    ~EventBusState() noexcept {
        close_res();
    }

    ShmEventSlotHeader* slot_at_seq(uint64_t event_seq) const noexcept {
        const size_t idx = static_cast<size_t>((event_seq - 1ULL) & static_cast<uint64_t>(capacity_mask));
        // valid_layout enforces the stride, range and 64-byte alignment.
        void* const storage = &slots_base[idx * static_cast<size_t>(slot_stride)];
        return static_cast<ShmEventSlotHeader*>(storage);
    }

    static SharedByte* slot_data_ptr(ShmEventSlotHeader* slot) noexcept {
        void* const storage = slot + 1;
        return static_cast<SharedByte*>(storage);
    }

    static const SharedByte* slot_data_ptr(const ShmEventSlotHeader* slot) noexcept {
        const void* const storage = slot + 1;
        return static_cast<const SharedByte*>(storage);
    }

    void initialize_mapping() noexcept {
        // The mapping retains ownership. Placement construction never acquires a heap block.
        static_cast<void>(::new (static_cast<void*>(hdr)) ShmEventBusHeader{});
        hdr = std::launder(hdr);
        for (uint32_t i = 0U; i < capacity; ++i) {
            auto* const storage = slot_at_seq(i + 1ULL);
            static_cast<void>(::new (static_cast<void*>(storage)) ShmEventSlotHeader{});
            auto* const slot = std::launder(storage);
            slot->seq.store(0U, std::memory_order_relaxed);
            static_cast<void>(::new (static_cast<void*>(slot_data_ptr(slot))) SharedByte[max_data_bytes]{});
        }
        hdr->magic = SHM_EVBUS_MAGIC;
        hdr->version = SHM_EVBUS_VERSION;
        hdr->capacity = capacity;
        hdr->max_data_bytes = max_data_bytes;
        hdr->slot_stride = slot_stride;
        hdr->write_seq.store(0, std::memory_order_relaxed);
        hdr->in_progress_seq.store(0, std::memory_order_relaxed);
        hdr->doorbell_epoch.store(0, std::memory_order_relaxed);
        hdr->crashed_writer_recoveries.store(0, std::memory_order_relaxed);
        hdr->init_state.store(2U, std::memory_order_release);
    }

    uint64_t latest_seq() const noexcept {
        return hdr->write_seq.load(std::memory_order_acquire);
    }

    uint32_t load_doorbell_epoch() const noexcept {
        return hdr ? hdr->doorbell_epoch.load(std::memory_order_acquire) : 0;
    }

    void ring_doorbell() const noexcept {
        if (!hdr) {
            return;
        }
        const uint32_t previous = hdr->doorbell_epoch.fetch_add(1U, std::memory_order_acq_rel);
#ifdef _WIN32
        const auto phase = (static_cast<size_t>(previous) + 1U) % WIN_DOORBELL_PHASES;
        const auto clear = (phase + (WIN_DOORBELL_PHASES / 2U)) % WIN_DOORBELL_PHASES;
        static_cast<void>(::ResetEvent(doorbell_events.at(clear)));
        static_cast<void>(::SetEvent(doorbell_events.at(phase)));
#else
        static_cast<void>(previous);
        static_cast<void>(::syscall(SYS_futex,
                        static_cast<void*>(&hdr->doorbell_epoch),
                        FUTEX_WAKE,
                        INT_MAX,
                        nullptr,
                        nullptr,
                        0));
#endif
    }

    void wait_doorbell(uint32_t observed_epoch, int64_t wait_ms) const {
        if (!hdr || wait_ms == 0) {
            return;
        }
#ifdef _WIN32
        const auto phase = (static_cast<size_t>(observed_epoch) + 1U) % WIN_DOORBELL_PHASES;
        HANDLE const h_wait = doorbell_events.at(phase);
        const DWORD slice_ms = (wait_ms < 0 || wait_ms > 2) ? 2u : static_cast<DWORD>(wait_ms);
        if (hdr->doorbell_epoch.load(std::memory_order_acquire) != observed_epoch) {
            return;
        }
        const DWORD result = ::WaitForSingleObject(h_wait, slice_ms);
        if ((result != WAIT_OBJECT_0) && (result != WAIT_TIMEOUT)) {
            throw std::runtime_error("CShmEventBus: event wait failed");
        }
#else
        struct timespec rel_ts{};
        const struct timespec* ts_ptr = nullptr;
        if (wait_ms > 0) {
            rel_ts.tv_sec = static_cast<time_t>(wait_ms / 1000LL);
            rel_ts.tv_nsec = static_cast<long>((wait_ms % 1000LL) * 1000000LL);
            ts_ptr = &rel_ts;
        }
        const auto result = ::syscall(SYS_futex, static_cast<void*>(&hdr->doorbell_epoch),
                                      FUTEX_WAIT, observed_epoch, ts_ptr, nullptr, 0);
        if (result < 0) {
            const int err = errno;
            // Spurious wakes and timeouts recheck the cursor. A permanent
            // error must not busy-loop in an infinite wait or a listener.
            if ((err != EAGAIN) && (err != EINTR) && (err != ETIMEDOUT)) {
                throw std::runtime_error("CShmEventBus: futex wait failed (errno=" +
                                         std::to_string(err) + ")");
            }
        }
#endif
    }

    bool try_read_next_lock_free(uint64_t& cursor_seq,
                                 bool has_topic_filter,
                                 uint64_t filter_hash,
                                 const std::string& filter_topic,
                                 bool ignore_self,
                                 int64_t reader_pid,
                                 ShmEvent& out_event,
                                 uint64_t& out_dropped) const
    {
        out_dropped = 0;
        if (!hdr) {
            return false;
        }

        // One call observes a bounded snapshot even under a continuous stream
        // of unrelated topics. wait_pop can then honor cancellation and timeouts.
        const uint64_t cur_write = latest_seq();
        for (;;) {
            if (cursor_seq > cur_write) {
                return false;
            }

            const uint64_t oldest_valid = (cur_write >= static_cast<uint64_t>(capacity))
                                              ? (cur_write - static_cast<uint64_t>(capacity) + 1ULL)
                                              : 1ULL;
            if (cursor_seq < oldest_valid) {
                out_dropped += (oldest_valid - cursor_seq);
                cursor_seq = oldest_valid;
            }

            const ShmEventSlotHeader* slot = slot_at_seq(cursor_seq);
            const uint64_t expected_seqlock = cursor_seq * 2ULL;

            const uint64_t s1 = slot->seq.load(std::memory_order_acquire);
            if (s1 != expected_seqlock) {
                // A committed sequence cannot refer to an unfinished older slot.
                ++out_dropped;
                ++cursor_seq;
                continue;
            }

            const uint64_t ev_seq = slot->event_seq.load(std::memory_order_relaxed);
            const uint64_t ev_ts  = slot->timestamp_ns.load(std::memory_order_relaxed);
            const int64_t  ev_pid = slot->sender_pid.load(std::memory_order_relaxed);
            const uint64_t ev_th  = slot->topic_hash.load(std::memory_order_relaxed);
            const uint16_t ev_ty  = slot->event_type.load(std::memory_order_relaxed);
            const uint16_t ev_uc  = slot->user_code.load(std::memory_order_relaxed);
            const uint32_t t_len  = slot->topic_len.load(std::memory_order_relaxed);
            const uint32_t k_len  = slot->key_len.load(std::memory_order_relaxed);
            const uint32_t p_len  = slot->payload_len.load(std::memory_order_relaxed);

            const bool skip_this =
                (ev_ty == static_cast<uint16_t>(ShmEventType::INTERNAL_SKIP)) ||
                (ignore_self && (ev_pid == reader_pid)) ||
                (has_topic_filter && ((ev_th != filter_hash) || (t_len != filter_topic.size())));

            if (skip_this) {
                std::atomic_thread_fence(std::memory_order_acquire);
                const uint64_t s2 = slot->seq.load(std::memory_order_acquire);
                if (s2 != s1) {
                    continue;
                }
                ++cursor_seq;
                continue;
            }

            const uint64_t total_len = static_cast<uint64_t>(t_len) +
                                       static_cast<uint64_t>(k_len) +
                                       static_cast<uint64_t>(p_len);
            if (total_len > static_cast<uint64_t>(max_data_bytes)) {
                std::atomic_thread_fence(std::memory_order_acquire);
                if (slot->seq.load(std::memory_order_acquire) != s1) {
                    continue;
                }
                ++cursor_seq;
                continue;
            }

            const SharedByte* data_src = slot_data_ptr(slot);
            std::string topic(t_len, '\0');
            read_bytes(topic.data(), data_src, t_len);
            if (has_topic_filter && (topic != filter_topic)) {
                std::atomic_thread_fence(std::memory_order_acquire);
                if (slot->seq.load(std::memory_order_acquire) != s1) {
                    continue;
                }
                ++cursor_seq;
                continue;
            }

            out_event.seq = ev_seq;
            out_event.timestamp_ns = ev_ts;
            out_event.sender_pid = ev_pid;
            out_event.type = static_cast<ShmEventType>(ev_ty);
            out_event.user_code = ev_uc;
            out_event.topic = std::move(topic);
            out_event.key_bytes.resize(k_len);
            out_event.payload_bytes.resize(p_len);
            read_bytes(out_event.key_bytes.data(), data_src + t_len, k_len);
            read_bytes(out_event.payload_bytes.data(), data_src + t_len + k_len, p_len);

            std::atomic_thread_fence(std::memory_order_acquire);
            const uint64_t s2 = slot->seq.load(std::memory_order_acquire);
            if (s2 != s1) {
                ++out_dropped;
                ++cursor_seq;
                continue;
            }

            ++cursor_seq;
            return true;
        }
    }

    void open_or_create(uint32_t req_cap, uint32_t req_data) {
        const uint32_t req_stride = align_up_u32(static_cast<uint32_t>(sizeof(ShmEventSlotHeader)) + req_data, 64u);
        if (!valid_layout(req_cap, req_data, req_stride, std::numeric_limits<int64_t>::max())) {
            throw std::invalid_argument("CShmEventBus: mapping size overflow");
        }
        const size_t req_total = sizeof(ShmEventBusHeader) + static_cast<size_t>(req_cap) * static_cast<size_t>(req_stride);

        CShmRobustLockGuard init_guard(write_mtx);

#ifdef _WIN32
        std::string prefix = "Local\\";
        std::string base_name = sanitized_name;
        if (raw_name.rfind("Global\\", 0) == 0) {
            prefix = "Global\\";
            base_name = CShmRobustMutex::sanitize_name(raw_name.substr(7));
        } else if (raw_name.rfind("Local\\", 0) == 0) {
            prefix = "Local\\";
            base_name = CShmRobustMutex::sanitize_name(raw_name.substr(6));
        }
        const std::string win_shm_name = prefix + "dss_evbus_v2_" + base_name;

        bool opened_existing = false;
        map_handle = ::OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, win_shm_name.c_str());
        if (map_handle) {
            void* view = ::MapViewOfFile(map_handle, FILE_MAP_ALL_ACCESS, 0, 0, 0);
            if (view) {
                auto* existing_hdr = static_cast<ShmEventBusHeader*>(view);
                MEMORY_BASIC_INFORMATION region{};
                if ((::VirtualQuery(view, &region, sizeof(region)) != 0U) &&
                    (region.RegionSize >= sizeof(ShmEventBusHeader)) &&
                    existing_hdr->magic == SHM_EVBUS_MAGIC &&
                    existing_hdr->version == SHM_EVBUS_VERSION &&
                    existing_hdr->init_state.load(std::memory_order_acquire) == 2u &&
                    valid_layout(existing_hdr->capacity, existing_hdr->max_data_bytes,
                                 existing_hdr->slot_stride, region.RegionSize))
                {
                    capacity = existing_hdr->capacity;
                    capacity_mask = capacity - 1u;
                    max_data_bytes = existing_hdr->max_data_bytes;
                    slot_stride = existing_hdr->slot_stride;
                    mapped_bytes = sizeof(ShmEventBusHeader) + static_cast<size_t>(capacity) * static_cast<size_t>(slot_stride);
                    hdr = existing_hdr;
                    slots_base = static_cast<uint8_t*>(view) + sizeof(ShmEventBusHeader);
                    opened_existing = true;
                } else {
                    static_cast<void>(::UnmapViewOfFile(view));
                    static_cast<void>(::CloseHandle(map_handle));
                    map_handle = nullptr;
                }
            } else {
                static_cast<void>(::CloseHandle(map_handle));
                map_handle = nullptr;
            }
        }

        if (!opened_existing) {
            const DWORD hi = static_cast<DWORD>((static_cast<uint64_t>(req_total) >> 32) & 0xFFFFFFFFULL);
            const DWORD lo = static_cast<DWORD>(static_cast<uint64_t>(req_total) & 0xFFFFFFFFULL);
            ::SetLastError(ERROR_SUCCESS);
            map_handle = ::CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, hi, lo, win_shm_name.c_str());
            const DWORD creation_result = ::GetLastError();
            if (map_handle == nullptr) {
                throw std::runtime_error("CShmEventBus: CreateFileMappingA failed (err=" +
                                         std::to_string(creation_result) + ")");
            }
            if (creation_result == ERROR_ALREADY_EXISTS) {
                close_res();
                throw std::runtime_error("CShmEventBus: refused to overwrite existing mapping");
            }
            void* view = ::MapViewOfFile(map_handle, FILE_MAP_ALL_ACCESS, 0, 0, req_total);
            if (!view) {
                const DWORD err = ::GetLastError();
                static_cast<void>(::CloseHandle(map_handle));
                map_handle = nullptr;
                throw std::runtime_error("CShmEventBus: MapViewOfFile failed (err=" + std::to_string(err) + ")");
            }
            capacity = req_cap;
            capacity_mask = capacity - 1u;
            max_data_bytes = req_data;
            slot_stride = req_stride;
            mapped_bytes = req_total;
            hdr = static_cast<ShmEventBusHeader*>(view);
            slots_base = static_cast<uint8_t*>(view) + sizeof(ShmEventBusHeader);

            initialize_mapping();
        }

        for (size_t i = 0; i < WIN_DOORBELL_PHASES; ++i) {
            const std::string ev_name = prefix + "dss_evdb_v2_" + base_name + "_" + std::to_string(i);
            doorbell_events.at(i) = ::CreateEventA(nullptr, TRUE, FALSE, ev_name.c_str());
            if (!doorbell_events.at(i)) {
                const DWORD err = ::GetLastError();
                close_res();
                throw std::runtime_error("CShmEventBus: CreateEventA failed (err=" + std::to_string(err) + ")");
            }
        }
#else
        shm_name = "/dss_evbus_v2_" + sanitized_name;
        fd = ::shm_open(shm_name.c_str(), O_CREAT | O_RDWR, S_IRUSR | S_IWUSR);
        if (fd < 0) {
            throw std::runtime_error("CShmEventBus: shm_open failed for '" + shm_name +
                                     "' (errno=" + std::to_string(errno) + ")");
        }

        struct stat st{};
        if (::fstat(fd, &st) != 0) {
            const int err = errno;
            static_cast<void>(::close(fd));
            fd = -1;
            throw std::runtime_error("CShmEventBus: fstat failed (errno=" + std::to_string(err) + ")");
        }

        bool needs_init = true;
        uint32_t final_cap = req_cap;
        uint32_t final_data = req_data;
        uint32_t final_stride = req_stride;
        size_t final_total = req_total;

        if (st.st_size != 0) {
            constexpr auto header_size = static_cast<off_t>(sizeof(ShmEventBusHeader));
            if (st.st_size < header_size) {
                throw std::runtime_error("CShmEventBus: truncated event mapping");
            }
            // A creator may have stopped after ftruncate. Reserve the sparse
            // header page before its first mapped read, even on a full tmpfs.
            if (::posix_fallocate(fd, 0, header_size) != 0) {
                throw std::runtime_error("CShmEventBus: cannot reserve mapping probe");
            }
            void* probe = ::mmap(nullptr, sizeof(ShmEventBusHeader), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (probe == MAP_FAILED) {
                close_res();
                throw std::runtime_error("CShmEventBus: could not inspect existing mapping");
            }
            {
                if (probe == nullptr) {
                    static_cast<void>(::munmap(probe, sizeof(ShmEventBusHeader)));
                    throw std::runtime_error("CShmEventBus: unusable null probe");
                }
                const auto* const ph = static_cast<const ShmEventBusHeader*>(probe);
                const auto state = ph->init_state.load(std::memory_order_acquire);
                if ((state == 2U) && (ph->magic == SHM_EVBUS_MAGIC) &&
                    (ph->version == SHM_EVBUS_VERSION) &&
                    valid_layout(ph->capacity, ph->max_data_bytes, ph->slot_stride,
                                 static_cast<uint64_t>(st.st_size)))
                {
                    const size_t existing_total = sizeof(ShmEventBusHeader) +
                                                  static_cast<size_t>(ph->capacity) * static_cast<size_t>(ph->slot_stride);
                    if (static_cast<size_t>(st.st_size) >= existing_total) {
                        final_cap = ph->capacity;
                        final_data = ph->max_data_bytes;
                        final_stride = ph->slot_stride;
                        final_total = existing_total;
                        needs_init = false;
                    }
                }
                // Only the zero state of an interrupted V2 initializer is recoverable.
                const bool interrupted = (state == 0U) &&
                    ((ph->magic == 0U) || (ph->magic == SHM_EVBUS_MAGIC)) &&
                    ((ph->version == 0U) || (ph->version == SHM_EVBUS_VERSION));
                if (::munmap(probe, sizeof(ShmEventBusHeader)) != 0) {
                    throw std::runtime_error("CShmEventBus: cannot release mapping probe");
                }
                if (needs_init && !interrupted) {
                    close_res();
                    throw std::runtime_error("CShmEventBus: incompatible event mapping");
                }
            }
        }

        if (needs_init) {
            if (static_cast<uint64_t>(final_total) > static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
                close_res();
                throw std::invalid_argument("CShmEventBus: object is too large for off_t");
            }
            if (::ftruncate(fd, static_cast<off_t>(final_total)) != 0) {
                const int err = errno;
                static_cast<void>(::close(fd));
                fd = -1;
                throw std::runtime_error("CShmEventBus: ftruncate failed (errno=" + std::to_string(err) + ")");
            }
            // Reserve backing storage before writes, so a full tmpfs fails here instead of SIGBUS.
            const int allocation = ::posix_fallocate(fd, 0, static_cast<off_t>(final_total));
            if (allocation != 0) {
                close_res();
                throw std::runtime_error("CShmEventBus: cannot reserve shared memory");
            }
        }

        void* mapped = ::mmap(nullptr, final_total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapped == MAP_FAILED) {
            const int err = errno;
            static_cast<void>(::close(fd));
            fd = -1;
            throw std::runtime_error("CShmEventBus: mmap failed (errno=" + std::to_string(err) + ")");
        }

        if (mapped == nullptr) {
            static_cast<void>(::munmap(mapped, final_total));
            throw std::runtime_error("CShmEventBus: unusable null mapping");
        }
        capacity = final_cap;
        capacity_mask = capacity - 1u;
        max_data_bytes = final_data;
        slot_stride = final_stride;
        mapped_bytes = final_total;
        hdr = static_cast<ShmEventBusHeader*>(mapped);
        slots_base = static_cast<uint8_t*>(mapped) + sizeof(ShmEventBusHeader);

        if (needs_init) {
            initialize_mapping();
        }
#endif
    }

    void close_res() noexcept {
#ifdef _WIN32
        for (size_t i = 0; i < WIN_DOORBELL_PHASES; ++i) {
            if (doorbell_events.at(i)) {
                static_cast<void>(::CloseHandle(doorbell_events.at(i)));
                doorbell_events.at(i) = nullptr;
            }
        }
        if (hdr) {
            static_cast<void>(::UnmapViewOfFile(hdr));
            hdr = nullptr;
            slots_base = nullptr;
        }
        if (map_handle) {
            static_cast<void>(::CloseHandle(map_handle));
            map_handle = nullptr;
        }
#else
        if (hdr && mapped_bytes > 0) {
            static_cast<void>(::munmap(hdr, mapped_bytes));
            hdr = nullptr;
            slots_base = nullptr;
            mapped_bytes = 0;
        }
        if (fd >= 0) {
            static_cast<void>(::close(fd));
            fd = -1;
        }
#endif
    }
};

} // namespace

struct CShmEventBus::Impl {
    Impl(const std::string& name, uint32_t capacity, uint32_t max_data_bytes)
        : state(std::make_shared<EventBusState>(name, capacity, max_data_bytes)) {}
    std::shared_ptr<EventBusState> state;
};

namespace {
struct Subscription {
    std::shared_ptr<EventBusState> bus;
    std::string topic_filter;
    uint64_t topic_filter_hash = 0;
    bool has_topic_filter = false;
    bool ignore_self = false;
    int64_t self_pid = 0;
    std::atomic<uint64_t> next_read_seq{1};
    std::atomic<uint64_t> total_dropped{0};

    std::atomic<bool> stop_flag{false};

    Subscription(std::shared_ptr<EventBusState> owner, std::string tf, bool from_latest, bool ign_self)
        : bus(std::move(owner)),
          topic_filter(std::move(tf)),
          has_topic_filter(!topic_filter.empty() && topic_filter != "*"),
          ignore_self(ign_self),
          self_pid(CShmRobustMutex::current_pid())
    {
        if (has_topic_filter) {
            topic_filter_hash = CShmEventBus::fnv1a_64(topic_filter.data(), topic_filter.size());
        }
        if (from_latest) {
            next_read_seq = bus->latest_seq() + 1ULL;
        } else {
            const uint64_t latest = bus->latest_seq();
            const uint64_t cap = static_cast<uint64_t>(bus->capacity);
            next_read_seq = (latest >= cap) ? (latest - cap + 1ULL) : 1ULL;
        }
    }

    bool try_pop(ShmEvent& out_event, uint64_t* out_dropped);
    bool wait_pop(ShmEvent& out_event, int64_t timeout_ms, uint64_t* out_dropped,
                  const std::atomic<bool>* cancel_flag);

};
} // namespace

struct CShmEventSubscriber::Impl {
    std::shared_ptr<Subscription> state;
    std::thread listener_thread;

    Impl(const CShmEventBus& bus, std::string filter, bool from_latest, bool ignore_self)
        : state(std::make_shared<Subscription>(bus.impl_->state, std::move(filter), from_latest, ignore_self)) {}

    ~Impl() noexcept {
        stop_listener();
        if (listener_thread.joinable()) {
            // A callback may destroy its own subscriber. The worker holds a
            // reference to its subscription until the callback returns.
            listener_thread.detach();
        }
    }

    void stop_listener() noexcept {
        state->stop_flag.store(true, std::memory_order_release);
        if (listener_thread.joinable() && (listener_thread.get_id() != std::this_thread::get_id())) {
            listener_thread.join();
        }
    }
};

CShmEventBus::CShmEventBus(const std::string& bus_name, uint32_t capacity, uint32_t max_data_bytes)
    : impl_(std::make_unique<Impl>(bus_name, capacity, max_data_bytes)) {}

CShmEventBus::~CShmEventBus() noexcept = default;

uint64_t CShmEventBus::publish(ShmEventType type,
                               std::string_view topic,
                               const uint8_t* key_data,
                               size_t key_len,
                               const uint8_t* payload_data,
                               size_t payload_len,
                               uint16_t user_code)
{
    if (!impl_ || !impl_->state->hdr || type == ShmEventType::INTERNAL_SKIP) {
        return 0;
    }
    if ((key_len > 0 && !key_data) || (payload_len > 0 && !payload_data)) {
        return 0;
    }

    const size_t available = impl_->state->max_data_bytes;
    if ((topic.size() > available) || (key_len > (available - topic.size())) ||
        (payload_len > ((available - topic.size()) - key_len))) {
        return 0;
    }

    const uint64_t t_hash = fnv1a_64(topic.data(), topic.size());
    const uint64_t ts_ns = now_wall_ns();
    uint64_t assigned_seq = 0;

    {
        CShmRobustLockGuard guard(impl_->state->write_mtx);

        const uint64_t aborted_seq = impl_->state->hdr->in_progress_seq.load(std::memory_order_relaxed);
        const auto committed = impl_->state->latest_seq();
        if (committed >= (std::numeric_limits<uint64_t>::max() / 2U) - 1U) {
            return 0U;
        }
        if (aborted_seq == (committed + 1U)) {
            ShmEventSlotHeader* aborted_slot = impl_->state->slot_at_seq(aborted_seq);
            aborted_slot->seq.store(aborted_seq * 2ULL - 1ULL, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            aborted_slot->event_seq.store(aborted_seq, std::memory_order_relaxed);
            aborted_slot->timestamp_ns.store(ts_ns, std::memory_order_relaxed);
            aborted_slot->sender_pid.store(0, std::memory_order_relaxed);
            aborted_slot->topic_hash.store(0, std::memory_order_relaxed);
            aborted_slot->event_type.store(static_cast<uint16_t>(ShmEventType::INTERNAL_SKIP), std::memory_order_relaxed);
            aborted_slot->user_code.store(0, std::memory_order_relaxed);
            aborted_slot->topic_len.store(0, std::memory_order_relaxed);
            aborted_slot->key_len.store(0, std::memory_order_relaxed);
            aborted_slot->payload_len.store(0, std::memory_order_relaxed);
            aborted_slot->seq.store(aborted_seq * 2ULL, std::memory_order_release);
            if (impl_->state->hdr->write_seq.load(std::memory_order_relaxed) < aborted_seq) {
                impl_->state->hdr->write_seq.store(aborted_seq, std::memory_order_release);
            }
            impl_->state->hdr->in_progress_seq.store(0, std::memory_order_relaxed);
            impl_->state->hdr->crashed_writer_recoveries.fetch_add(1, std::memory_order_relaxed);
        } else if (guard.recovered()) {
            impl_->state->hdr->crashed_writer_recoveries.fetch_add(1, std::memory_order_relaxed);
        }

        const uint64_t next_seq = impl_->state->hdr->write_seq.load(std::memory_order_relaxed) + 1ULL;
        ShmEventSlotHeader* slot = impl_->state->slot_at_seq(next_seq);
        SharedByte* data_dst = EventBusState::slot_data_ptr(slot);

        impl_->state->hdr->in_progress_seq.store(next_seq, std::memory_order_relaxed);

        slot->seq.store(next_seq * 2ULL - 1ULL, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);

        slot->event_seq.store(next_seq, std::memory_order_relaxed);
        slot->timestamp_ns.store(ts_ns, std::memory_order_relaxed);
        slot->sender_pid.store(CShmRobustMutex::current_pid(), std::memory_order_relaxed);
        slot->topic_hash.store(t_hash, std::memory_order_relaxed);
        slot->event_type.store(static_cast<uint16_t>(type), std::memory_order_relaxed);
        slot->user_code.store(user_code, std::memory_order_relaxed);
        slot->topic_len.store(static_cast<uint32_t>(topic.size()), std::memory_order_relaxed);
        slot->key_len.store(static_cast<uint32_t>(key_len), std::memory_order_relaxed);
        slot->payload_len.store(static_cast<uint32_t>(payload_len), std::memory_order_relaxed);

        size_t off = 0;
        if (!topic.empty()) {
            write_bytes(data_dst + off, topic.data(), topic.size());
            off += topic.size();
        }
        if (key_len > 0) {
            write_bytes(data_dst + off, key_data, key_len);
            off += key_len;
        }
        if (payload_len > 0) {
            write_bytes(data_dst + off, payload_data, payload_len);
        }

        slot->seq.store(next_seq * 2ULL, std::memory_order_release);
        impl_->state->hdr->write_seq.store(next_seq, std::memory_order_release);
        impl_->state->hdr->in_progress_seq.store(0, std::memory_order_relaxed);
        assigned_seq = next_seq;
    }

    impl_->state->ring_doorbell();
    return assigned_seq;
}

uint64_t CShmEventBus::publish(ShmEventType type,
                               std::string_view topic,
                               const std::vector<uint8_t>& key_bytes,
                               const std::vector<uint8_t>& payload_bytes,
                               uint16_t user_code)
{
    return publish(type, topic,
                   key_bytes.data(), key_bytes.size(),
                   payload_bytes.data(), payload_bytes.size(),
                   user_code);
}

uint64_t CShmEventBus::publish_upsert(std::string_view topic,
                                      const std::vector<uint8_t>& pk_bytes,
                                      const std::vector<uint8_t>& inline_payload)
{
    return publish(ShmEventType::UPSERT, topic, pk_bytes, inline_payload);
}

uint64_t CShmEventBus::publish_erase(std::string_view topic, const std::vector<uint8_t>& pk_bytes) {
    return publish(ShmEventType::ERASE, topic, pk_bytes);
}

CShmEventSubscriber CShmEventBus::create_subscriber(std::string topic_filter,
                                                    bool from_latest,
                                                    bool ignore_self) const
{
    return CShmEventSubscriber(*this, std::move(topic_filter), from_latest, ignore_self);
}

void CShmEventBus::wake_all() const noexcept {
    if (impl_) {
        impl_->state->ring_doorbell();
    }
}

uint64_t CShmEventBus::latest_seq() const noexcept {
    return (impl_ && impl_->state->hdr) ? impl_->state->hdr->write_seq.load(std::memory_order_acquire) : 0;
}

uint32_t CShmEventBus::capacity() const noexcept {
    return impl_ ? impl_->state->capacity : 0;
}

uint32_t CShmEventBus::max_data_bytes() const noexcept {
    return impl_ ? impl_->state->max_data_bytes : 0;
}

const std::string& CShmEventBus::name() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->state->raw_name : kEmpty;
}

uint64_t CShmEventBus::writer_recovery_count() const noexcept {
    return (impl_ && impl_->state->hdr)
               ? static_cast<uint64_t>(impl_->state->hdr->crashed_writer_recoveries.load(std::memory_order_relaxed))
               : 0;
}

bool CShmEventBus::remove(const std::string& bus_name) noexcept try {
    const bool ok_mtx = CShmRobustMutex::remove(bus_name + "_evbus_v2_wmtx");
#ifdef _WIN32
    return ok_mtx;
#else
    const std::string san = CShmRobustMutex::sanitize_name(bus_name);
    if (san.empty()) {
        return false;
    }
    const std::string shm_p = "/dss_evbus_v2_" + san;
    const bool ok_bus = (::shm_unlink(shm_p.c_str()) == 0 || errno == ENOENT);
    return ok_mtx && ok_bus;
#endif
} catch (...) {
    return false;
}

uint64_t CShmEventBus::fnv1a_64(const char* data, size_t len) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint8_t>(data[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

CShmEventSubscriber::CShmEventSubscriber(const CShmEventBus& bus,
                                         std::string topic_filter,
                                         bool from_latest,
                                         bool ignore_self)
    : impl_(std::make_unique<Impl>(bus, std::move(topic_filter), from_latest, ignore_self)) {}

CShmEventSubscriber::~CShmEventSubscriber() noexcept = default;
CShmEventSubscriber::CShmEventSubscriber(CShmEventSubscriber&& other) noexcept = default;
CShmEventSubscriber& CShmEventSubscriber::operator=(CShmEventSubscriber&& other) noexcept = default;

void CShmEventSubscriber::seek_to_latest() noexcept {
    if (!impl_ || !impl_->state->bus) {
        return;
    }
    impl_->state->next_read_seq = impl_->state->bus->latest_seq() + 1ULL;
}

void CShmEventSubscriber::seek_to_oldest() noexcept {
    if (!impl_ || !impl_->state->bus) {
        return;
    }
    const uint64_t latest = impl_->state->bus->latest_seq();
    const uint64_t cap = static_cast<uint64_t>(impl_->state->bus->capacity);
    impl_->state->next_read_seq = (latest >= cap) ? (latest - cap + 1ULL) : 1ULL;
}

bool Subscription::try_pop(ShmEvent& out_event, uint64_t* out_dropped) {
    if (!bus) {
        if (out_dropped) {
            *out_dropped = 0;
        }
        return false;
    }
    uint64_t dropped = 0;
    uint64_t cursor = next_read_seq.load(std::memory_order_relaxed);
    const bool ok = bus->try_read_next_lock_free(
        cursor,
        has_topic_filter,
        topic_filter_hash,
        topic_filter,
        ignore_self,
        self_pid,
        out_event,
        dropped);
    next_read_seq.store(cursor, std::memory_order_relaxed);
    total_dropped.fetch_add(dropped, std::memory_order_relaxed);
    if (out_dropped) {
        *out_dropped = dropped;
    }
    return ok;
}

bool Subscription::wait_pop(ShmEvent& out_event,
                                   int64_t timeout_ms,
                                   uint64_t* out_dropped,
                                   const std::atomic<bool>* cancel_flag)
{
    if (!bus) {
        if (out_dropped) {
            *out_dropped = 0;
        }
        return false;
    }

    uint64_t dropped_accum = 0;
    const bool infinite = (timeout_ms < 0);
    const auto start = std::chrono::steady_clock::now();
    const auto last = std::chrono::steady_clock::time_point::max();
    const auto max_ms = std::chrono::duration_cast<std::chrono::milliseconds>(last - start).count();
    const auto deadline = (infinite || (timeout_ms > max_ms))
                              ? last : (start + std::chrono::milliseconds(timeout_ms));

    for (;;) {
        const uint32_t observed_epoch = bus->load_doorbell_epoch();

        uint64_t d = 0;
        if (try_pop(out_event, &d)) {
            dropped_accum += d;
            if (out_dropped) {
                *out_dropped = dropped_accum;
            }
            return true;
        }
        dropped_accum += d;

        if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
            if (out_dropped) {
                *out_dropped = dropped_accum;
            }
            return false;
        }
        if (timeout_ms == 0) {
            if (out_dropped) {
                *out_dropped = dropped_accum;
            }
            return false;
        }

        int64_t wait_slice_ms = -1;
        if (!infinite) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                if (out_dropped) {
                    *out_dropped = dropped_accum;
                }
                return false;
            }
            wait_slice_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            if (wait_slice_ms <= 0) {
                wait_slice_ms = 1;
            }
        }
        if (cancel_flag && (wait_slice_ms < 0 || wait_slice_ms > 20)) {
            wait_slice_ms = 20;
        }

        bus->wait_doorbell(observed_epoch, wait_slice_ms);
    }
}

bool CShmEventSubscriber::try_pop(ShmEvent& event, uint64_t* dropped) {
    if (dropped != nullptr) {
        *dropped = 0U;
    }
    if (!impl_) {
        return false;
    }
    return impl_->state->try_pop(event, dropped);
}

bool CShmEventSubscriber::wait_pop(ShmEvent& event, int64_t timeout_ms, uint64_t* dropped,
                                   const std::atomic<bool>* cancel_flag) {
    if (dropped != nullptr) {
        *dropped = 0U;
    }
    if (!impl_) {
        return false;
    }
    return impl_->state->wait_pop(event, timeout_ms, dropped, cancel_flag);
}

size_t CShmEventSubscriber::drain(std::vector<ShmEvent>& out_events,
                                  size_t max_count,
                                  uint64_t* out_dropped)
{
    out_events.clear();
    uint64_t dropped_sum = 0;
    ShmEvent ev;
    while (max_count == 0 || out_events.size() < max_count) {
        uint64_t d = 0;
        if (!try_pop(ev, &d)) {
            dropped_sum += d;
            break;
        }
        dropped_sum += d;
        out_events.push_back(std::move(ev));
    }
    if (out_dropped) {
        *out_dropped = dropped_sum;
    }
    return out_events.size();
}

uint64_t CShmEventSubscriber::next_seq() const noexcept {
    return impl_ ? impl_->state->next_read_seq.load(std::memory_order_relaxed) : 0U;
}

uint64_t CShmEventSubscriber::total_dropped() const noexcept {
    return impl_ ? impl_->state->total_dropped.load(std::memory_order_relaxed) : 0U;
}

const std::string& CShmEventSubscriber::topic_filter() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->state->topic_filter : kEmpty;
}

void CShmEventSubscriber::start_listener(std::function<void(const ShmEvent&)> cb,
                                         std::function<void(uint64_t)> on_lag)
{
    if (!impl_) {
        return;
    }
    impl_->stop_listener();
    if (!cb || impl_->listener_thread.joinable()) {
        return;
    }
    impl_->state->stop_flag.store(false, std::memory_order_release);
    impl_->listener_thread = std::thread([state = impl_->state, cb = std::move(cb), on_lag = std::move(on_lag)]() {
        try {
            ShmEvent ev;
            while (!state->stop_flag.load(std::memory_order_acquire)) {
                uint64_t dropped = 0;
                const bool received = state->wait_pop(ev, 50, &dropped, &state->stop_flag);
                if ((dropped > 0U) && on_lag) {
                    on_lag(dropped);
                }
                if (received && !state->stop_flag.load(std::memory_order_acquire)) {
                    cb(ev);
                }
            }
        } catch (...) {
            // Exceptions must never cross the listener thread boundary.
            state->stop_flag.store(true, std::memory_order_release);
        }
    });
}

void CShmEventSubscriber::stop_listener() noexcept {
    if (impl_) {
        impl_->stop_listener();
    }
}

bool CShmEventSubscriber::is_listening() const noexcept {
    return impl_ && !impl_->state->stop_flag.load(std::memory_order_acquire) && impl_->listener_thread.joinable();
}

} // namespace DSS
