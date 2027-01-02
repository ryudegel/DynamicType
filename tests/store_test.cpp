// Integration test. Assertions remain active when built with NDEBUG.
#include "CShmRobustMutex.h"
#include "DssShmDataStore.h"
#include "Sensor.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using Store = DSS::DssDomainShmStore;
using Bytes = std::vector<std::uint8_t>;
using Conditions = std::array<Bytes, DSS::MAX_COND_FIELDS>;
constexpr std::size_t capacity = 4U * 1024U * 1024U;
constexpr std::int32_t writer_rows = 48;
static_assert(Sensor::KEY_COUNT == 2U && Sensor::COND_COUNT == 2U);
struct DerivedSensor : Sensor {};
static_assert(DSS::detail::WordIndexes<Sensor>::value);
static_assert(!DSS::detail::WordIndexes<DerivedSensor>::value);
static_assert(DSS::detail::SplitFrame<Sensor>::value);
static_assert(!DSS::detail::SplitFrame<DerivedSensor>::value);

void require(bool result, const char* message) {
    if (!result) {
        throw std::runtime_error(message);
    }
}

class TestDomain final {
public:
    TestDomain() = default;
    TestDomain(const TestDomain&) = delete;
    TestDomain& operator=(const TestDomain&) = delete;
    ~TestDomain() noexcept { static_cast<void>(Store::remove_segment(id)); }
    const int id = 100000000 + static_cast<int>(DSS::CShmRobustMutex::current_pid() % 1000000) * 100
                   + static_cast<int>(std::chrono::steady_clock::now().time_since_epoch().count() % 100);
};

void check_index_bytes(Store& store) {
    const Sensor original{-9, 4, 2, -3, 11, Bytes(2020U, 99U)};
    const auto frame = original.to_cdr_buffer();
    Sensor copy{};
    require(original.dss_indexed_frame() == frame && frame.size() == 2048U &&
            copy.dss_read_indexed(frame.data(), frame.size()) && copy.to_cdr_buffer() == frame,
            "indexed frame differs from normal CDR");
    for (std::size_t end{0U}; end < frame.size(); ++end) {
        require(!copy.dss_read_indexed(frame.data(), end), "truncated indexed frame");
    }
    require(copy.to_cdr_buffer() == frame, "indexed frame changed on truncated input");
    const Sensor empty{2, 3, 4, 5, 6, {}};
    const auto shortFrame = empty.to_cdr_buffer();
    require(copy.dss_read_indexed(shortFrame.data(), shortFrame.size()) &&
            copy.to_cdr_buffer() == shortFrame, "empty indexed sequence");
    Bytes encoded(77U, 0xabU);
    original.dss_key_into(encoded);
    require(encoded == original.extract_composite_key_bytes(), "reused key differs from normal key");
    Bytes header(frame.begin(), frame.begin() + Sensor::dss_prefix_size);
    Bytes tail(frame.begin() + Sensor::dss_prefix_size, frame.end());
    const auto* const owned = tail.data();
    const auto reject = [&](const Bytes& prefix) {
        require(!copy.dss_take_indexed(prefix, tail) && copy.to_cdr_buffer() == shortFrame &&
                tail == original.payload && tail.data() == owned, "invalid split changed destination or tail");
    };
    auto bad = header;
    bad.pop_back();
    reject(bad);
    bad = header;
    bad[1] = 0U;
    reject(bad);
    bad = header;
    bad.back() = 1U;
    reject(bad);
    require(copy.dss_take_indexed(header, tail) && copy.payload.data() == owned &&
            copy.to_cdr_buffer() == frame, "split read failed to transfer the snapshot");
    DSS::CTypeRegistry types;
    require(types.load_idl_string(
        "@annotation cond {}; struct Probe { @key long a; long value; @key long b; @cond long zone; };"),
        "non-contiguous keys");
    auto item = DSS::CDynamicInstance::create(types, "Probe");
    require(item && item->set_int64("a", -2) && item->set_int64("b", 7) &&
            item->set_int64("value", 99) && item->set_int64("zone", 18), "fallback values");
    const auto key = item->extract_composite_key_bytes();
    const auto expected = item->to_cdr_buffer();
    Bytes read{};
    require(store.upsert("Probe", *item) == expected &&
            store.get_raw_cdr_by_key("Probe", key, read) && (read == expected) &&
            store.find_first_raw_cdr_by_cond_slot("Probe", 0U, item->extract_cond_slot_bytes(0U), read) &&
            (read == expected), "non-leading keys must use normal encoding");
}

// A hand-written static adapter with no condition encoder.
struct NoCondSensor : Sensor {
    static constexpr std::size_t COND_COUNT{0U};
    Bytes extract_cond_slot_bytes(std::size_t) const = delete;
};

