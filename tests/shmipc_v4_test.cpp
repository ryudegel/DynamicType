#include "DssRingV4.hpp"
#if !defined(DSS_RING_V4_STANDALONE_TEST)
#include "DssShmDataStore.h"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>
#if !defined(_WIN32)
#include <cerrno>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

namespace ring = shm_ipc_v4;
namespace bridge = DSS::shmipc;
using Bytes = std::vector<std::uint8_t>;
constexpr std::uint64_t epoch{111U};
constexpr std::uint64_t publisher{222U};
constexpr std::uint64_t reader{333U};
constexpr std::uint64_t topicId{444U};

void require(const bool condition, const char* const message)
{
    if (!condition) {
        throw std::runtime_error{message};
    }
}

struct RingOwner final {
    ring::RingConfigV4 config{};
    ring::ShmRingV4Bus host{};

    explicit RingOwner(const int domain, const bool isolate_stale = false)
    {
        config.domain_id = domain;
        config.slot_count = ring::MIN_RING_SLOTS_V4;
        config.hard_watermark_pct = 75U;
        config.stale_backlog_min = isolate_stale ? 1U : config.slot_count;
        config.stale_grace_ms = isolate_stale ? 0U : 300U;
        require(host.create_as_host(config, epoch, 0U, 0U, 0U), "exclusive ring creation");
    }
    ~RingOwner() noexcept
    {
        static_cast<void>(host.retire_and_detach());
        ring::ShmMappingV4::admin_unlink_stale(config.domain_id, config.ring_id);
    }
    RingOwner(const RingOwner&) = delete;
    RingOwner(RingOwner&&) = delete;
    RingOwner& operator=(const RingOwner&) = delete;
    RingOwner& operator=(RingOwner&&) = delete;
};

struct Received final {
    std::array<std::uint8_t, ring::MAX_INLINE_PAYLOAD_V4> bytes{};
    ring::PopMetaV4 meta{};
    ring::OverrunInfoV4 gap{};
    std::size_t length{0U};

    ring::PopStatusV4 read(ring::ShmRingV4Bus& receiver)
    {
        length = 0U;
        const auto status = receiver.try_pop_filtered(
            [](const std::uint64_t id) noexcept {return id == topicId;},
            bytes.data(), bytes.size(), length, &meta, &gap);
        receiver.publish_read_cursor();
        return status;
    }
    void expect(ring::ShmRingV4Bus& receiver, const Bytes& expected,
                const std::uint64_t source, const std::uint32_t origin)
    {
        require(read(receiver) == ring::PopStatusV4::OK, "pop");
        require((meta.topic_hash == topicId) && (meta.sender_instance_id == publisher) &&
                (meta.source_event_seq == source) && (meta.data_version == 7U) &&
                (meta.pk_generation == 11U) && (meta.flags == (ring::SLOT_FLAG_DATA | origin)),
                "metadata");
        require((length == expected.size()) &&
                std::equal(expected.begin(), expected.end(), bytes.begin()), "snapshot");
    }
};

#if !defined(DSS_RING_V4_STANDALONE_TEST)
void store_test(RingOwner& owner, ring::ShmRingV4Bus& receiver)
{
    const int domain = owner.config.domain_id;
    {
        DSS::DssDomainShmStore store{domain, 2U*1024U*1024U};
        const Bytes key{5U, 0U, 0U, 0U};
        const std::array<Bytes, DSS::MAX_COND_FIELDS> conditions{};
        bridge::Event event{topicId, publisher, 10U, 7U, 11U};
        const auto put = [&](const Bytes& body) {
            return bridge::upsert_and_publish(store, owner.host, event, "S", key, conditions, 0U, body);
        };
        const Bytes first{0U, 1U, 0U, 0U, 1U, 0U, 0U, 0U};
        const Bytes second{0U, 1U, 0U, 0U, 2U, 0U, 0U, 0U};
        require(put(first).published(), "first insert");
        ++event.source_event_seq;
        require(put(second).published(), "same key update");
        Bytes current{};
        require(store.get_raw_cdr_by_key("S", key, current) && (current == second), "latest store state");
        Received received{};
        received.expect(receiver, first, 10U, ring::SLOT_FLAG_FROM_APP);
        received.expect(receiver, second, 11U, ring::SLOT_FLAG_FROM_APP);
        ++event.source_event_seq;
        const Bytes large(65537U, 5U);
        const auto stored = put(large);
        require((stored.outcome == bridge::Outcome::StoredTooLarge) && stored.stored() &&
                (!stored.published()) && (!stored.ring_result.has_value()), "stored only");
        require(store.get_raw_cdr_by_key("S", key, current) && (current == large), "large stored");
        const auto rejected = put(Bytes(3U*1024U*1024U, 7U));
        require((rejected.outcome == bridge::Outcome::StoreRejected) && (!rejected.stored()),
                "storage full");
        require(store.get_raw_cdr_by_key("S", key, current) && (current == large), "rollback");
        require(received.read(receiver) == ring::PopStatusV4::EMPTY, "no false publish");
        // Opt in to latest-state semantics for an oversized sample.
        DSS::DssDomainShmStore peer{domain, 2U*1024U*1024U};
        for (const auto change : {bridge::Change::Refresh, bridge::Change::Erased}) {
            const bool removed = change == bridge::Change::Erased;
            if (removed) {
                require(store.erase_raw_by_key("S", key), "erase before notification");
            }
            ++event.source_event_seq;
            require(bridge::notify_key(owner.host, event, key, change) ==
                    ring::PublishResultV4::COMPLETE, "publish key");
            const auto op = removed ? ring::SLOT_FLAG_DELETE : ring::SLOT_FLAG_PK_REF;
            require(received.read(receiver) == ring::PopStatusV4::OK &&
                    received.meta.flags == (op | ring::SLOT_FLAG_FROM_APP) &&
                    received.length == key.size(), "notification kind and length");
            const Bytes pk(received.bytes.begin(), received.bytes.begin() + key.size());
            require(pk == key, "notification key");
            Bytes snapshot;
            const bool exists = peer.get_raw_cdr_by_key("S", pk, snapshot);
            require(removed ? !exists : (exists && snapshot == large), "re-read latest by key");
        }
        require(bridge::notify_key(owner.host, event, {}, bridge::Change::Refresh) ==
                ring::PublishResultV4::INVALID_ARGUMENT, "empty key");
        require(bridge::notify_key(owner.host, event, large, bridge::Change::Refresh) ==
                ring::PublishResultV4::INVALID_ARGUMENT, "oversized key");
    }
    static_cast<void>(DSS::DssDomainShmStore::remove_segment(domain));
}
#endif

