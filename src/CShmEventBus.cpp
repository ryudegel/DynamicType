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
#include <chrono>
#include <climits>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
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

#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

namespace DSS {

namespace {

static constexpr uint64_t SHM_EVBUS_MAGIC = 0x4453455642555331ULL; // "DSEVBUS1"
static constexpr uint32_t SHM_EVBUS_VERSION = 1;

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
    uint64_t pad[7];
};
static_assert(sizeof(ShmEventBusHeader) == 128, "ShmEventBusHeader must be 128 bytes");

struct alignas(64) ShmEventSlotHeader {
    std::atomic<uint64_t> seq; // Seqlock: odd = writing, even = committed (event_seq * 2)
    uint64_t event_seq;
    uint64_t timestamp_ns;
    int64_t  sender_pid;
    uint64_t topic_hash;
    uint16_t event_type;
    uint16_t user_code;
    uint32_t topic_len;
    uint32_t key_len;
    uint32_t payload_len;
    uint64_t reserved;
};
static_assert(sizeof(ShmEventSlotHeader) == 64, "ShmEventSlotHeader must be 64 bytes");

uint32_t next_power_of_two(uint32_t v) noexcept {
    if (v <= 1) return 1;
    --v;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1;
}

uint32_t align_up_u32(uint32_t v, uint32_t align) noexcept {
    return (v + align - 1u) & ~(align - 1u);
}

uint64_t now_wall_ns() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

} // namespace

struct CShmEventBus::Impl {
    std::string raw_name;
    std::string sanitized_name;
    int64_t self_pid = 0;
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
    HANDLE doorbell_events[WIN_DOORBELL_PHASES]{};
#else
    std::string shm_name;
    int fd = -1;
#endif

    Impl(const std::string& bus_name, uint32_t cap, uint32_t max_data)
        : raw_name(bus_name),
          sanitized_name(CShmRobustMutex::sanitize_name(bus_name)),
          self_pid(CShmRobustMutex::current_pid()),
          write_mtx(bus_name + "_evbus_wmtx")
    {
        if (sanitized_name.empty()) {
            throw std::invalid_argument("CShmEventBus: bus_name must not be empty");
        }
        const uint32_t req_cap = next_power_of_two(std::max(cap, CShmEventBus::MIN_CAPACITY));
        const uint32_t req_data = align_up_u32(std::max<uint32_t>(max_data, 64u), 64u);
        open_or_create(req_cap, req_data);
    }

    ~Impl() noexcept {
        close_res();
    }

    ShmEventSlotHeader* slot_at_seq(uint64_t event_seq) const noexcept {
        const size_t idx = static_cast<size_t>((event_seq - 1ULL) & static_cast<uint64_t>(capacity_mask));
        return reinterpret_cast<ShmEventSlotHeader*>(slots_base + idx * static_cast<size_t>(slot_stride));
    }

    static uint8_t* slot_data_ptr(ShmEventSlotHeader* slot) noexcept {
        return reinterpret_cast<uint8_t*>(slot) + sizeof(ShmEventSlotHeader);
    }

    static const uint8_t* slot_data_ptr(const ShmEventSlotHeader* slot) noexcept {
        return reinterpret_cast<const uint8_t*>(slot) + sizeof(ShmEventSlotHeader);
    }

    uint32_t load_doorbell_epoch() const noexcept {
        return hdr ? hdr->doorbell_epoch.load(std::memory_order_acquire) : 0;
    }

    void ring_doorbell() const noexcept {
        if (!hdr) return;
        const uint32_t new_epoch = hdr->doorbell_epoch.fetch_add(1u, std::memory_order_acq_rel) + 1u;
#ifdef _WIN32
        HANDLE h_reset = doorbell_events[(new_epoch + 4u) & (WIN_DOORBELL_PHASES - 1u)];
        HANDLE h_set   = doorbell_events[new_epoch & (WIN_DOORBELL_PHASES - 1u)];
        if (h_reset) ::ResetEvent(h_reset);
        if (h_set)   ::SetEvent(h_set);
#else
        (void)new_epoch;
        (void)::syscall(SYS_futex,
                        reinterpret_cast<uint32_t*>(&hdr->doorbell_epoch),
                        FUTEX_WAKE,
                        INT_MAX,
                        nullptr,
                        nullptr,
                        0);
#endif
    }