void check_no_conditions(int domain, Store& peer) {
    const std::string topic{"Latest"};
    const std::string type{"ReadingWithoutKey"};
    DSS::CTypeRegistry types;
    require(types.load_idl_string("struct ReadingWithoutKey { long id; string note; };"),
            "keyless schema");
    Store store(domain, capacity, types);
    auto item = DSS::CDynamicInstance::create(types, type);
    auto probe = DSS::CDynamicInstance::create(types, type);
    require(item && probe && item->set_int64("id", 1) &&
            item->set("note", std::string{"first"}) && item->extract_composite_key_bytes().empty(),
            "keyless sample");
    const auto first = item->to_cdr_buffer();
    require(store.upsert(topic, *item) == first && item->set_int64("id", 2) &&
            item->set("note", std::string{"replacement"}), "keyless insert");
    const auto second = item->to_cdr_buffer();
    require(first != second && store.upsert(topic, *item) == second &&
            store.find_by_key(topic, *probe, *probe) && probe->to_cdr_buffer() == second &&
            store.get_all(topic, type).size() == 1U, "keyless upsert must replace the only row");
    require(!store.upsert_raw(topic, {1U}, {}, 0U, first) &&
            !peer.upsert_raw(topic, {1U}, {}, 0U, first) &&
            !peer.upsert_raw(topic, {}, {}, 1U, first), "raw write bypassed keyless metadata");

    const auto created = DSS::CDynamicInstance::get_create_call_count();
    std::size_t calls{0U};
    const auto visit = [&calls](DSS::CDynamicInstance&) { ++calls; };
    const Bytes token{7U};
    require(store.for_each_by_cond(topic, type, "id", 2, visit) == 0U &&
            store.find_by_cond(topic, type, "id", 2).empty() &&
            store.find_by_cond_slot(topic, type, 0U, token).empty() &&
            !store.find_first_by_cond_slot(topic, 0U, token, *probe) &&
            store.for_each_by_cond_slot(topic, 0U, token, *probe, visit) == 0U &&
            store.erase_by_cond(topic, type, "id", 2) == 0U &&
            calls == 0U && DSS::CDynamicInstance::get_create_call_count() == created,
            "absent condition triggered a cursor or callback");
    require(store.count(topic) == 1U && store.erase_by_key(topic, *probe) &&
            store.count(topic) == 0U, "keyless erase");

    // An untyped topic can carry an explicit raw index independent of its decoder.
    const std::string raw{"IndexedRaw"};
    Conditions slots{};
    slots.at(0U) = token;
    require(peer.ensure_topic(raw) && peer.upsert_raw(raw, {}, slots, 1U, first) &&
            store.find_by_cond_slot(raw, type, 0U, token).size() == 1U &&
            store.find_first_by_cond_slot(raw, 0U, token, *probe) && probe->to_cdr_buffer() == first &&
            store.for_each_by_cond_slot(raw, 0U, token, *probe, visit) == 1U && calls == 1U,
            "untyped raw indexes must remain readable");
    require(peer.upsert_raw(raw, {}, {}, 0U, second) &&
            store.find_by_cond_slot(raw, type, 0U, token).empty() &&
            peer.erase_raw_by_key(raw, {}), "removed raw index still visible");

    const std::string keyed{"NoCondSensor"};
    NoCondSensor sample{};
    sample.site_id = 1;
    require(peer.upsert_static(keyed, sample) == sample.to_cdr_buffer(), "keyed static insert");
    sample.site_id = 2;
    require(peer.upsert_static(keyed, sample) == sample.to_cdr_buffer(), "second static insert");
    sample.reading = 12;
    NoCondSensor result{};
    std::vector<NoCondSensor> matches{sample};
    require(peer.upsert_static(keyed, sample) == sample.to_cdr_buffer() && peer.count(keyed) == 2U &&
            peer.find_by_key_static(keyed, sample, result) && result.reading == sample.reading &&
            peer.find_by_cond_static(keyed, 0U, token, matches) == 0U && matches.empty() &&
            peer.for_each_by_cond_static<NoCondSensor>(keyed, 0U, token,
                [&calls](NoCondSensor&) { ++calls; }) == 0U && calls == 1U, "static no-condition update");
    require(peer.erase_by_key_static(keyed, sample), "keyed static erase");
    sample.site_id = 1;
    require(peer.erase_by_key_static(keyed, sample), "final static erase");
}

void check_schema(int domain, Store& store, const DSS::CTypeRegistry& registry) {
    std::string type;
    std::uint64_t hash = 0U;
    require(store.register_topic_type("Telemetry", "Sensor"), "register schema");
    require(registry.is_type_frozen("Sensor"), "freeze type");
    require(store.get_registered_topic_schema("Telemetry", type, hash) &&
            type == "Sensor" && hash != 0U && hash == registry.compute_type_hash(type), "schema metadata");
    require(store.register_topic_schema_raw("Telemetry", type, hash, Sensor::KEY_COUNT,
            Sensor::COND_COUNT), "matching raw schema");
    require(!store.register_topic_schema_raw("Telemetry", type, hash, 1U, Sensor::COND_COUNT) &&
            !store.register_topic_schema_raw("Telemetry", type, hash, Sensor::KEY_COUNT, 1U),
            "conflicting raw counts");
    for (const std::int32_t value : {(std::numeric_limits<std::int32_t>::min)(), -1, 0, 1,
                                     (std::numeric_limits<std::int32_t>::max)()}) {
        Sensor probe{};
        probe.zone = value;
        require(Sensor::make_cond_key_zone(value) == probe.extract_cond_slot_bytes(Sensor::COND_SLOT_zone),
                "scalar condition key differs from serialized index");
    }
    const Sensor sample{};
    const auto payload = sample.to_cdr_buffer();
    require(!store.upsert_raw("Telemetry", {}, {}, Sensor::COND_COUNT, payload) &&
            !store.upsert_raw("Telemetry", sample.extract_composite_key_bytes(), {}, 1U, payload),
            "raw write ignored registered schema");

    bool rejected = false;
    try {
        Store mismatched(domain, capacity / 2U);
    } catch (const std::exception&) {
        rejected = true;
    }
    require(rejected, "smaller view accepted for existing domain");

    DSS::CTypeRegistry incompatible;
    require(incompatible.load_idl_string("struct Sensor { @key long site_id; double reading; };"),
            "parse alternate schema");
    Store other(domain, capacity, incompatible);
    require(!other.register_topic_type("Telemetry", "Sensor"), "conflicting registration accepted");
    auto wrong = DSS::CDynamicInstance::create(incompatible, "Sensor");
    require(wrong && other.upsert("Telemetry", *wrong).empty(), "conflicting write accepted");
    require(store.count("Telemetry") == 0U, "conflict modified topic");
}

