// Public-API checks for direct and fragmented dynamic key reads.
#include "CShmRobustMutex.h"
#include "DssShmDataStore.h"
#include "Sensor.hpp"

#include <array>
#include <cstdint>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Store = DSS::DssDomainShmStore;
using Data = DSS::CDynamicInstance;
using Profile = DSS::CdrProfile;
using Bytes = std::vector<std::uint8_t>;
const std::string topic{"Direct"};
constexpr std::size_t capacity{256U * 1024U};

void require(bool ok, const char* message) {
    if (!ok) { throw std::runtime_error{message}; }
}

struct Domain final {
    const Profile profile;
    const int id{710000000 + static_cast<int>(DSS::CShmRobustMutex::current_pid() % 10000000)};
    ~Domain() noexcept { static_cast<void>(Store::remove_segment(id, profile)); }
};

// Sensor has no optional fields, so its generated CDR is valid for both profiles.
bool put(Store& store, const Sensor& row, const Bytes& bytes) {
    std::array<Bytes, DSS::MAX_COND_FIELDS> conditions{};
    for (std::size_t i{0U}; i < Sensor::COND_COUNT; ++i) {
        conditions.at(i) = row.extract_cond_slot_bytes(i);
    }
    return store.upsert_raw(topic, row.extract_composite_key_bytes(), conditions, Sensor::COND_COUNT, bytes);
}

void check_contiguous(const DSS::CTypeRegistry& registry, Profile profile) {
    const Sensor a{1, 2, 3, 4, 5, Bytes(65539U, 0x5aU)};
    const Sensor b{1, 2, 6, 7, 8, Bytes(65539U, 0xa5U)};
    const auto first = a.to_cdr_buffer();
    const auto second = b.to_cdr_buffer();
    auto out = Data::create(registry, "Sensor");
    require(out && out->from_cdr_buffer(second, profile), "create large probe");
    {
        Domain domain{profile};
        Store writer{domain.id, capacity, registry, profile};
        Store reader{domain.id, capacity, registry, profile};
        require(reader.register_topic_type(topic, "Sensor") && put(writer, a, first), "seed large row");
        // The same instance acts as key and destination. Prime both decode buffers.
        const auto read = [&] { return reader.find_by_key(topic, *out, *out); };
        require(read() && read() && out->to_cdr_buffer(profile) == first, "alias key and output");
        const auto reject = [&](const Bytes& bad) {
            require(put(writer, b, bad), "insert malformed row");
            require(!read() && out->to_cdr_buffer(profile) == first, "invalid CDR changed active data");
        };
        auto bad = second;
        bad.at(1U) = 0U;
        reject(bad);
        if (profile == Profile::Xcdr1Final) {
            bad = second;
            bad.at(3U) = 1U;
            reject(bad);
        }
        bad = second;
        bad.at(24U) = 255U; // Sequence length follows the encapsulation and five longs.
        reject(bad);
        bad = second;
        bad.pop_back();
        reject(bad);
        bad = second;
        bad.push_back(0U);
        reject(bad);
        require(put(writer, b, second) && read() && out->to_cdr_buffer(profile) == second,
                "retry after malformed CDR");

        std::promise<void> start;
        auto writes = std::async(std::launch::async, [&, gate = start.get_future()] {
            gate.wait();
            for (unsigned i{0U}; i < 256U; ++i) {
                require(put(writer, a, first) && put(writer, b, second), "concurrent replacement");
            }
        });
        start.set_value();
        for (unsigned i{0U}; i < 256U; ++i) {
            require(read(), "row lost during replacement");
            const auto actual = out->to_cdr_buffer(profile);
            require(actual == first || actual == second, "torn CDR");
        }
        writes.get();
        require(read() && out->to_cdr_buffer(profile) == second, "last replacement");
        require(put(writer, a, first) && writer.erase_by_key(topic, *out) && !read(), "delete and miss");
    }
    require(out->to_cdr_buffer(profile) == second, "result borrowed deleted or unmapped memory");
}

