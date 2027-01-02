#ifndef DSS_PUBLIC_CSHMEVENTBUS_H
#define DSS_PUBLIC_CSHMEVENTBUS_H

#include "DssExport.h"
#include "CShmRobustMutex.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

DSS_PUSH_DLL_WARNINGS

namespace DSS {

enum class ShmEventType : uint16_t {
    INTERNAL_SKIP = 0,
    UPSERT        = 1,
    ERASE         = 2,
    CLEAR         = 3,
    SCHEMA_UPDATE = 4,
    CUSTOM        = 100
};

struct ShmEvent {
    uint64_t seq = 0;
    uint64_t timestamp_ns = 0;
    int64_t  sender_pid = 0;
    ShmEventType type = ShmEventType::CUSTOM;
    uint16_t user_code = 0;
    std::string topic;
    std::vector<uint8_t> key_bytes;
    std::vector<uint8_t> payload_bytes;
};

class CShmEventBus;

class DSS_API CShmEventSubscriber {
public:
    CShmEventSubscriber(const CShmEventBus& bus,
                        std::string topic_filter = "",
                        bool from_latest = true,
                        bool ignore_self = false);
    ~CShmEventSubscriber() noexcept;

    CShmEventSubscriber(const CShmEventSubscriber&) = delete;
    CShmEventSubscriber& operator=(const CShmEventSubscriber&) = delete;
    CShmEventSubscriber(CShmEventSubscriber&& other) noexcept;
    CShmEventSubscriber& operator=(CShmEventSubscriber&& other) noexcept;

    bool try_pop(ShmEvent& out_event, uint64_t* out_dropped = nullptr);

    bool wait_pop(ShmEvent& out_event,
                  int64_t timeout_ms = -1,
                  uint64_t* out_dropped = nullptr,
                  const std::atomic<bool>* cancel_flag = nullptr);

    size_t drain(std::vector<ShmEvent>& out_events,
                 size_t max_count = 0,
                 uint64_t* out_dropped = nullptr);

    void seek_to_latest() noexcept;
    void seek_to_oldest() noexcept;

    uint64_t next_seq() const noexcept;
    uint64_t total_dropped() const noexcept;
    const std::string& topic_filter() const noexcept;

    void start_listener(std::function<void(const ShmEvent&)> cb,
                        std::function<void(uint64_t)> on_lag = nullptr);
    void stop_listener() noexcept;
    bool is_listening() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class DSS_API CShmEventBus {
public:
    static constexpr uint32_t DEFAULT_CAPACITY = 1024;
    static constexpr uint32_t DEFAULT_MAX_DATA_BYTES = 1024;
    static constexpr uint32_t MIN_CAPACITY = 16;

    explicit CShmEventBus(const std::string& bus_name,
                          uint32_t capacity = DEFAULT_CAPACITY,
                          uint32_t max_data_bytes = DEFAULT_MAX_DATA_BYTES);
    ~CShmEventBus() noexcept;

    CShmEventBus(const CShmEventBus&) = delete;
    CShmEventBus& operator=(const CShmEventBus&) = delete;

    uint64_t publish(ShmEventType type,
                     std::string_view topic,
                     const uint8_t* key_data = nullptr,
                     size_t key_len = 0,
                     const uint8_t* payload_data = nullptr,
                     size_t payload_len = 0,
                     uint16_t user_code = 0);

    uint64_t publish(ShmEventType type,
                     std::string_view topic,
                     const std::vector<uint8_t>& key_bytes,
                     const std::vector<uint8_t>& payload_bytes = {},
                     uint16_t user_code = 0);

    uint64_t publish_upsert(std::string_view topic,
                            const std::vector<uint8_t>& pk_bytes,
                            const std::vector<uint8_t>& inline_payload = {});

    uint64_t publish_erase(std::string_view topic, const std::vector<uint8_t>& pk_bytes);

    CShmEventSubscriber create_subscriber(std::string topic_filter = "",
                                          bool from_latest = true,
                                          bool ignore_self = false) const;

    void wake_all() const noexcept;
    uint64_t latest_seq() const noexcept;
    uint32_t capacity() const noexcept;
    uint32_t max_data_bytes() const noexcept;
    const std::string& name() const noexcept;
    uint64_t writer_recovery_count() const noexcept;

    static bool remove(const std::string& bus_name) noexcept;
    static uint64_t fnv1a_64(const char* data, size_t len) noexcept;

private:
    friend class CShmEventSubscriber;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace DSS

DSS_POP_DLL_WARNINGS

#endif // DSS_PUBLIC_CSHMEVENTBUS_H