void check_interop(int domain, Store& store, const DSS::CTypeRegistry& registry) {
    Store statics(domain, capacity);
    const std::string topic{"Telemetry"};
    Sensor first{1, 1, 10, 1, 101, Bytes(100003U, 0xABU)};
    first.payload.front() = 0U;
    first.payload.back() = 0xEFU;
    const Sensor second{1, 2, 10, 2, 102, {}};
    const Sensor third{2, 1, 10, 1, 201, {}};
    const Sensor fourth{2, 2, 20, 1, 202, {}};
    for (const Sensor* row : std::array<const Sensor*, 4>{&first, &second, &third, &fourth}) {
        require(statics.upsert_static(topic, *row) == row->to_cdr_buffer(), "static insert");
    }
    require(statics.upsert_static("Isolated", second) == second.to_cdr_buffer(), "other topic");
    auto probe = DSS::CDynamicInstance::create(registry, "Sensor");
    require(probe && probe->set_int64("site_id", 1) && probe->set_int64("sensor_id", 1), "key probe");
    auto dynamic = store.find_by_key(topic, *probe);
    require(dynamic && dynamic->to_cdr_buffer() == first.to_cdr_buffer() &&
            dynamic->get_as_bytes("payload") == first.payload, "static to dynamic, large payload");
    require(store.find_by_cond(topic, "Sensor", "zone", 10).size() == 3U, "zone duplicates");
    require(store.find_by_cond(topic, "Sensor", "state", 1).size() == 3U, "state duplicates");

    first.zone = 20;
    first.state = 3;
    first.reading = -99;
    first.payload.resize(130007U, 0xCDU);
    require(dynamic->set_int64("zone", first.zone) && dynamic->set_int64("state", first.state) &&
            dynamic->set_int64("reading", first.reading) && dynamic->set("payload", first.payload),
            "dynamic edit");
    require(store.upsert(topic, *dynamic) == first.to_cdr_buffer(), "dynamic update");
    Sensor obtained{};
    require(statics.find_by_key_static(topic, first, obtained) &&
            obtained.to_cdr_buffer() == first.to_cdr_buffer(), "dynamic to static");
    require(store.count(topic) == 4U && store.get_all(topic, "Sensor").size() == 4U, "update cardinality");
    require(store.find_by_cond(topic, "Sensor", "zone", 10).size() == 2U &&
            store.find_by_cond(topic, "Sensor", "state", 1).size() == 2U, "stale condition indexes");
    std::vector<Sensor> rows;
    require(statics.find_by_cond_static(topic, Sensor::COND_SLOT_state,
            Sensor::make_cond_key_state(3), rows) == 1U &&
            rows.front().to_cdr_buffer() == first.to_cdr_buffer(), "new condition");
    require(store.find_first_by_cond(topic, "Sensor", "state", 3, *probe) &&
            probe->to_cdr_buffer() == first.to_cdr_buffer(), "reusable cursor");
    std::size_t visited = 0U;
    const auto matches = store.for_each_by_cond(topic, "Sensor", "zone", 20, *probe,
        [&visited, &store, &topic](DSS::CDynamicInstance& row) {
            require(store.count(topic) == 4U, "callback re-entry");
            require(row.get_as_int64("zone") == 20, "callback on unrelated row");
            ++visited;
        });
    require(visited == 2U && matches == visited, "callback count");

    {
        Sensor too_large{1, 1, 42, 42, 999, Bytes(capacity + 1U, 0x99U)};
        require(statics.upsert_static(topic, too_large).empty(), "static failure not propagated");
        require(dynamic->from_cdr_buffer(too_large.to_cdr_buffer()), "load oversized sample");
        require(store.upsert(topic, *dynamic).empty(), "dynamic failure not propagated");
        require(statics.find_by_key_static(topic, first, obtained) &&
                obtained.to_cdr_buffer() == first.to_cdr_buffer() &&
                store.find_by_cond(topic, "Sensor", "zone", 42).empty(), "typed failure changed store");
    }

    const auto zone = Sensor::make_cond_key_zone(10);
    require(store.erase_by_cond_slot(topic, DSS::MAX_COND_FIELDS, zone) == 0U, "invalid slot");
    require(store.erase_by_cond(topic, "Sensor", "zone", 10) == 2U, "delete by zone");
    require(store.erase_by_cond_slot(topic, Sensor::COND_SLOT_zone, zone) == 0U, "repeat delete");
    require(!statics.find_by_key_static(topic, second, obtained) &&
            !statics.find_by_key_static(topic, third, obtained), "deleted keys remain");
    require(store.find_by_cond(topic, "Sensor", "state", 2).empty() &&
            store.find_by_cond(topic, "Sensor", "state", 1).size() == 1U, "state index after delete");
    require(store.erase_by_cond(topic, "Sensor", "state", 1) == 1U, "delete by state");
    require(store.find_by_cond(topic, "Sensor", "zone", 20).size() == 1U &&
            statics.get_all_static(topic, rows) == 1U && rows.size() == 1U &&
            rows.front().to_cdr_buffer() == first.to_cdr_buffer(), "zone index after delete");
    require(store.erase_by_key(topic, *dynamic) && !store.erase_by_key(topic, *dynamic) &&
            store.count(topic) == 0U, "delete by key");
    require(statics.find_by_key_static("Isolated", second, obtained) &&
            obtained.to_cdr_buffer() == second.to_cdr_buffer(), "topic isolation");
}

