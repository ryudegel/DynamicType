// Single-threaded differential test for the internal table. The oracle uses
// ordered maps and exhaustive scans, independent of the table's page indexes.
#include "NativeTable.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {
using DSS::native::Bytes;
using DSS::native::Conditions;
using DSS::native::Mapping;
using DSS::native::Results;
using DSS::native::Table;

constexpr std::size_t steps = 25000U;
constexpr std::uint32_t seed = 951753U;

struct Sample {
    Bytes payload;
    Conditions conditions{};
    std::size_t count{};
};
using Rows = std::map<Bytes, Sample>;
using Model = std::map<std::string, Rows>;

void require(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

struct Segment final {
    const std::string name;
    ~Segment() noexcept { static_cast<void>(Mapping::remove(name)); }
};

std::string segment_name() {
#if defined(_WIN32)
    const auto pid = _getpid();
#else
    const auto pid = getpid();
#endif
    return "dss_table_model_" + std::to_string(pid) + "_" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
}

void check_open_guards() {
    const Segment segment{segment_name()};
    Table table;
    bool rejected = false;
    try {
        static_cast<void>(table.available());
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    require(rejected, "operation before open");
    table.open(segment.name, 4096U);
    const Bytes key{9U};
    const Bytes data{3U, 1U, 4U};
    require(table.upsert("T", key, {}, 0U, data), "seed before second open");
    rejected = false;
    try {
        table.open(segment.name, 65536U);
    } catch (const std::logic_error&) {
        rejected = true;
    }
    require(rejected, "second open on a live table");
    Bytes observed;
    require(table.select("T", Table::primary, key, nullptr, &observed) == 1U &&
            observed == data, "rejected open changed the original mapping");
}

void check_lifetime() {
    const Segment segment{segment_name()};
    constexpr std::size_t bytes{4096U};
    {
        Mapping owner;
        owner.open(segment.name, bytes);
        require(owner.created(), "create mapping");
        owner.data()[0] = 81U;
        Mapping peer;
        peer.open(segment.name, bytes);
        require(!peer.created() && peer.data()[0] == 81U, "attach existing mapping");
    }
    Mapping reopened;
    reopened.open(segment.name, bytes);
#if defined(_WIN32)
    require(reopened.created() && reopened.data()[0] == 0U, "last Windows view must release mapping");
#else
    require(!reopened.created() && reopened.data()[0] == 81U, "POSIX name persists until unlink");
#endif
}

// Include short binary keys, long fields crossing pages and repeated values.
Bytes field(std::size_t n) {
    std::size_t length = 0U;
    if ((n % 3U) == 1U) {
        length = 1U + (n % 17U);
    } else if ((n % 3U) == 2U) {
        length = 200U + (n % 320U);
    }
    return Bytes(length, static_cast<std::uint8_t>(n));
}

Bytes primary_key(std::size_t id) {
    Bytes result = field(id);
    result.push_back(static_cast<std::uint8_t>(id));
    return result;
}

Bytes patterned(std::size_t length, std::uint32_t salt) {
    Bytes data(length);
    std::mt19937 random(salt);
    for (auto& octet : data) {
        octet = static_cast<std::uint8_t>(random());
    }
    return data;
}

void check_large_chains() {
    const Segment segment{segment_name()};
    constexpr std::size_t mib = 1024U * 1024U;
    Table writer;
    Table peer;
    writer.open(segment.name, 4U * mib);
    peer.open(segment.name, 4U * mib);
    const auto initial = writer.available();
    const auto expect = [&peer](const Bytes& key, const Bytes& bytes) {
        Bytes found;
        require(peer.select("T", Table::primary, key, nullptr, &found) == 1U &&
                found == bytes, "reused chain content");
    };
    // Leave five occupied islands. No contiguous hole can hold a 1 MiB row.
    std::array<Bytes, 10U> blocks{};
    for (std::size_t i = 0U; i < blocks.size(); ++i) {
        blocks[i] = patterned(320U * 1024U, static_cast<std::uint32_t>(i));
        require(writer.upsert("T", primary_key(i), {}, 0U, blocks[i]), "seed fragmentation");
    }
    for (std::size_t i = 0U; i < blocks.size(); i += 2U) {
        require(peer.erase("T", Table::primary, primary_key(i)) == 1U, "open hole");
    }
    const auto fragmented = peer.available();
    const Conditions group{Bytes{73U, 0U, 8U, 255U}, {}, {}, {}};
    Results found;
    for (std::uint32_t trial = 0U; trial < 3U; ++trial) {
        const auto a = patterned(mib + trial, 40U + trial);
        const auto b = patterned(mib + 248U - trial, 50U + trial);
        require(writer.upsert("T", {21U}, group, 1U, a) &&
                writer.upsert("T", {22U}, group, 1U, b), "fragmented large insert");
        expect({21U}, a);
        expect({22U}, b);
        require(peer.select("T", 1U, group[0], &found, nullptr) == 2U &&
                ((found[0] == a && found[1] == b) || (found[0] == b && found[1] == a)),
                "fragmented condition snapshots");
        require(peer.erase("T", 1U, group[0]) == 2U && writer.available() == fragmented,
                "fragmented batch release");
    }
    for (std::size_t i = 1U; i < blocks.size(); i += 2U) {
        expect(primary_key(i), blocks[i]);
        require(writer.erase("T", Table::primary, primary_key(i)) == 1U, "release island");
    }
    // The mapped row header occupies 136 bytes, plus a one-byte topic and key.
    const auto full = patterned(initial - 138U, 61U);
    require(writer.upsert("T", {30U}, {}, 0U, full) && peer.available() == 0U, "full arena");
    require(!peer.upsert("T", {30U}, {}, 0U, {1U}), "replacement without spare pages");
    expect({30U}, full);
    require(peer.erase("T", Table::primary, {30U}) == 1U, "release full arena");
    for (std::uint8_t i = 0U; i < 64U; ++i) {
        require(writer.upsert("T", {i}, group, 1U, {i}), "split reclaimed chain");
    }
    for (std::uint8_t i = 0U; i < 64U; ++i) {
        expect({i}, {i});
    }
    require(peer.erase("T", 1U, group[0]) == 64U && writer.available() == initial,
            "large and small page reclamation");
}

void check_large_updates() {
    const Segment segment{segment_name()};
    Table writer;
    Table peer;
    writer.open(segment.name, 2U * 1024U * 1024U);
    peer.open(segment.name, 2U * 1024U * 1024U);
    const auto initial = writer.available();
    const Conditions fields{Bytes{1U}, Bytes{2U}, Bytes{3U}, Bytes{4U}};
    const Bytes key{1U};
    for (const auto size : {16383U, 16384U, 65539U, 131072U, 131073U}) {
        auto record = patterned(size, 71U);
        const auto alternate = patterned(size, 92U);
        require(writer.upsert("T", {0U}, fields, 4U, {0U}) &&
                writer.upsert("T", key, fields, 4U, record) &&
                writer.upsert("T", {2U}, fields, 4U, {2U}), "large group");
        const auto spare = peer.available();
        const auto update = [&](const Bytes& expected) {
            Bytes found;
            require(writer.upsert("T", key, fields, 4U, expected) &&
                    peer.select("T", Table::primary, key, nullptr, &found) == 1U &&
                    found == expected && peer.available() == spare, "large update bytes");
            for (std::size_t i{0U}; i < fields.size(); ++i) {
                require(peer.select("T", i + 1U, fields.at(i), nullptr, nullptr) == 3U,
                        "large update index");
            }
        };
        update(alternate);
        update(record);
        for (const auto pos : {0U, 4095U, 4096U, 8193U, size - 1U}) {
            record.at(pos) ^= 0xFFU;
            update(alternate);
            update(record);
        }
        auto moved = fields;
        moved.back() = {5U};
        require(writer.upsert("T", key, moved, 4U, alternate) &&
                peer.select("T", 4U, fields.back(), nullptr, nullptr) == 2U &&
                peer.select("T", 4U, moved.back(), nullptr, nullptr) == 1U, "changed index");
        require(peer.erase("T", 1U, fields.front()) == 3U && writer.available() == initial,
                "large group reclamation");
    }
}

void check_update_collisions() {
    // The 5600 B arena has five buckets per column. These one-byte keys
    // and both values of slot 1 collide in the revision 1/2 hash.
    const Segment segment{segment_name()};
    Table writer;
    Table reader;
    writer.open(segment.name, 5600U);
    reader.open(segment.name, 5600U);
    const auto initial = writer.available();
    const std::string topic{"T"};
    const Conditions a{Bytes{1U}, Bytes{9U}, {}, {}};
    const Conditions b{Bytes{6U}, Bytes{10U}, {}, {}};
    for (const auto id : {1U, 6U, 11U}) {
        const auto byte = static_cast<std::uint8_t>(id);
        require(writer.upsert(topic, {byte}, a, 2U, {byte}), "seed colliding rows");
    }
    Bytes found;
    const Bytes expanded = patterned(2048U, 12U);
    require(writer.upsert(topic, {6U}, b, 2U, expanded), "replace middle and move condition");
    require(reader.select(topic, 1U, a[0], nullptr, nullptr) == 2U &&
            reader.select(topic, 1U, b[0], nullptr, &found) == 1U && found == expanded &&
            reader.select(topic, 2U, a[1], nullptr, nullptr) == 2U &&
            reader.select(topic, 2U, b[1], nullptr, &found) == 1U && found == expanded,
            "changed value in same and different buckets");
    require(writer.upsert(topic, {6U}, a, 2U, expanded), "equal-size move");
    require(writer.upsert(topic, {6U}, b, 2U, expanded), "equal-size move back");
    require(writer.upsert(topic, {6U}, b, 2U, {8U}), "same-index shrink");
    const Conditions collision{Bytes{1U}, b[1], {}, {}};
    require(writer.upsert(topic, {6U}, collision, 2U, {7U}), "same bucket changed condition");
    require(reader.select(topic, 1U, b[0], nullptr, nullptr) == 0U &&
            reader.select(topic, 1U, a[0], nullptr, nullptr) == 3U, "bucket identity is not equality");
    require(writer.upsert(topic, {6U}, b, 2U, {8U}), "restore colliding value");
    require(reader.select(topic, Table::primary, {6U}, nullptr, &found) == 1U &&
            found == Bytes{8U}, "stale body after shrink");
    require(writer.upsert(topic, {11U}, {}, 0U, {9U}), "drop indexes at head");
    require(writer.upsert(topic, {1U}, b, 2U, {10U}), "replace tail");
    require(reader.select(topic, 2U, a[1], nullptr, nullptr) == 0U &&
            reader.erase(topic, 1U, b[0]) == 2U &&
            reader.select(topic, Table::primary, {11U}, nullptr, &found) == 1U &&
            found == Bytes{9U}, "collision damaged neighbouring keys");
    require(writer.erase(topic, Table::primary, {11U}) == 1U &&
            reader.available() == initial, "replacement page accounting");
}

void check_word_conditions() {
    // Exactly 16 buckets. The revision 1/2 multiplier is 33, so changing
    // a byte by 16 or appending a multiple of 16 preserves the bucket.
    const Bytes word{0U, 128U, 255U, 1U};
    const auto a = patterned(256U, 1U);
    const auto b = patterned(256U, 2U);
    const auto c = patterned(256U, 3U);
    for (std::size_t slot = 0U; slot < 4U; ++slot) {
        const Segment segment{segment_name()};
        Table table;
        table.open(segment.name, 16448U);
        Conditions fields{Bytes{}, Bytes{5U}, Bytes(259U, 7U), Bytes{1U, 2U}};
        fields[slot] = word;
        const Bytes key(319U, 8U);
        require(table.upsert("A", {}, fields, 4U, a) && table.upsert("A", key, fields, 4U, b) &&
                table.upsert("Q", {}, fields, 4U, c) && table.upsert("AP", {}, fields, 4U, c),
                "word condition topic collisions");
        auto other = fields;
        other[slot].back() = 17U;
        auto longer = fields;
        longer[slot].push_back(0U);
        require(table.upsert("A", {1U}, other, 4U, c) && table.upsert("A", {2U}, longer, 4U, c),
                "word condition value collisions");
        Results found;
        const auto check = [&](const Bytes& expected) {
            require(table.select("A", slot + 1U, word, &found, nullptr) == 2U &&
                    ((found[0] == a && found[1] == expected) || (found[0] == expected && found[1] == a)),
                    "full topic and condition equality");
        };
        check(b);
        require(table.upsert("A", key, fields, 4U, c), "same-size replacement");
        check(c);
        require(table.erase("A", Table::primary, key) == 1U &&
                table.select("A", slot + 1U, word, &found, nullptr) == 1U && found[0] == a,
                "reused snapshot prefix after erase");
    }
}

void check_condition_chain() {
    // Four interleaved groups collide in one of 16 buckets. Each row uses
    // one page, starting at page 1, which is a non-match at the chain tail.
    const Segment segment{segment_name()};
    constexpr std::size_t bytes{16448U};
    Table table;
    table.open(segment.name, bytes);
    const auto pages = table.available() / 248U;
    for (std::uint8_t id = 0U; id < 16U; ++id) {
        const auto group = static_cast<std::uint8_t>((id % 4U) * 16U);
        const Conditions fields{Bytes{0U, 0U, 0U, group}, {}, {}, {}};
        require(table.upsert("T", {id}, fields, 1U, {id}), "seed condition chain");
    }
    Results found;
    const auto select = [&] { return table.select("T", 1U, {0U, 0U, 0U, 16U}, &found, nullptr); };
    require(select() == 4U, "interleaved match count");
    std::sort(found.begin(), found.end());
    require(found == Results{{1U}, {5U}, {9U}, {13U}}, "interleaved match content");

    // Damage a non-matching row. Skipping it without validating the mapped
    // metadata would silently accept corruption after the last valid hit.
    Mapping mapping;
    mapping.open(segment.name, bytes);
    constexpr std::size_t firstPage{64U + 7U * 16U * 4U};
    const auto firstRow = firstPage + pages * 8U; // Revision 2 packs page headers first.
    const auto reject = [&](std::size_t offset, std::uint32_t value, const char* reason) {
        auto* const target = &mapping.data()[offset];
        std::uint32_t saved{};
        std::memcpy(&saved, target, sizeof(saved));
        std::memcpy(target, &value, sizeof(value));
        bool rejected = false;
        try {
            static_cast<void>(select());
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        std::memcpy(target, &saved, sizeof(saved));
        require(rejected, reason);
    };
    reject(firstPage + 1U, 0U, "zero extent length");
    reject(firstRow + 12U, 0U, "missing condition slot");
    reject(firstRow + 12U, 5U, "invalid condition count");
    reject(firstRow + 16U, 1U, "schema in condition chain");
    reject(firstRow + 20U, 0U, "empty stored topic");
    reject(firstRow + 44U, UINT32_MAX, "overflowing payload length");
    reject(firstRow + 52U, 16U, "incorrect condition bucket");
    reject(firstRow + 88U, 1U, "cyclic condition link");
    reject(firstRow + 88U, UINT32_MAX, "out-of-range condition link");
    require(select() == 4U, "restored condition chain");

    // A second mapping can invalidate a cached interior page while leaving
    // the bucket head unchanged. Reuse the freed page in a different topic.
    Table peer;
    peer.open(segment.name, bytes);
    require(peer.erase("T", Table::primary, {5U}) == 1U &&
            peer.upsert("U", {5U}, {}, 0U, {99U}), "replace interior page");
    require(select() == 3U, "cached page after peer replacement");
    found.resize(3U);
    std::sort(found.begin(), found.end());
    require(found == Results{{1U}, {9U}, {13U}}, "returned an obsolete match");

    // Insert through the reader after the peer changed the chain. This
    // fills the hint entry before the peer replaces its head.
    const Conditions hit{Bytes{0U, 0U, 0U, 16U}, {}, {}, {}};
    const Conditions miss{Bytes{0U, 0U, 0U, 32U}, {}, {}, {}};
    require(table.upsert("T", {16U}, hit, 1U, {16U}) &&
            table.upsert("T", {17U}, miss, 1U, {17U}), "extend learned chain");
    require(select() == 4U, "local insertion after peer update");
    found.resize(4U);
    std::sort(found.begin(), found.end());
    require(found == Results{{1U}, {9U}, {13U}, {16U}}, "wrong extended chain");
    require(peer.erase("T", Table::primary, {17U}) == 1U &&
            table.upsert("T", {18U}, hit, 1U, {18U}), "replace learned head");
    require(select() == 5U, "stale head after local insertion");
    found.resize(5U);
    std::sort(found.begin(), found.end());
    require(found == Results{{1U}, {9U}, {13U}, {16U}, {18U}}, "wrong rebuilt chain");
}

void check_shared_hint_slot() {
    // Two 13-page chains in distinct buckets alias the same hint slot.
    // Each tail is a match beyond the 12 cached pages. The non-matches
    // in the middle of each chain enable the local page directory.
    const Segment segment{segment_name()};
    constexpr std::size_t bytes{16448U};
    Table table;
    Table peer;
    table.open(segment.name, bytes);
    peer.open(segment.name, bytes);
    const std::array<Bytes, 2U> words{Bytes{0U, 0U, 0U, 0U}, Bytes{0U, 0U, 0U, 2U}};
    std::array<Results, 2U> expected{};
    for (std::uint8_t id = 0U; id < 26U; ++id) {
        const auto group = id % 2U;
        Conditions fields{words[group], {}, {}, {}};
        if (id == 4U || id == 5U) {
            fields[0].back() += 16U;
        } else {
            expected[group].push_back({id});
        }
        require(table.upsert("T", {id}, fields, 1U, {id}), "seed shared hint slot");
    }
    Results found;
    const auto check = [&](std::size_t group) {
        const auto count = table.select("T", 1U, words[group], &found, nullptr);
        found.resize(count);
        std::sort(found.begin(), found.end());
        require(found == expected[group], "shared hint slot returned stale or truncated results");
    };
    for (const auto group : {0U, 0U, 0U, 1U, 1U, 0U}) {
        check(group);
    }
    const Conditions moved{words[1], {}, {}, {}};
    require(peer.upsert("T", {0U}, moved, 1U, {0U}), "move uncached tail");
    expected[0].erase(expected[0].begin());
    expected[1].insert(expected[1].begin(), Bytes{0U});
    check(0U);
    check(1U);
}

void check_split_reads() {
    const Segment segment{segment_name()};
    Table table;
    table.open(segment.name, 131072U);
    for (const auto size : {4095U, 4096U, 4097U, 32767U, 32768U, 32769U}) {
        const auto record = patterned(size, 19U);
        require(table.upsert("T", {2U}, {}, 0U, record), "split insert");
        for (const auto requested : {0U, 52U, 256U, 257U}) {
            Table::Prefix prefix{};
            prefix.length = requested;
            Bytes data;
            require(table.select("T", Table::primary, {2U}, nullptr, &data, &prefix) == 1U,
                    "split read");
            const auto expected = (size >= 4096U && requested <= 256U) ? requested : 0U;
            require(prefix.length == expected && data.size() == (size - expected) &&
                    std::equal(record.begin(), record.begin() + expected, prefix.bytes.begin()) &&
                    std::equal(record.begin() + expected, record.end(), data.begin()), "split boundary");
        }
    }
}

void check_versions() {
    const Segment segment{segment_name()};
    constexpr std::size_t size = 65536U;
    constexpr std::size_t version = 16U + 12U; // Signature offset + bytes and magic
    Mapping mapping;
    std::size_t initial = 0U;
    {
        Table creator;
        creator.open(segment.name, size);
        mapping.open(segment.name, size); // Keep Windows mapping alive across reopens.
    }
    const std::uint32_t legacy = 1U;
    const auto data = patterned(40001U, 91U);
    std::memcpy(&mapping.data()[version], &legacy, sizeof(legacy));
    // Force the v1 recovery path to rebuild an empty arena from its own layout.
    mapping.data()[0] = 2U; // Phase::Staging
    std::memset(&mapping.data()[64U], 0, size - 64U);
    {
        Table writer;
        writer.open(segment.name, size);
        initial = writer.available();
        require(writer.upsert("T", {1U}, {}, 0U, data), "legacy insert");
        require(std::memcmp(&mapping.data()[version], &legacy, sizeof(legacy)) == 0,
                "legacy segment upgraded on write");
    }
    const std::uint32_t unsupported = 999U;
    std::memcpy(&mapping.data()[version], &unsupported, sizeof(unsupported));
    Bytes snapshot(size);
    std::memcpy(snapshot.data(), mapping.data(), size);
    bool rejected = false;
    try {
        Table incompatible;
        incompatible.open(segment.name, size);
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    require(rejected && std::memcmp(mapping.data(), snapshot.data(), size) == 0,
            "unknown version must fail without changes");
    std::memcpy(&mapping.data()[version], &legacy, sizeof(legacy));
    Table reader;
    reader.open(segment.name, size);
    Bytes found;
    require(reader.select("T", Table::primary, {1U}, nullptr, &found) == 1U &&
            found == data, "legacy reopen");
    // First page has less than 256 B left, so both prefix and tail span pages.
    Table::Prefix prefix{};
    prefix.length = 256U;
    require(reader.select("T", Table::primary, {1U}, nullptr, &found, &prefix) == 1U &&
            prefix.length == 256U && found.size() == (data.size() - 256U) &&
            std::equal(data.begin(), data.begin() + 256, prefix.bytes.begin()) &&
            std::equal(data.begin() + 256, data.end(), found.begin()), "legacy split read");
    require(reader.erase("T", Table::primary, {1U}) == 1U && reader.available() == initial &&
            std::memcmp(&mapping.data()[version], &legacy, sizeof(legacy)) == 0, "legacy release");
    // 136 + 317 + 29 + 3 * 4 = 494. The fourth condition crosses the
    // second 248-byte payload boundary, following a multi-page topic.
    const std::string topic(317U, 'T');
    const Bytes word{0U, 255U, 8U, 7U};
    const Conditions fields{Bytes(4U, 1U), Bytes(4U, 2U), Bytes(4U, 3U), word};
    require(reader.upsert(topic, Bytes(29U, 1U), fields, 4U, data), "legacy condition insert");
    Results rows;
    // The final bytes 7 and 28 hash to the same bucket in this 63-bucket arena.
    require(reader.select(topic, 4U, word, &rows, nullptr) == 1U && rows[0] == data &&
            reader.select(topic, 4U, {0U, 255U, 8U, 28U}, &rows, nullptr) == 0U,
            "condition straddling legacy pages");
    // The header and tail both span pages. A fallback must discard the previous header.
    Results headers;
    Table::Split split{256U, headers};
    for (const auto requested : {256U, 257U, 52U, 0U, 256U}) {
        split.length = requested;
        const auto expected = (requested <= 256U) ? requested : 0U;
        require(reader.select(topic, 4U, word, &rows, nullptr, nullptr, &split) == 1U &&
                headers.size() == 1U && headers.front().size() == expected &&
                std::equal(data.begin(), data.begin() + expected, headers.front().begin()) &&
                rows.front().size() == (data.size() - expected) &&
                std::equal(data.begin() + expected, data.end(), rows.front().begin()),
                "split condition crossing legacy pages");
    }
    split.minimum = data.size() + 1U;
    require(reader.select(topic, 4U, word, &rows, nullptr, nullptr, &split) == 1U &&
            headers.front().empty() && rows.front() == data, "fragmented condition below threshold");
    // Recover three legacy rows in the same four condition chains. Replacing
    // and then erasing the middle row must preserve both neighbours.
    require(reader.upsert(topic, {2U}, fields, 4U, {2U}) &&
            reader.upsert(topic, {3U}, fields, 4U, {3U}), "legacy neighbours");
    mapping.data()[0] = 2U; // Phase::Staging
    Table rebuilt;
    rebuilt.open(segment.name, size);
    require(rebuilt.upsert(topic, {2U}, fields, 4U, {9U}) &&
            rebuilt.select(topic, Table::primary, {2U}, nullptr, &found) == 1U &&
            found == Bytes{9U} && reader.erase(topic, Table::primary, {2U}) == 1U,
            "legacy middle replacement");
    for (std::size_t slot{0U}; slot < fields.size(); ++slot) {
        require(rebuilt.select(topic, slot + 1U, fields.at(slot), &rows, nullptr) == 2U &&
                ((rows.at(0U) == data && rows.at(1U) == Bytes{3U}) ||
                 (rows.at(1U) == data && rows.at(0U) == Bytes{3U})), "legacy neighbour links");
    }
    require(reader.erase(topic, 4U, word) == 2U && rebuilt.available() == initial,
            "legacy rebuilt page reclamation");
}

void write_row(Table& table, Rows& rows, const std::string& topic, const Bytes& key,
               std::mt19937& random, std::size_t step) {
    Sample next{};
    next.payload.assign(1U + (random() % 1700U), static_cast<std::uint8_t>(step % 256U));
    next.count = random() % (next.conditions.size() + 1U);
    for (std::size_t j = 0U; j < next.count; ++j) {
        next.conditions.at(j) = field(random() % 11U);
    }
    const auto before = table.available();
    if (table.upsert(topic, key, next.conditions, next.count, next.payload)) {
        rows.insert_or_assign(key, std::move(next));
    } else {
        require(table.available() == before, "failed write consumed pages");
    }
    Bytes found;
    const auto expected = rows.find(key);
    const auto matched = table.select(topic, Table::primary, key, nullptr, &found);
    if (expected != rows.end()) {
        require(matched == 1U && found == expected->second.payload, "bad upsert or rollback");
    } else {
        require(matched == 0U, "failed write became visible");
    }
}

void scan(Table& table, Rows& rows, const std::string& topic, std::size_t column,
          const Bytes& target, bool remove) {
    Results expected;
    auto it = rows.begin();
    while (it != rows.end()) {
        const Sample& row = it->second;
        const bool hit = (column == Table::primary) ? it->first == target :
            ((column <= row.count) && (row.conditions.at(column - 1U) == target));
        if (hit) {
            expected.push_back(row.payload);
        }
        if (hit && remove) {
            it = rows.erase(it);
        } else {
            ++it;
        }
    }
    Results found;
    if (remove) {
        require(table.erase(topic, column, target) == expected.size(), "deleted count");
        require(table.select(topic, column, target, nullptr, nullptr) == 0U, "stale index");
    } else {
        require(table.select(topic, column, target, &found, nullptr) == expected.size(), "lookup count");
        std::sort(expected.begin(), expected.end());
        std::sort(found.begin(), found.end());
        require(found == expected, "lookup values");
    }
}

void check_reopen(const std::string& name, std::size_t capacity, const Model& model) {
    Table reader;
    reader.open(name, capacity);
    for (const auto& topic : model) {
        require(reader.select(topic.first, Table::all, {}, nullptr, nullptr) == topic.second.size(),
                "reopen count");
        for (const auto& entry : topic.second) {
            Bytes observed;
            require(reader.select(topic.first, Table::primary, entry.first, nullptr, &observed) == 1U &&
                    observed == entry.second.payload, "reopen content");
        }
    }
}

void exercise(std::size_t capacity, std::mt19937& random) {
    const Segment segment{segment_name()};
    Table table;
    table.open(segment.name, capacity);
    const auto initial = table.available();
    Model model;
    std::size_t step = 0U;
    try {
        for (; step < steps; ++step) {
            const auto length = ((random() % 3U) == 0U) ? 317U : 5U;
            const std::string topic(length, static_cast<char>('a' + (random() % 5U)));
            const Bytes key = primary_key(random() % 24U);
            const auto column = random() % Table::all;
            const auto op = random() % 10U;
            auto& rows = model[topic];
            if (op < 6U) {
                write_row(table, rows, topic, key, random, step);
            } else {
                const Bytes target = (column == Table::primary) ? key : field(random() % 11U);
                scan(table, rows, topic, column, target, op < 8U);
            }
            require(table.select(topic, Table::all, {}, nullptr, nullptr) == rows.size(), "topic count");
            if ((step % 501U) == 0U) {
                check_reopen(segment.name, capacity, model);
            }
        }
        check_reopen(segment.name, capacity, model);
        std::size_t remaining = 0U;
        for (const auto& topic : model) {
            for (const auto& entry : topic.second) {
                require(table.erase(topic.first, Table::primary, entry.first) == 1U, "final erase");
                ++remaining;
            }
        }
        require(remaining > 0U && initial == table.available(), "page reclamation");
    } catch (const std::exception& e) {
        throw std::runtime_error("capacity=" + std::to_string(capacity) +
            " step=" + std::to_string(step) + " " + e.what());
    }
    std::cout << "PASS  table model  bytes=" << capacity << " steps=" << steps << " seed=" << seed << '\n';
}
} // namespace

int main() {
    try {
        check_open_guards();
        check_lifetime();
        check_versions();
        check_large_updates();
        check_update_collisions();
        check_word_conditions();
        check_condition_chain();
        check_shared_hint_slot();
        check_split_reads();
        check_large_chains();
        std::mt19937 random(seed);
        for (const auto capacity : std::array<std::size_t, 3U>{4096U, 20613U, 524288U}) {
            exercise(capacity, random);
        }
    } catch (const std::exception& e) {
        std::cerr << "table_model_test failed: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