    void wait_doorbell(uint32_t observed_epoch, int64_t wait_ms) const noexcept {
        if (!hdr || wait_ms == 0) return;
#ifdef _WIN32
        HANDLE h_wait = doorbell_events[(observed_epoch + 1u) & (WIN_DOORBELL_PHASES - 1u)];
        if (!h_wait) return;
        const DWORD slice_ms = (wait_ms < 0 || wait_ms > 2) ? 2u : static_cast<DWORD>(wait_ms);
        if (hdr->doorbell_epoch.load(std::memory_order_acquire) != observed_epoch) return;
        (void)::WaitForSingleObject(h_wait, slice_ms);
#else
        struct timespec rel_ts{};
        const struct timespec* ts_ptr = nullptr;
        if (wait_ms > 0) {
            rel_ts.tv_sec = static_cast<time_t>(wait_ms / 1000LL);
            rel_ts.tv_nsec = static_cast<long>((wait_ms % 1000LL) * 1000000LL);
            ts_ptr = &rel_ts;
        }
        (void)::syscall(SYS_futex,
                        reinterpret_cast<uint32_t*>(&hdr->doorbell_epoch),
                        FUTEX_WAIT,
                        observed_epoch,
                        ts_ptr,
                        nullptr,
                        0);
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
        if (!hdr) return false;

        for (;;) {
            const uint64_t cur_write = hdr->write_seq.load(std::memory_order_acquire);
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
                if (s1 > expected_seqlock) {
                    ++out_dropped;
                    ++cursor_seq;
                    continue;
                }
                std::this_thread::yield();
                continue;
            }

            const uint64_t ev_seq = slot->event_seq;
            const uint64_t ev_ts  = slot->timestamp_ns;
            const int64_t  ev_pid = slot->sender_pid;
            const uint64_t ev_th  = slot->topic_hash;
            const uint16_t ev_ty  = slot->event_type;
            const uint16_t ev_uc  = slot->user_code;
            const uint32_t t_len  = slot->topic_len;
            const uint32_t k_len  = slot->key_len;
            const uint32_t p_len  = slot->payload_len;

            bool skip_this = false;
            if (ev_ty == static_cast<uint16_t>(ShmEventType::INTERNAL_SKIP)) {
                skip_this = true;
            } else if (ignore_self && ev_pid == reader_pid) {
                skip_this = true;
            } else if (has_topic_filter && (ev_th != filter_hash || t_len != filter_topic.size())) {
                skip_this = true;
            }

            if (skip_this) {
                std::atomic_thread_fence(std::memory_order_acquire);
                const uint64_t s2 = slot->seq.load(std::memory_order_acquire);
                if (s2 != s1) continue;
                ++cursor_seq;
                continue;
            }

            const uint64_t total_len = static_cast<uint64_t>(t_len) +
                                       static_cast<uint64_t>(k_len) +
                                       static_cast<uint64_t>(p_len);
            if (total_len > static_cast<uint64_t>(max_data_bytes)) {
                if (slot->seq.load(std::memory_order_acquire) != s1) continue;
                ++cursor_seq;
                continue;
            }

            const uint8_t* data_src = slot_data_ptr(slot);
            if (has_topic_filter && t_len > 0 && std::memcmp(data_src, filter_topic.data(), t_len) != 0) {
                std::atomic_thread_fence(std::memory_order_acquire);
                if (slot->seq.load(std::memory_order_acquire) != s1) continue;
                ++cursor_seq;
                continue;
            }

            out_event.seq = ev_seq;
            out_event.timestamp_ns = ev_ts;
            out_event.sender_pid = ev_pid;
            out_event.type = static_cast<ShmEventType>(ev_ty);
            out_event.user_code = ev_uc;
            out_event.topic.assign(reinterpret_cast<const char*>(data_src), t_len);
            out_event.key_bytes.assign(data_src + t_len, data_src + t_len + k_len);
            out_event.payload_bytes.assign(data_src + t_len + k_len, data_src + t_len + k_len + p_len);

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
        const std::string win_shm_name = prefix + "dss_evbus_" + base_name;

        bool opened_existing = false;
        map_handle = ::OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, win_shm_name.c_str());
        if (map_handle) {
            void* view = ::MapViewOfFile(map_handle, FILE_MAP_ALL_ACCESS, 0, 0, 0);
            if (view) {
                auto* existing_hdr = static_cast<ShmEventBusHeader*>(view);
                if (existing_hdr->magic == SHM_EVBUS_MAGIC &&
                    existing_hdr->version == SHM_EVBUS_VERSION &&
                    existing_hdr->init_state.load(std::memory_order_acquire) == 2u &&
                    existing_hdr->capacity >= CShmEventBus::MIN_CAPACITY)
                {
                    capacity = existing_hdr->capacity;
                    capacity_mask = capacity - 1u;
                    max_data_bytes = existing_hdr->max_data_bytes;
                    slot_stride = existing_hdr->slot_stride;
                    mapped_bytes = sizeof(ShmEventBusHeader) + static_cast<size_t>(capacity) * static_cast<size_t>(slot_stride);
                    hdr = existing_hdr;
                    slots_base = reinterpret_cast<uint8_t*>(view) + sizeof(ShmEventBusHeader);
                    opened_existing = true;
                } else {
                    ::UnmapViewOfFile(view);
                    ::CloseHandle(map_handle);
                    map_handle = nullptr;
                }
            } else {
                ::CloseHandle(map_handle);
                map_handle = nullptr;
            }
        }