void check_schema_cache(int domain, Store& store, const DSS::CTypeRegistry& registry) {
    // Same bytes, keys, names and condition slots. Only one field name differs.
    DSS::CTypeRegistry alternate;
    require(alternate.load_idl_string(
        "@annotation cond {}; @final struct Sensor { @key long site_id; @key long sensor_id;"
        " @cond long zone; @cond long state; long other; sequence<octet> payload; };"),
        "load alternate Sensor");
    Store peer(domain, capacity, alternate);
    require(!alternate.is_type_frozen("Sensor") && peer.get_all("Telemetry", "Sensor").empty() &&
            !alternate.is_type_frozen("Sensor"), "hash mismatch froze the caller's type");
    DSS::CTypeRegistry matching;
    require(matching.load_idl_string(
        "@annotation cond {}; @final struct Sensor { @key long site_id; @key long sensor_id;"
        " @cond long zone; @cond long state; long reading; sequence<octet> payload; };"),
        "load matching Sensor");
    Store reader(domain, capacity, matching);
    require(!matching.is_type_frozen("Sensor") && reader.get_all("Telemetry", "Sensor").empty() &&
            matching.is_type_frozen("Sensor"), "matching schema not frozen on empty read");
    const Sensor row{1, 2, 3, 4, 5, {6U}};
    const auto bytes = row.to_cdr_buffer();
    auto key = DSS::CDynamicInstance::create(registry, "Sensor");
    auto output = DSS::CDynamicInstance::create(registry, "Sensor");
    auto foreign = DSS::CDynamicInstance::create(alternate, "Sensor");
    require(key && output && foreign && key->from_cdr_buffer(bytes) && foreign->from_cdr_buffer(bytes),
            "probe setup");
    require(store.upsert("Telemetry", *key) == bytes && store.find_by_key("Telemetry", *key, *output),
            "prime registered schema");
    require(!store.find_by_key("Telemetry", *key, *foreign) &&
            !store.find_by_key("Telemetry", *foreign, *output) &&
            !store.erase_by_key("Telemetry", *foreign) && store.upsert("Telemetry", *foreign).empty() &&
            store.erase_by_key("Telemetry", *key), "registry identity bypassed schema verification");

    require(store.ensure_topic("Late") && store.upsert_static("Late", row) == bytes &&
            store.find_by_key("Late", *key, *output), "read unregistered topic");
    const auto rawKey = row.extract_composite_key_bytes();
    const Conditions rawIndex{row.extract_cond_slot_bytes(0U), row.extract_cond_slot_bytes(1U), {}, {}};
    require(store.upsert_raw("Late", rawKey, rawIndex, 2U, bytes) &&
            peer.register_topic_type("Late", "Sensor") &&
            !store.upsert_raw("Late", rawKey, rawIndex, 1U, bytes) &&
            !peer.upsert_raw("Late", {}, rawIndex, 2U, bytes) &&
            !peer.upsert_raw("Late", rawKey, rawIndex, 1U, bytes) &&
            peer.upsert_raw("Late", rawKey, rawIndex, 2U, bytes) &&
            !store.find_by_key("Late", *key, *output) && !store.erase_by_key("Late", *key) &&
            !store.register_topic_type("Late", "Sensor") && store.upsert("Late", *key).empty() &&
            peer.erase_by_key("Late", *foreign), "miss cached across late registration");
}

void check_hash_refresh() {
    DSS::CTypeRegistry registry;
    DSS::MemberDescriptor field;
    field.name = "item";
    field.kind = DSS::FieldKind::STRUCT;
    field.non_basic_type_name = "Item";
    require(registry.create_struct("Envelope") && registry.add_member("Envelope", field) &&
            registry.freeze_type("Envelope"), "freeze forward reference");
    const auto initial = registry.compute_type_hash("Envelope");
    require(initial != 0U && registry.compute_type_hash("::Envelope") == initial,
            "canonical hash");
    require(registry.load_idl_string("struct Item { long id; };"), "resolve late reference");
    const auto resolved = registry.compute_type_hash("Envelope");
    require(resolved != initial && registry.add_member("Item", "tag", DSS::FieldKind::INT32) &&
            registry.compute_type_hash("Envelope") != resolved, "cached a stale dependency");
}