void check_layouts(Profile profile) {
    DSS::CTypeRegistry registry;
    require(registry.load_idl_string(
        "typedef sequence<octet, 40960> Body;"
        "@final struct Packet { @key long id; boolean flag; double stamp; Body payload; };"
        "@final struct Variable { @key long id; string name; Body payload; };"
        "@final struct Extra { @key long id; Body payload; long after; };"), "layout IDL");
    Domain domain{profile};
    Store store{domain.id, capacity, registry, profile};
    for (const std::string type : {"Packet", "Variable", "Extra"}) {
        auto row = Data::create(registry, type);
        require(row && store.register_topic_type(type, type) && row->set("id", 12) &&
                row->set("payload", Bytes(40960U, 91U)), "large layout");
        if (type == "Packet") {
            require(row->set("flag", true) && row->set("stamp", 3.5), "aligned double");
        } else if (type == "Variable") {
            require(row->set("name", std::string{"not fixed"}), "string before sequence");
        } else {
            require(row->set("after", 43), "scalar after sequence");
        }
        const auto original = row->to_cdr_buffer(profile);
        require(!original.empty() && store.upsert(type, *row) == original, "dynamic insert");
        const auto got = store.find_by_key(type, *row);
        require(got && got->to_cdr_buffer(profile) == original, "dynamic layout mismatch");
        if (type == "Packet") {
            require(original.size() == 40960U + 24U, "unexpected aligned prefix size");
            auto bad = original;
            bad.at(8U) = 2U;
            const auto key = row->extract_composite_key_bytes();
            require(store.upsert_raw(type, key, {}, 0U, bad) &&
                    !store.find_by_key(type, *row, *got) && got->to_cdr_buffer(profile) == original,
                    "invalid boolean before sequence");
            bad = original;
            // Matching wire count and body length but outside the IDL bound.
            bad.at(20U) = 1U;
            bad.push_back(1U);
            require(store.upsert_raw(type, key, {}, 0U, bad) &&
                    !store.find_by_key(type, *row, *got) && got->to_cdr_buffer(profile) == original,
                    "oversized sequence accepted");
        }
        require(row->set("payload", Bytes{}) && !store.upsert(type, *row).empty() &&
                store.find_by_key(type, *row, *got) &&
                got->to_cdr_buffer(profile) == row->to_cdr_buffer(profile), "fallback after large read");
    }
}

void check_fragmented(const DSS::CTypeRegistry& registry, Profile profile) {
    Domain domain{profile};
    Store store{domain.id, capacity, registry, profile};
    require(store.register_topic_type(topic, "Sensor"), "fragment schema");
    // Exhaust contiguous runs, then free separated rows smaller than the target.
    Sensor filler{1, 0, 3, 4, 5, Bytes(32768U, 0x11U)};
    while (filler.sensor_id < 10 && put(store, filler, filler.to_cdr_buffer())) {
        ++filler.sensor_id;
    }
    require(filler.sensor_id >= 6 && filler.sensor_id < 10, "fragment layout");
    for (const auto id : {0, 2, 4}) {
        filler.sensor_id = id;
        require(store.erase_raw_by_key(topic, filler.extract_composite_key_bytes()), "free fragment");
    }
    Sensor target{2, 3, 4, 5, 6, Bytes(65539U, 0x77U)};
    const auto bytes = target.to_cdr_buffer();
    require(put(store, target, bytes), "insert fragmented row");
    target.reading = 0;
    target.payload.assign(65539U, 0x33U);
    const auto seed = target.to_cdr_buffer();
    auto out = Data::create(registry, "Sensor");
    require(out && out->from_cdr_buffer(seed, profile) && out->from_cdr_buffer(seed, profile),
            "prepare fragmented read");
    require(store.find_by_key(topic, *out, *out) && out->to_cdr_buffer(profile) == bytes,
            "fragmented read");
}
} // namespace

int main(int argc, char** argv) try {
    DSS::CTypeRegistry registry;
    require(argc == 2 && registry.load_idl_file(argv[1]), "Sensor IDL");
    for (const auto profile : {Profile::DssLegacy, Profile::Xcdr1Final}) {
        check_contiguous(registry, profile);
        check_fragmented(registry, profile);
        check_layouts(profile);
    }
    std::cout << "PASS direct and fragmented reads, rollback, replacement and ownership\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