        if (!opened_existing) {
            const DWORD hi = static_cast<DWORD>((static_cast<uint64_t>(req_total) >> 32) & 0xFFFFFFFFULL);
            const DWORD lo = static_cast<DWORD>(static_cast<uint64_t>(req_total) & 0xFFFFFFFFULL);
            map_handle = ::CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, hi, lo, win_shm_name.c_str());
            if (!map_handle) {
                throw std::runtime_error("CShmEventBus: CreateFileMappingA failed (err=" +
                                         std::to_string(::GetLastError()) + ")");
            }
            void* view = ::MapViewOfFile(map_handle, FILE_MAP_ALL_ACCESS, 0, 0, req_total);
            if (!view) {
                const DWORD err = ::GetLastError();
                ::CloseHandle(map_handle);
                map_handle = nullptr;
                throw std::runtime_error("CShmEventBus: MapViewOfFile failed (err=" + std::to_string(err) + ")");
            }
            std::memset(view, 0, req_total);
            capacity = req_cap;
            capacity_mask = capacity - 1u;
            max_data_bytes = req_data;
            slot_stride = req_stride;
            mapped_bytes = req_total;
            hdr = static_cast<ShmEventBusHeader*>(view);
            slots_base = reinterpret_cast<uint8_t*>(view) + sizeof(ShmEventBusHeader);

            hdr->magic = SHM_EVBUS_MAGIC;
            hdr->version = SHM_EVBUS_VERSION;
            hdr->capacity = capacity;
            hdr->max_data_bytes = max_data_bytes;
            hdr->slot_stride = slot_stride;
            hdr->write_seq.store(0, std::memory_order_relaxed);
            hdr->in_progress_seq.store(0, std::memory_order_relaxed);
            hdr->doorbell_epoch.store(0, std::memory_order_relaxed);
            hdr->crashed_writer_recoveries.store(0, std::memory_order_relaxed);
            hdr->init_state.store(2u, std::memory_order_release);
        }

        for (size_t i = 0; i < WIN_DOORBELL_PHASES; ++i) {
            const std::string ev_name = prefix + "dss_evdb_" + base_name + "_" + std::to_string(i);
            doorbell_events[i] = ::CreateEventA(nullptr, TRUE, FALSE, ev_name.c_str());
            if (!doorbell_events[i]) {
                const DWORD err = ::GetLastError();
                close_res();
                throw std::runtime_error("CShmEventBus: CreateEventA failed (err=" + std::to_string(err) + ")");
            }
        }