void check_static_batches(Store& store) {
    const std::string topic{"StaticBatches"};
    const auto slot = Sensor::COND_SLOT_zone;
    const auto zone = Sensor::make_cond_key_zone(7);
    constexpr std::size_t bytes{64U * 1024U};
    std::array<Sensor, 4U> original{};
    for (std::size_t i{0U}; i < original.size(); ++i) {
        auto& row{original.at(i)};
        row = Sensor{8, static_cast<std::int32_t>(i), 7, 1, 9, Bytes(bytes, static_cast<std::uint8_t>(i))};
        require(store.upsert_static(topic, row) == row.to_cdr_buffer(), "static batch setup");
    }
    const auto snapshot = [&]() {
        std::vector<Sensor> fresh{};
        require(store.find_by_cond_static(topic, slot, zone, fresh) == original.size(), "static batch count");
        std::sort(fresh.begin(), fresh.end(), [](const Sensor& a, const Sensor& b) {
            return a.sensor_id < b.sensor_id;
        });
        for (std::size_t i{0U}; i < original.size(); ++i) {
            require(fresh.at(i).to_cdr_buffer() == original.at(i).to_cdr_buffer(), "static batch bytes");
        }
        return fresh;
    };
    const auto held = snapshot();
    auto second = snapshot();
    auto third = snapshot();
    third.front().payload.front() = 0xffU;
    require(second.front().payload.front() == 0U, "fresh batch alias");

    // A move-only temporary visitor may move a result out of the cursor
    // and re-enter the same store before the next row is decoded.
    std::vector<Sensor> kept{};
    require(store.for_each_by_cond_static<Sensor>(topic, slot, zone,
        [state = std::make_unique<std::size_t>(0U), &kept, &snapshot](Sensor& row) mutable {
            kept.push_back(std::move(row));
            if (*state == 0U) {
                static_cast<void>(snapshot());
            }
            ++(*state);
            require(*state == kept.size(), "visitor state");
        }) == original.size() && kept.size() == original.size(), "static batch visitor");
    std::sort(kept.begin(), kept.end(), [](const Sensor& a, const Sensor& b) {
        return a.sensor_id < b.sensor_id;
    });

    // Change the match count and mix split tails with a short frame.
    require(store.erase_by_key_static(topic, original.back()), "static batch erase");
    auto changed = original.front();
    changed.payload.resize(3U);
    require(store.upsert_static(topic, changed) == changed.to_cdr_buffer(), "static batch resize");
    std::vector<Sensor> smaller{};
    require(store.find_by_cond_static(topic, slot, zone, smaller) == 3U, "stale batch count");
    for (const auto& row : smaller) {
        const auto& expected = (row.sensor_id == 0) ? changed : original.at(static_cast<std::size_t>(row.sensor_id));
        require(row.to_cdr_buffer() == expected.to_cdr_buffer(), "stale batch length");
    }
    require(store.erase_by_cond_slot(topic, slot, zone) == 3U &&
            store.find_by_cond_static(topic, slot, zone, second) == 0U && second.empty(), "static batch miss");
    for (std::size_t i{0U}; i < original.size(); ++i) {
        require(held.at(i).to_cdr_buffer() == original.at(i).to_cdr_buffer() &&
                kept.at(i).to_cdr_buffer() == original.at(i).to_cdr_buffer(), "static batch lifetime");
    }
}

