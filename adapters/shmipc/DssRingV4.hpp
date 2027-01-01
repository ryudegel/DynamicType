#ifndef DSS_SHMIPC_DSS_RING_V4_HPP
#define DSS_SHMIPC_DSS_RING_V4_HPP

#ifndef SHM_IPC_NO_BOOST
#define SHM_IPC_NO_BOOST 1
#endif
#include <ShmRingV4.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace DSS::shmipc {

static_assert(shm_ipc_v4::RING_V4_VERSION == 5U, "Review ShmRingV4 ABI before upgrading");
static_assert(shm_ipc_v4::MAX_INLINE_PAYLOAD_V4 == 2048U, "Review inline capacity before upgrading");

enum class Origin : std::uint8_t { Application, AgentDds };

// Use the topic hash agreed by the ShmIPC participants. The sender owns
// sequence numbering. Zero versions mean that the sender did not supply them.
struct Event final {
    std::uint64_t topic_hash{0U};
    std::uint64_t sender_instance_id{0U};
    std::uint64_t source_event_seq{0U};
    std::uint64_t data_version{0U};
    std::uint64_t pk_generation{0U};
    Origin origin{Origin::Application};
    std::uint32_t lock_timeout_us{250U};
};

enum class Outcome : std::uint8_t {
    InvalidInput, StoreRejected, StoredTooLarge, StoredRingRejected, StoredPublished
};

struct Result final {
    Outcome outcome{Outcome::InvalidInput};
    // Empty if publish_sync was never attempted.
    std::optional<shm_ipc_v4::PublishResultV4> ring_result{};
    std::uint64_t committed_seq{0U};

    [[nodiscard]] bool stored() const noexcept
    {
        return (outcome == Outcome::StoredTooLarge) || (outcome == Outcome::StoredRingRejected) ||
               (outcome == Outcome::StoredPublished);
    }
    [[nodiscard]] bool published() const noexcept
    {
        return outcome == Outcome::StoredPublished;
    }
};

// This operation is for a previously committed, immutable CDR snapshot.
// An inline copy prevents a later write to the same PK changing this event.
// Consumers poll try_pop_filtered and must handle OVERRUN_LAPPED explicitly.
// COMPLETE means committed to the ring, not delivered to every subscriber.
[[nodiscard]] inline Result publish_stored(shm_ipc_v4::ShmRingV4Bus& ring, const Event& event,
                                          const std::vector<std::uint8_t>& cdr) noexcept
{
    Result result{};
    if (cdr.empty() || (event.sender_instance_id == 0U)) {
        result.outcome = Outcome::InvalidInput;
    } else if (cdr.size() > shm_ipc_v4::MAX_INLINE_PAYLOAD_V4) {
        result.outcome = Outcome::StoredTooLarge;
    } else {
        const std::uint32_t from = (event.origin == Origin::AgentDds)
            ? shm_ipc_v4::SLOT_FLAG_FROM_AGENT_DDS : shm_ipc_v4::SLOT_FLAG_FROM_APP;
        const auto status = ring.publish_sync(
            event.topic_hash, event.sender_instance_id, event.source_event_seq, cdr.data(),
            cdr.size(), shm_ipc_v4::SLOT_FLAG_DATA | from, event.data_version,
            event.pk_generation, event.lock_timeout_us, &result.committed_seq);
        result.ring_result = status;
        result.outcome = (status == shm_ipc_v4::PublishResultV4::COMPLETE)
            ? Outcome::StoredPublished : Outcome::StoredRingRejected;
    }
    return result;
}

// Explicit invalidations for peers that want the latest state, including for
// large records. Payload is the complete composite key. It is never a CDR
// sample. A concurrent update or reinsert can supersede even a deletion, so
// consumers must re-read this key before acting on the notification.
enum class Change : std::uint8_t { Refresh, Erased };

[[nodiscard]] inline shm_ipc_v4::PublishResultV4 notify_key(
    shm_ipc_v4::ShmRingV4Bus& ring, const Event& event,
    const std::vector<std::uint8_t>& pk, const Change change) noexcept
{
    auto result{shm_ipc_v4::PublishResultV4::INVALID_ARGUMENT};
    if ((!pk.empty()) && (pk.size() <= shm_ipc_v4::MAX_INLINE_PAYLOAD_V4) &&
        (event.sender_instance_id != 0U)) {
        const std::uint32_t origin{(event.origin == Origin::AgentDds)
            ? shm_ipc_v4::SLOT_FLAG_FROM_AGENT_DDS : shm_ipc_v4::SLOT_FLAG_FROM_APP};
        const std::uint32_t operation{(change == Change::Erased)
            ? shm_ipc_v4::SLOT_FLAG_DELETE : shm_ipc_v4::SLOT_FLAG_PK_REF};
        result = ring.publish_sync(event.topic_hash, event.sender_instance_id,
            event.source_event_seq, pk.data(), pk.size(), operation | origin,
            event.data_version, event.pk_generation, event.lock_timeout_us);
    }
    return result;
}

// Store is DssDomainShmStore or an equivalent raw-store interface. The caller
// keeps inputs unchanged until return. No store lock is held during publication.
// Storage and publication are separate commits. Retry only publish_stored with
// the same snapshot and event identity when a ring attempt was rejected.
template<class Store, std::size_t N>
[[nodiscard]] Result upsert_and_publish(
    Store& store, shm_ipc_v4::ShmRingV4Bus& ring, const Event& event,
    const std::string& topic, const std::vector<std::uint8_t>& pk,
    const std::array<std::vector<std::uint8_t>, N>& conditions, const std::size_t count,
    const std::vector<std::uint8_t>& cdr)
{
    Result result{};
    if (topic.empty() || cdr.empty() || (count > N) || (event.sender_instance_id == 0U)) {
        result.outcome = Outcome::InvalidInput;
    } else if (!store.upsert_raw(topic, pk, conditions, count, cdr)) {
        result.outcome = Outcome::StoreRejected;
    } else {
        result = publish_stored(ring, event, cdr);
    }
    return result;
}

} // namespace DSS::shmipc
#endif