#else
        shm_name = "/dss_evbus_" + sanitized_name;
        fd = ::shm_open(shm_name.c_str(), O_CREAT | O_RDWR, 0666);
        if (fd < 0) {
            throw std::runtime_error("CShmEventBus: shm_open failed for '" + shm_name +
                                     "' (errno=" + std::to_string(errno) + ")");
        }

        struct stat st{};
        if (::fstat(fd, &st) != 0) {
            const int err = errno;
            ::close(fd);
            fd = -1;
            throw std::runtime_error("CShmEventBus: fstat failed (errno=" + std::to_string(err) + ")");
        }

        bool needs_init = true;
        uint32_t final_cap = req_cap;
        uint32_t final_data = req_data;
        uint32_t final_stride = req_stride;
        size_t final_total = req_total;

        if (static_cast<size_t>(st.st_size) >= sizeof(ShmEventBusHeader)) {
            void* probe = ::mmap(nullptr, sizeof(ShmEventBusHeader), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (probe != MAP_FAILED) {
                auto* ph = static_cast<ShmEventBusHeader*>(probe);
                if (ph->magic == SHM_EVBUS_MAGIC &&
                    ph->version == SHM_EVBUS_VERSION &&
                    ph->init_state.load(std::memory_order_acquire) == 2u &&
                    ph->capacity >= CShmEventBus::MIN_CAPACITY &&
                    (ph->capacity & (ph->capacity - 1u)) == 0u &&
                    ph->slot_stride >= sizeof(ShmEventSlotHeader) + ph->max_data_bytes)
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
                (void)::munmap(probe, sizeof(ShmEventBusHeader));
            }
        }

        if (needs_init) {
            if (::ftruncate(fd, static_cast<off_t>(final_total)) != 0) {
                const int err = errno;
                ::close(fd);
                fd = -1;
                throw std::runtime_error("CShmEventBus: ftruncate failed (errno=" + std::to_string(err) + ")");
            }
            (void)::fchmod(fd, 0666);
        }

        void* mapped = ::mmap(nullptr, final_total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapped == MAP_FAILED) {
            const int err = errno;
            ::close(fd);
            fd = -1;
            throw std::runtime_error("CShmEventBus: mmap failed (errno=" + std::to_string(err) + ")");
        }

        capacity = final_cap;
        capacity_mask = capacity - 1u;
        max_data_bytes = final_data;
        slot_stride = final_stride;
        mapped_bytes = final_total;
        hdr = static_cast<ShmEventBusHeader*>(mapped);
        slots_base = static_cast<uint8_t*>(mapped) + sizeof(ShmEventBusHeader);

        if (needs_init) {
            std::memset(mapped, 0, final_total);
            hdr->magic = SHM_EVBUS_MAGIC;
            hdr->version = SHM_EVBUS_VERSION;
            hdr->capacity = capacity;
            hdr->max_data_bytes = max_data_bytes;
            hdr->slot_stride = slot_stride;
            hdr->write_seq.store(0, std::memory_order_relaxed);
            hdr->in_progress_seq.store(0, std::memory_order_relaxed);
            hdr->doorbell_epoch.store(0, std::memory_order_relaxed);
            hdr->crashed_writer_recoveries.store(0, std::memory_order_relaxed);
            hdr->init_state.store(2u, std::memory_order_release);
        }
#endif
    }

    void close_res() noexcept {
#ifdef _WIN32
        for (size_t i = 0; i < WIN_DOORBELL_PHASES; ++i) {
            if (doorbell_events[i]) {
                ::CloseHandle(doorbell_events[i]);
                doorbell_events[i] = nullptr;
            }
        }
        if (hdr) {
            ::UnmapViewOfFile(hdr);
            hdr = nullptr;
            slots_base = nullptr;
        }
        if (map_handle) {
            ::CloseHandle(map_handle);
            map_handle = nullptr;
        }
#else
        if (hdr && mapped_bytes > 0) {
            (void)::munmap(hdr, mapped_bytes);
            hdr = nullptr;
            slots_base = nullptr;
            mapped_bytes = 0;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
#endif
    }
};

struct CShmEventSubscriber::Impl {
    const CShmEventBus* bus = nullptr;
    std::string topic_filter;
    uint64_t topic_filter_hash = 0;
    bool has_topic_filter = false;
    bool ignore_self = false;
    int64_t self_pid = 0;
    uint64_t next_read_seq = 1;
    uint64_t total_dropped = 0;

    std::atomic<bool> stop_flag{false};
    std::thread listener_thread;