void check_static_snapshots(Store& store) {
    const std::string topic{"SplitRows"};
    const auto slot = Sensor::COND_SLOT_zone;
    const auto zone = Sensor::make_cond_key_zone(7);
    const Sensor large{-1, 0, 7, 3, 9, Bytes(2020U, 0xaaU)};
    Sensor probe{large};
    std::vector<Sensor> rows;
    for (const auto size : {2048U, 28U, 1023U, 1024U, 4095U, 4096U, 4097U, 65539U, 53U, 2048U}) {
        probe.payload.assign(size - Sensor::dss_prefix_size, 0x12U);
        const auto expected = probe.to_cdr_buffer();
        require(store.upsert_static(topic, probe) == expected, "indexed snapshot seed");
        probe.payload.clear();
        require(store.find_by_key_static(topic, probe, probe) && probe.to_cdr_buffer() == expected,
                "aliased indexed probe");
        if (size >= 4096U) {
            const auto* const owned = probe.payload.data();
            require(store.find_by_key_static(topic, probe, probe) && probe.payload.data() != owned &&
                    store.find_by_key_static(topic, probe, probe) && probe.payload.data() == owned &&
                    probe.to_cdr_buffer() == expected, "static key snapshot ownership");
            auto invalid = expected;
            std::fill_n(invalid.begin() + 24, 4U, std::uint8_t{0xffU});
            const Conditions fields{zone, Sensor::make_cond_key_state(probe.state), {}, {}};
            std::size_t rejectedVisits{0U};
            require(store.upsert_raw(topic, probe.extract_composite_key_bytes(), fields, 2U, invalid) &&
                    !store.find_by_key_static(topic, probe, probe) && probe.to_cdr_buffer() == expected &&
                    store.for_each_by_cond_static<Sensor>(topic, slot, zone, [&](const Sensor&) {
                        ++rejectedVisits;
                    }) == 0U && rejectedVisits == 0U &&
                    store.upsert_static(topic, probe) == expected, "invalid split key modified output");
        }
        require(store.find_by_cond_static(topic, slot, zone, rows) == 1U &&
                rows.front().to_cdr_buffer() == expected, "stale split header after size change");
    }
    // Populate both sides of the split snapshot, then check that a repeated
    // call trades owned buffers back instead of allocating another payload.
    const auto* const first = rows.front().payload.data();
    require(store.find_by_cond_static(topic, slot, zone, rows) == 1U &&
            rows.front().payload.data() != first, "split payload reused too early");
    require(store.find_by_cond_static(topic, slot, zone, rows) == 1U &&
            rows.front().payload.data() == first, "split payload not recycled");
    // Cross the bounded header cache and mix full frames and owned tails.
    for (std::int32_t i{0}; i < 260; ++i) {
        Sensor value = large;
        value.sensor_id = i;
        if ((i % 3) == 1) { value.payload.clear(); }
        require(store.upsert_static(topic, value) == value.to_cdr_buffer(), "many static rows");
    }
    auto malformed = large.to_cdr_buffer();
    malformed[24U] = 255U;
    Conditions index{zone, Sensor::make_cond_key_state(large.state), {}, {}};
    require(store.upsert_raw(topic, large.extract_composite_key_bytes(), index, 2U, malformed),
            "malformed row");
    const auto before = probe.to_cdr_buffer();
    require(!store.find_by_key_static(topic, probe, probe) && probe.to_cdr_buffer() == before,
            "malformed key read changed probe");
    require(store.for_each_by_cond_static<Sensor>(topic, slot, zone, [](const Sensor& row) {
                require(row.sensor_id > 0, "malformed mixed snapshot");
            }) == 259U &&
            store.find_by_cond_static(topic, slot, zone, rows) == 259U &&
            store.erase_by_cond_slot(topic, slot, zone) == 260U, "malformed condition row");
    std::sort(rows.begin(), rows.end(), [](const Sensor& a, const Sensor& b) { return a.sensor_id < b.sensor_id; });
    for (std::size_t i{0U}; i < rows.size(); ++i) {
        Sensor expected = large;
        expected.sensor_id = static_cast<std::int32_t>(i + 1U);
        if ((expected.sensor_id % 3) == 1) { expected.payload.clear(); }
        require(rows[i].to_cdr_buffer() == expected.to_cdr_buffer(), "snapshot ownership after erase");
    }
}