void overrun_test(const int domain)
{
    RingOwner owner{domain, true};
    ring::ShmRingV4Bus slow;
    require(slow.attach_as_peer(owner.config, reader, 0U, 0U, true, epoch), "slow peer");
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    const Bytes cdr{0U, 1U, 0U, 0U, 1U};
    bridge::Event event{topicId, publisher, 1U, 7U, 11U};
    for (std::uint32_t i{0U}; i <= owner.config.slot_count; ++i) {
        require(bridge::publish_stored(owner.host, event, cdr).published(), "stale peer");
        ++event.source_event_seq;
    }
    Received received{};
    require((received.read(slow) == ring::PopStatusV4::OVERRUN_LAPPED) &&
            (received.gap.gap_first_seq == 1U) &&
            (received.gap.gap_last_seq == (owner.config.slot_count + 1U)) &&
            (received.gap.skipped_count == (owner.config.slot_count + 1U)) &&
            (received.length == 0U), "exact skipped range");
    require(bridge::publish_stored(owner.host, event, cdr).published(), "resume publication");
    received.expect(slow, cdr, event.source_event_seq, ring::SLOT_FLAG_FROM_APP);
}

void verify()
{
    const auto nonce = (ring::steady_now_ns_v4() ^ ring::current_pid_v4()) % 1000000000U;
    RingOwner owner{static_cast<int>(nonce) + 1000000000};
    ring::ShmRingV4Bus receiver;
    require(receiver.attach_as_peer(owner.config, reader, 0U, 0U, true, epoch), "peer attach");
    Received received{};
    bridge::Event event{topicId, publisher, 1U, 7U, 11U, bridge::Origin::AgentDds};
    const Bytes full(ring::MAX_INLINE_PAYLOAD_V4, 42U);
    const auto result = bridge::publish_stored(owner.host, event, full);
    require(result.published() && result.stored() && (result.committed_seq == 1U), "inline boundary");
    received.expect(receiver, full, 1U, ring::SLOT_FLAG_FROM_AGENT_DDS);
    const auto big = bridge::publish_stored(owner.host, event, Bytes(full.size()+1U, 7U));
    require((big.outcome == bridge::Outcome::StoredTooLarge) && (!big.ring_result.has_value()),
            "2049 bytes not truncated");
    require(bridge::publish_stored(owner.host, event, {}).outcome == bridge::Outcome::InvalidInput,
            "empty snapshot");
    require(received.read(receiver) == ring::PopStatusV4::EMPTY, "invalid input published");
    ring::ShmRingV4Bus detached;
    const auto failed = bridge::publish_stored(detached, event, full);
    require(failed.stored() && (!failed.published()) && failed.ring_result.has_value(),
            "detached publisher");
#if !defined(_WIN32)
    event.source_event_seq = 2U;
    event.origin = bridge::Origin::Application;
    const Bytes small{0U, 1U, 0U, 0U, 42U};
    const auto child = ::fork();
    require(child >= 0, "fork");
    if (child == 0) {
        ring::ShmRingV4Bus writer;
        const bool attached = writer.attach_as_peer(owner.config, publisher, 0U, 0U, false, epoch);
        const bool ok = attached && bridge::publish_stored(writer, event, small).published();
        static_cast<void>(writer.retire_and_detach());
        ::_exit(ok ? 0 : 1);
    }
    int status{0};
    pid_t done{};
    do {
        done = ::waitpid(child, &status, 0);
    } while ((done < 0) && (errno == EINTR));
    require((done == child) && WIFEXITED(status) && (WEXITSTATUS(status) == 0), "remote writer");
    received.expect(receiver, small, 2U, ring::SLOT_FLAG_FROM_APP);
#endif
#if !defined(DSS_RING_V4_STANDALONE_TEST)
    store_test(owner, receiver);
#endif
    // Stop consuming until the ring refuses admission. No PK-only fallback.
    bridge::Result last{};
    for (std::uint32_t i{0U}; i < owner.config.slot_count; ++i) {
        event.source_event_seq = 100U+i;
        last = bridge::publish_stored(owner.host, event, full);
        if (!last.published()) {
            break;
        }
    }
    require((last.outcome == bridge::Outcome::StoredRingRejected) &&
            (last.ring_result == ring::PublishResultV4::REJECTED_BACKPRESSURE) &&
            (last.committed_seq == 0U), "backpressure must reach caller");
    overrun_test(owner.config.domain_id + 1);
}

} // namespace

int main()
{
    try {
        verify();
        std::cout << "PASS ShmIPC v4 snapshot publication and rejection paths\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