    Impl(const CShmEventBus& b, std::string tf, bool from_latest, bool ign_self)
        : bus(&b),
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
            const uint64_t cap = static_cast<uint64_t>(bus->capacity());
            next_read_seq = (latest >= cap) ? (latest - cap + 1ULL) : 1ULL;
        }
    }

    ~Impl() noexcept {
        stop_listener();
    }

    void stop_listener() noexcept {
        stop_flag.store(true, std::memory_order_release);
        if (listener_thread.joinable()) {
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
    if (!impl_ || !impl_->hdr || type == ShmEventType::INTERNAL_SKIP) return 0;
    if ((key_len > 0 && !key_data) || (payload_len > 0 && !payload_data)) return 0;

    const size_t total_data_len = topic.size() + key_len + payload_len;
    if (total_data_len > static_cast<size_t>(impl_->max_data_bytes)) {
        return 0;
    }

    const uint64_t t_hash = fnv1a_64(topic.data(), topic.size());
    const uint64_t ts_ns = now_wall_ns();
    uint64_t assigned_seq = 0;

    {
        CShmRobustLockGuard guard(impl_->write_mtx);

        const uint64_t aborted_seq = impl_->hdr->in_progress_seq.load(std::memory_order_relaxed);
        if (aborted_seq != 0) {
            ShmEventSlotHeader* aborted_slot = impl_->slot_at_seq(aborted_seq);
            aborted_slot->event_seq = aborted_seq;
            aborted_slot->timestamp_ns = ts_ns;
            aborted_slot->sender_pid = 0;
            aborted_slot->topic_hash = 0;
            aborted_slot->event_type = static_cast<uint16_t>(ShmEventType::INTERNAL_SKIP);
            aborted_slot->user_code = 0;
            aborted_slot->topic_len = 0;
            aborted_slot->key_len = 0;
            aborted_slot->payload_len = 0;
            aborted_slot->seq.store(aborted_seq * 2ULL, std::memory_order_release);
            if (impl_->hdr->write_seq.load(std::memory_order_relaxed) < aborted_seq) {
                impl_->hdr->write_seq.store(aborted_seq, std::memory_order_release);
            }
            impl_->hdr->in_progress_seq.store(0, std::memory_order_relaxed);
            impl_->hdr->crashed_writer_recoveries.fetch_add(1, std::memory_order_relaxed);
        } else if (guard.recovered()) {
            impl_->hdr->crashed_writer_recoveries.fetch_add(1, std::memory_order_relaxed);
        }

        const uint64_t next_seq = impl_->hdr->write_seq.load(std::memory_order_relaxed) + 1ULL;
        ShmEventSlotHeader* slot = impl_->slot_at_seq(next_seq);
        uint8_t* data_dst = Impl::slot_data_ptr(slot);

        impl_->hdr->in_progress_seq.store(next_seq, std::memory_order_relaxed);

        slot->seq.store(next_seq * 2ULL - 1ULL, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);

        slot->event_seq = next_seq;
        slot->timestamp_ns = ts_ns;
        slot->sender_pid = impl_->self_pid;
        slot->topic_hash = t_hash;
        slot->event_type = static_cast<uint16_t>(type);
        slot->user_code = user_code;
        slot->topic_len = static_cast<uint32_t>(topic.size());
        slot->key_len = static_cast<uint32_t>(key_len);
        slot->payload_len = static_cast<uint32_t>(payload_len);

        size_t off = 0;
        if (!topic.empty()) {
            std::memcpy(data_dst + off, topic.data(), topic.size());
            off += topic.size();
        }
        if (key_len > 0) {
            std::memcpy(data_dst + off, key_data, key_len);
            off += key_len;
        }
        if (payload_len > 0) {
            std::memcpy(data_dst + off, payload_data, payload_len);
        }

        slot->seq.store(next_seq * 2ULL, std::memory_order_release);
        impl_->hdr->write_seq.store(next_seq, std::memory_order_release);
        impl_->hdr->in_progress_seq.store(0, std::memory_order_relaxed);
        assigned_seq = next_seq;
    }

    impl_->ring_doorbell();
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
    if (impl_) impl_->ring_doorbell();
}

uint64_t CShmEventBus::latest_seq() const noexcept {
    return (impl_ && impl_->hdr) ? impl_->hdr->write_seq.load(std::memory_order_acquire) : 0;
}

uint32_t CShmEventBus::capacity() const noexcept {
    return impl_ ? impl_->capacity : 0;
}

uint32_t CShmEventBus::max_data_bytes() const noexcept {
    return impl_ ? impl_->max_data_bytes : 0;
}

const std::string& CShmEventBus::name() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->raw_name : kEmpty;
}

uint64_t CShmEventBus::writer_recovery_count() const noexcept {
    return (impl_ && impl_->hdr)
               ? static_cast<uint64_t>(impl_->hdr->crashed_writer_recoveries.load(std::memory_order_relaxed))
               : 0;
}

bool CShmEventBus::remove(const std::string& bus_name) noexcept {
    const bool ok_mtx = CShmRobustMutex::remove(bus_name + "_evbus_wmtx");
#ifdef _WIN32
    return ok_mtx;
#else
    const std::string san = CShmRobustMutex::sanitize_name(bus_name);
    if (san.empty()) return false;
    const std::string shm_p = "/dss_evbus_" + san;
    const bool ok_bus = (::shm_unlink(shm_p.c_str()) == 0 || errno == ENOENT);
    return ok_mtx && ok_bus;
#endif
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
    if (!impl_ || !impl_->bus) return;
    impl_->next_read_seq = impl_->bus->latest_seq() + 1ULL;
}