void check_snapshots(Store& store, const DSS::CTypeRegistry& registry) {
    check_static_batches(store);
    check_static_snapshots(store);
    const std::string topic{"Snapshots"};
    const auto slot = Sensor::COND_SLOT_zone;
    const auto outer = Sensor::make_cond_key_zone(1);
    const auto inner = Sensor::make_cond_key_zone(2);
    const Sensor a{1, 1, 1, 0, 1, {1U}};
    const Sensor b{1, 2, 1, 0, 2, Bytes(511U, 2U)};
    const Sensor large{2, 1, 2, 0, 3, Bytes(131077U, 3U)};
    const auto largeBytes = large.to_cdr_buffer();
    require(store.register_topic_type(topic, "Sensor"), "snapshot schema");
    for (const Sensor* row : {&a, &b, &large}) {
        require(store.upsert_static(topic, *row) == row->to_cdr_buffer(), "snapshot seed");
    }
    auto key = DSS::CDynamicInstance::create(registry, "Sensor");
    auto result = DSS::CDynamicInstance::create(registry, "Sensor");
    require(key && result && key->from_cdr_buffer(largeBytes), "snapshot probe");
    std::vector<Sensor> typed;
    require(store.find_by_cond_static(topic, slot, outer, typed) == 2U &&
            store.find_by_cond_static(topic, slot, inner, typed) == 1U &&
            typed.front().to_cdr_buffer() == largeBytes, "static result reused stale entries");
    require(store.find_by_cond_static(topic, slot, Sensor::make_cond_key_zone(3), typed) == 0U &&
            typed.empty(), "static miss retained earlier rows");
    // Consecutive fresh reads can reserve the next large snapshot. Keep
    // the first result alive and mutate each later result independently.
    std::vector<Sensor> held;
    require(store.find_by_cond_static(topic, slot, inner, held) == 1U, "hold static payload");
    for (std::size_t i{0U}; i < 3U; ++i) {
        std::vector<Sensor> fresh;
        require(store.find_by_cond_static(topic, slot, inner, fresh) == 1U &&
                fresh.front().to_cdr_buffer() == largeBytes, "fresh large payload");
        fresh.front().payload.front() = 0U;
    }
    require(held.front().to_cdr_buffer() == largeBytes, "aliased static payload");
    const auto* const retained = held.front().payload.data();
    require(store.find_by_cond_static(topic, slot, inner, held) == 1U &&
            held.front().payload.data() == retained && held.front().to_cdr_buffer() == largeBytes,
            "retained large payload");
    held.push_back(large);
    held.back().payload.assign(inner.begin(), inner.end());
    require(store.find_by_cond_static(topic, slot, held.back().payload, held) == 1U &&
            held.front().to_cdr_buffer() == largeBytes, "query key belongs to previous result");
    Sensor kept{};
    require(store.for_each_by_cond_static<Sensor>(topic, slot, inner, [&](Sensor& value) {
                std::vector<Sensor> nested;
                require(store.find_by_cond_static(topic, slot, inner, nested) == 1U &&
                        nested.front().to_cdr_buffer() == largeBytes, "nested static query");
                kept = std::move(value);
            }) == 1U, "moved static row");
    struct BreakVisit {};
    bool staticStopped{false};
    const auto stopAtLarge = [&](const Sensor& row) {
        if (row.zone == large.zone) { throw BreakVisit{}; }
    };
    require(store.for_each_by_cond_static<Sensor>(topic, slot, outer, stopAtLarge) == 2U,
            "static visitor normal return");
    try {
        static_cast<void>(store.for_each_by_cond_static<Sensor>(topic, slot, inner, stopAtLarge));
    } catch (const BreakVisit&) {
        staticStopped = true;
    }
    require(staticStopped && store.for_each_by_cond_static<Sensor>(topic, slot, inner, [&](const Sensor& row) {
                require(row.to_cdr_buffer() == largeBytes, "snapshot after visitor exception");
            }) == 1U && kept.to_cdr_buffer() == largeBytes, "static visitor lifetime");
    std::vector<Bytes> expected{a.to_cdr_buffer(), b.to_cdr_buffer()};
    const auto count = store.for_each_raw_cdr_by_cond_slot(topic, slot, outer,
        [&](const std::uint8_t* data, std::size_t length) {
            const Bytes before(data, data + length);
            const auto match = std::find(expected.begin(), expected.end(), before);
            require(match != expected.end(), "stale or duplicate outer record");
            expected.erase(match);
            if (expected.size() == 1U) {
                // Neither mutation nor concurrent readers may invalidate borrowed bytes.
                require(store.erase_by_cond_slot(topic, slot, outer) == 2U, "erase during visit");
                auto reader = std::async(std::launch::async, [&] {
                    require(store.find_by_key(topic, *key, *result) &&
                            result->to_cdr_buffer() == largeBytes, "parallel key read");
                });
                require(store.for_each_raw_cdr_by_cond_slot(topic, slot, inner,
                    [&](const std::uint8_t* nested, std::size_t n) {
                        require(n == largeBytes.size() && std::equal(largeBytes.begin(),
                                largeBytes.end(), nested), "nested snapshot bytes");
                    }) == 1U, "nested snapshot count");
                reader.get();
                const auto rows = store.find_by_cond(topic, "Sensor", "zone", 2);
                require(rows.size() == 1U && rows.front()->to_cdr_buffer() == largeBytes,
                        "nested dynamic condition");
            }
            require(std::equal(before.begin(), before.end(), data), "outer bytes invalidated");
        });
    require(count == 2U && expected.empty() &&
            store.find_by_cond(topic, "Sensor", "zone", 1).empty(), "snapshot after erase");
    struct Stop {};
    bool stopped = false;
    try {
        store.for_each_raw_cdr_by_cond_slot(topic, slot, inner,
            [](const std::uint8_t*, std::size_t) { throw Stop{}; });
    } catch (const Stop&) {
        stopped = true;
    }
    Sensor small = large;
    small.payload.clear();
    const auto bytes = small.to_cdr_buffer();
    require(stopped && store.upsert_static(topic, small) == bytes &&
            store.find_by_key(topic, *key, *result) && result->to_cdr_buffer() == bytes,
            "shorter key read after callback exception");
    require(store.for_each_raw_cdr_by_cond_slot(topic, slot, inner,
        [&](const std::uint8_t* data, std::size_t n) {
            require(n == bytes.size() && std::equal(bytes.begin(), bytes.end(), data),
                    "shorter snapshot bytes");
        }) == 1U && store.erase_by_key(topic, *key), "shorter snapshot count");
    require(store.for_each_raw_cdr_by_cond_slot(topic, slot, inner,
        [](const std::uint8_t*, std::size_t) { require(false, "stale callback"); }) == 0U &&
        !store.find_by_key(topic, *key, *result), "empty snapshot");
}

void check_capacity(Store& store) {
    const std::string topic{"Capacity"};
    const Bytes key{0x00U, 0x80U, 0x00U};
    const Bytes payload(65537U, 0x33U);
    const Conditions indexes{Bytes{1U}, Bytes{2U}, Bytes{3U}, Bytes{4U}};
    require(store.upsert_raw(topic, key, indexes, indexes.size(), payload), "initial raw record");
    const std::size_t before = store.free_shm_bytes();
    auto changed = indexes;
    changed.back() = Bytes{42U};
    require(!store.upsert_raw(topic, key, changed, changed.size(), Bytes(capacity + 1U, 0xAAU)),
            "oversized replacement accepted");
    Bytes saved;
    require(store.count(topic) == 1U && store.get_raw_cdr_by_key(topic, key, saved) &&
            saved == payload && store.free_shm_bytes() == before, "failed update lost data or space");
    for (std::size_t i = 0U; i < indexes.size(); ++i) {
        require(store.find_first_raw_cdr_by_cond_slot(topic, i, indexes[i], saved) &&
                saved == payload, "index lost after failed update");
    }
    require(!store.find_first_raw_cdr_by_cond_slot(topic, changed.size()-1U, changed.back(), saved),
            "failed update published new index");

    std::size_t inserted = 0U;
    constexpr std::size_t bound = capacity / 65537U;
    while (inserted < bound) {
        const Bytes next{static_cast<std::uint8_t>(inserted)};
        if (!store.upsert_raw(topic, next, indexes, indexes.size(), payload)) {
            break;
        }
        ++inserted;
    }
    require(inserted > 0U && inserted < bound && store.count(topic) == inserted + 1U,
            "capacity accounting");
    require(store.get_raw_cdr_by_key(topic, key, saved) && saved == payload, "capacity rollback");
    require(store.erase_raw_by_key(topic, Bytes{0U}) &&
            store.upsert_raw(topic, Bytes{0xFFU}, indexes, indexes.size(), payload),
            "reuse after deletion");
    require(store.erase_by_cond_slot(topic, indexes.size()-1U, indexes.back()) == inserted + 1U &&
            store.count(topic) == 0U, "delete all via fourth index");
}