void CShmEventSubscriber::seek_to_oldest() noexcept {
    if (!impl_ || !impl_->bus) return;
    const uint64_t latest = impl_->bus->latest_seq();
    const uint64_t cap = static_cast<uint64_t>(impl_->bus->capacity());
    impl_->next_read_seq = (latest >= cap) ? (latest - cap + 1ULL) : 1ULL;
}

bool CShmEventSubscriber::try_pop(ShmEvent& out_event, uint64_t* out_dropped) {
    if (!impl_ || !impl_->bus || !impl_->bus->impl_) {
        if (out_dropped) *out_dropped = 0;
        return false;
    }
    uint64_t dropped = 0;
    const bool ok = impl_->bus->impl_->try_read_next_lock_free(
        impl_->next_read_seq,
        impl_->has_topic_filter,
        impl_->topic_filter_hash,
        impl_->topic_filter,
        impl_->ignore_self,
        impl_->self_pid,
        out_event,
        dropped);
    impl_->total_dropped += dropped;
    if (out_dropped) *out_dropped = dropped;
    return ok;
}

bool CShmEventSubscriber::wait_pop(ShmEvent& out_event,
                                   int64_t timeout_ms,
                                   uint64_t* out_dropped,
                                   const std::atomic<bool>* cancel_flag)
{
    if (!impl_ || !impl_->bus || !impl_->bus->impl_) {
        if (out_dropped) *out_dropped = 0;
        return false;
    }

    uint64_t dropped_accum = 0;
    const bool infinite = (timeout_ms < 0);
    const auto deadline = infinite
                              ? std::chrono::steady_clock::time_point::max()
                              : (std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms));

    for (;;) {
        const uint32_t observed_epoch = impl_->bus->impl_->load_doorbell_epoch();

        uint64_t d = 0;
        if (try_pop(out_event, &d)) {
            dropped_accum += d;
            if (out_dropped) *out_dropped = dropped_accum;
            return true;
        }
        dropped_accum += d;

        if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
            if (out_dropped) *out_dropped = dropped_accum;
            return false;
        }
        if (timeout_ms == 0) {
            if (out_dropped) *out_dropped = dropped_accum;
            return false;
        }

        int64_t wait_slice_ms = -1;
        if (!infinite) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                if (out_dropped) *out_dropped = dropped_accum;
                return false;
            }
            wait_slice_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            if (wait_slice_ms <= 0) wait_slice_ms = 1;
        }
        if (cancel_flag && (wait_slice_ms < 0 || wait_slice_ms > 20)) {
            wait_slice_ms = 20;
        }

        impl_->bus->impl_->wait_doorbell(observed_epoch, wait_slice_ms);
    }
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
    if (out_dropped) *out_dropped = dropped_sum;
    return out_events.size();
}

uint64_t CShmEventSubscriber::next_seq() const noexcept {
    return impl_ ? impl_->next_read_seq : 0;
}

uint64_t CShmEventSubscriber::total_dropped() const noexcept {
    return impl_ ? impl_->total_dropped : 0;
}

const std::string& CShmEventSubscriber::topic_filter() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->topic_filter : kEmpty;
}

void CShmEventSubscriber::start_listener(std::function<void(const ShmEvent&)> cb,
                                         std::function<void(uint64_t)> on_lag)
{
    if (!impl_) return;
    impl_->stop_listener();
    if (!cb) return;
    impl_->stop_flag.store(false, std::memory_order_release);
    impl_->listener_thread = std::thread([this, cb = std::move(cb), on_lag = std::move(on_lag)]() {
        ShmEvent ev;
        while (!impl_->stop_flag.load(std::memory_order_acquire)) {
            uint64_t dropped = 0;
            if (wait_pop(ev, 50, &dropped, &impl_->stop_flag)) {
                if (dropped > 0 && on_lag) on_lag(dropped);
                cb(ev);
            } else if (dropped > 0 && on_lag) {
                on_lag(dropped);
            }
        }
    });
}

void CShmEventSubscriber::stop_listener() noexcept {
    if (impl_) impl_->stop_listener();
}

bool CShmEventSubscriber::is_listening() const noexcept {
    return impl_ && impl_->listener_thread.joinable();
}

} // namespace DSS