void writer(int domain, std::int32_t site) {
    Store store(domain, capacity);
    Sensor partner{};
    require(store.find_by_key_static("Isolated", Sensor{1, 2, 0, 0, 0, {}}, partner) &&
            partner.reading == 102, "child reopen");
    require(!store.upsert_static("Ready", Sensor{site, 0, 0, 0, 0, {}}).empty(), "writer ready");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (store.count("Ready") != 2U) {
        require(std::chrono::steady_clock::now() < deadline, "writer rendezvous timeout");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    for (std::int32_t pass = 0; pass < 2; ++pass) {
        for (std::int32_t id = 0; id < writer_rows; ++id) {
            const Sensor sample{site, id, pass, site, 1000 * site + id + pass, {}};
            require(store.upsert_static("Parallel", sample) == sample.to_cdr_buffer(), "writer upsert");
        }
    }
}

#if defined(_WIN32)
using Process = std::intptr_t;
#else
using Process = pid_t;
#endif

Process launch(const std::string& program, int domain, std::int32_t site) {
    auto id = std::to_string(domain);
    auto number = std::to_string(site);
#if defined(_WIN32)
    const std::string quoted = "\"" + program + "\"";
    const char* args[]{quoted.c_str(), "--writer", id.c_str(), number.c_str(), nullptr};
    return _spawnvp(_P_NOWAIT, program.c_str(), args);
#else
    auto exe = program;
    std::string action{"--writer"};
    char* args[]{exe.data(), action.data(), id.data(), number.data(), nullptr};
    Process pid = -1;
    if (posix_spawnp(&pid, exe.c_str(), nullptr, nullptr, args, environ) != 0) {
        pid = -1;
    }
    return pid;
#endif
}

bool wait_for(Process pid) {
    if (pid == -1) {
        return false;
    }
    int status = 0;
#if defined(_WIN32)
    return (_cwait(&status, pid, _WAIT_CHILD) == pid) && (status == 0);
#else
    Process result = -1;
    do {
        result = waitpid(pid, &status, 0);
    } while (result == -1 && errno == EINTR);
    return result == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

void check_parallel(const std::string& program, int domain, Store& store) {
    const auto a = launch(program, domain, 1);
    const auto b = launch(program, domain, 2);
    const bool a_ok = wait_for(a);
    const bool b_ok = wait_for(b);
    require(a_ok && b_ok, "writer subprocess failed");
    constexpr std::size_t total = static_cast<std::size_t>(writer_rows) * 2U;
    require(store.count("Parallel") == total, "lost concurrent update");
    std::vector<Sensor> rows;
    require(store.find_by_cond_static("Parallel", Sensor::COND_SLOT_zone,
            Sensor::make_cond_key_zone(0), rows) == 0U, "stale writer index");
    require(store.find_by_cond_static("Parallel", Sensor::COND_SLOT_zone,
            Sensor::make_cond_key_zone(1), rows) == total, "writer index count");
    for (std::int32_t site = 1; site <= 2; ++site) {
        for (std::int32_t id = 0; id < writer_rows; ++id) {
            const Sensor expected{site, id, 1, site, 1000 * site + id + 1, {}};
            Sensor actual{};
            require(store.find_by_key_static("Parallel", expected, actual) &&
                    actual.to_cdr_buffer() == expected.to_cdr_buffer(), "torn writer record");
        }
    }
}
} // namespace

int main(int argc, char* argv[]) {
    try {
        if (argc == 4 && std::string(argv[1]) == "--writer") {
            writer(std::stoi(argv[2]), std::stoi(argv[3]));
        } else {
            require(argc == 1 || argc == 2, "usage: store_test [Sensor.idl]");
            const TestDomain domain{};
            DSS::CTypeRegistry registry;
            require(registry.load_idl_file(argc == 2 ? argv[1] : "tests/Sensor.idl"), "load fixture");
            Store store(domain.id, capacity, registry);
            Store probes(domain.id, capacity);
            check_index_bytes(probes);
            check_no_conditions(domain.id, probes);
            check_schema(domain.id, store, registry);
            check_interop(domain.id, store, registry);
            check_schema_cache(domain.id, store, registry);
            check_hash_refresh();
            check_snapshots(store, registry);
            check_capacity(store);
            check_parallel(argv[0], domain.id, store);
            std::cout << "PASS  schema, static/dynamic, keyless, composite keys, condition indexes, "
                         "capacity rollback, 2 independent writers\n";
        }
    } catch (const std::exception& e) {
        std::cerr << "store_test failed: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
