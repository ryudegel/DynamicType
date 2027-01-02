// A failed decode must not publish partially written fields, including on the
// first call. Keep these checks active in Release builds.
#include "CShmRobustMutex.h"
#include "DssShmDataStore.h"
#include "Sensor.hpp"

#include <array>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace {
using Bytes = std::vector<std::uint8_t>;
using Data = DSS::CDynamicInstance;
using Profile = DSS::CdrProfile;
using Store = DSS::DssDomainShmStore;

void require(bool ok, const char* what) {
    if (!ok) { throw std::runtime_error{what}; }
}

void reject(Data& item, const Bytes& frame, Profile profile) {
    const auto before = item.to_cdr_buffer(profile);
    require(!item.from_cdr_buffer(frame, profile), "accepted malformed sample");
    require(item.to_cdr_buffer(profile) == before, "decode changed visible state on failure");
}

void check_sequence(const DSS::CTypeRegistry& registry, Profile profile) {
    const Sensor large{10, 11, 12, 13, 14, Bytes(65539U, 0x7aU)};
    const Sensor empty{20, 21, 22, 23, 24, {}};
    const Sensor small{30, 31, 32, 33, 34, {0U, 1U, 255U}};
    const auto full = large.to_cdr_buffer();
    auto truncated = full;
    truncated.pop_back();
    auto trailing = small.to_cdr_buffer();
    trailing.push_back(0U);

    const auto item = Data::create(registry, "Sensor");
    require(item != nullptr, "create Sensor");
    // Each rejected frame contains different keys, conditions and reading.
    reject(*item, truncated, profile);
    require(item->from_cdr_buffer(full, profile), "recover after failed first decode");
    Data saved{*item};
    require(item->from_cdr_buffer(empty.to_cdr_buffer(), profile), "clear payload");
    reject(*item, Bytes(full.begin(), full.begin() + 9), profile);
    reject(*item, trailing, profile);
    reject(*item, truncated, profile);
    require(item->from_cdr_buffer(small.to_cdr_buffer(), profile) &&
            item->extract_composite_key_bytes() == small.extract_composite_key_bytes() &&
            item->get_as_bytes("payload") == small.payload, "member slots after retry");
    require(saved.to_cdr_buffer(profile) == full, "copy changed during reuse");
    saved = *item;
    require(saved.from_cdr_buffer(full, profile) && saved.to_cdr_buffer(profile) == full &&
            item->to_cdr_buffer(profile) == small.to_cdr_buffer(), "assignment shared staging state");

    // The input CDR resides in the destination's active sequence. Do not access
    // the borrowed storage once the successful read has replaced the sample.
    const auto holder = Data::create(registry, "Sensor");
    require(holder && holder->set("payload", full), "seed aliased input");
    const DSS::FieldValue* field{nullptr};
    require(holder->try_get_raw_value("payload", field) && field, "borrow payload");
    const auto* frame = std::get_if<Bytes>(field);
    require(frame && holder->from_cdr_buffer(frame->data(), frame->size(), profile) &&
            holder->to_cdr_buffer(profile) == full, "aliased first decode");
}

void check_output_reuse(const DSS::CTypeRegistry& registry) {
    Bytes out{0x81U};
    DSS::CdrStream::write_header(out);
    require(out == Bytes{0x81U, 0U, 1U, 0U, 0U}, "header must append to existing bytes");

    const auto item = Data::create(registry, "Sensor");
    require(item != nullptr, "create output sample");
    for (const auto size : {524291U, 0U, 1048576U, 3U}) {
        Sensor sample{-1, 2, -3, 4, -5, Bytes(size, 0x3cU)};
        if (!sample.payload.empty()) { sample.payload.back() = 0xffU; }
        const auto expected = sample.to_cdr_buffer();
        require(item->from_cdr_buffer(expected) && item->to_cdr_buffer(out) == expected.size() &&
                out == expected, "reused output must replace the count and all payload bytes");
    }
}

void check_word_layout(Profile profile) {
    DSS::CTypeRegistry registry;
    require(registry.load_idl_string(
        "enum Mode { Off, On }; typedef unsigned long Count;"
        "@final struct Config { @key long site; @cond Mode mode; @key Count tag; float gain; };"
        "@final struct Message : Config { sequence<octet,3> body; };"
        "@final struct ByteKey { @key long site; @key sequence<octet,3> code; };"),
        "scalar layout IDL");
    const Bytes fixed{0U, 1U, 0U, 0U, 0xfeU, 0xffU, 0xffU, 0xffU, 1U, 0U, 0U, 0U,
                      0x67U, 0x45U, 0x23U, 0xf1U, 0U, 0U, 0xc0U, 0x3fU};
    Bytes message{fixed};
    message.insert(message.end(), {3U, 0U, 0U, 0U, 11U, 12U, 13U});
    const Bytes key{0xfeU, 0xffU, 0xffU, 0xffU, 0x67U, 0x45U, 0x23U, 0xf1U};
    const auto item = Data::create(registry, "Message");
    require(item && item->from_cdr_buffer(message, profile) &&
            item->calculate_cdr_size(profile) == message.size() &&
            item->get_as_int64("site") == -2 && item->get_as_uint64("tag") == 0xf1234567U &&
            item->get_as_double("gain") == 1.5 && item->get_as_int64("mode") == 1 &&
            item->extract_composite_key_bytes() == key &&
            item->extract_cond_slot_bytes(0U) == Bytes{1U, 0U, 0U, 0U} &&
            item->to_cdr_buffer(profile) == message, "mixed words, inherited keys and bounded tail");
    auto bad = message;
    bad.at(4U) = 42U;
    bad.at(fixed.size()) = 4U;
    bad.push_back(14U);
    reject(*item, bad, profile); // matching wire count but beyond the IDL bound
    reject(*item, fixed, profile);
    require(item->to_cdr_buffer(profile) == message, "word rollback");
    const auto config = Data::create(registry, "Config");
    require(config && config->from_cdr_buffer(fixed, profile) &&
            config->to_cdr_buffer(profile) == fixed, "fixed scalar record");
    reject(*config, message, profile);
    bad = fixed;
    bad.pop_back();
    reject(*config, bad, profile);

    const auto variable = Data::create(registry, "ByteKey");
    const Bytes variableKey{12U, 0U, 0U, 0U, 2U, 0U, 0U, 0U, 44U, 55U};
    require(variable && variable->set("site", 12) && variable->set("code", Bytes{44U, 55U}) &&
            variable->extract_composite_key_bytes() == variableKey, "variable key fallback");
}

void check_schema_slots() {
    DSS::CTypeRegistry registry;
    require(!registry.load_idl_string("union Bad switch(long) { case 1: long _d; };"),
            "union arm collides with discriminator");
    require(!registry.load_idl_string("union Duplicate switch(long) { case 1: long a; case 2: long a; };"),
            "union arms share a name");
    require(registry.load_idl_string("union Multi switch(long) { case 1: case 2: long a; };"),
            "multiple labels for one arm");
    std::string idl{"typedef long Count; struct Base { @id(77) @key Count site; };"
                    "struct Wide : Base { @id(3) long _d;"};
    for (std::size_t i = 0U; i < 20U; ++i) {
        idl += " Count value" + std::to_string(i) + ";";
    }
    require(registry.load_idl_string(idl + " };"), "wide schema");
    const auto src = Data::create(registry, "Wide");
    const auto dst = Data::create(registry, "Wide");
    require(src && dst && src->set("site", 5) && src->set("_d", 7) &&
            src->set_value(23U, std::int32_t{31}) == DSS::MemberStatus::Ok, "write wide schema");
    const auto bytes = src->to_cdr_buffer();
    require(!bytes.empty() && dst->from_cdr_buffer(bytes), "read wide schema");
    std::int32_t site{};
    require(dst->get_value(77U, site) == DSS::MemberStatus::Ok && site == 5 &&
            dst->get_as_int64("_d") == 7 && dst->get_as_int64("value19") == 31 &&
            dst->get_as_int64("value18") == 0, "member IDs are independent of slot order");
    const DSS::FieldValue* missing{nullptr};
    require(!dst->try_get_raw_value("missing", missing), "unknown name mapped to a slot");
}

void check_nested(Profile profile) {
    DSS::CTypeRegistry registry;
    require(registry.load_idl_string(
        "union Choice switch (long) { case 1: long number; case 2: string<16> label; };"
        "@final struct Envelope { @optional long tag; Choice choice; boolean valid; };"),
        "union schema");
    auto item = Data::create(registry, "Envelope");
    auto writer = Data::create(registry, "Envelope");
    require(item && writer && item->set("tag", 5) && item->set("choice.number", 7) &&
            writer->set("choice.label", std::string{"second"}) && writer->set("valid", true),
            "union values");
    const auto old = item->to_cdr_buffer(profile);
    const auto next = writer->to_cdr_buffer(profile);
    auto broken = next;
    broken.back() = 2U; // Reject only after optional reset and discriminator switch.
    reject(*item, broken, profile);
    require(item->is_optional_present("tag") && item->get_as_int64("choice._d") == 1,
            "partial discriminator change");
    require(item->from_cdr_buffer(next, profile) && !item->is_optional_present("tag") &&
            item->get_as_string("choice.label") == "second", "switch to string");
    require(item->from_cdr_buffer(old, profile) && item->to_cdr_buffer(profile) == old,
            "restore previous union branch");
}

struct Domain final {
    const int id{690000000 + static_cast<int>(DSS::CShmRobustMutex::current_pid() % 10000000)};
    ~Domain() noexcept { static_cast<void>(Store::remove_segment(id)); }
};

void check_results(const DSS::CTypeRegistry& registry) {
    const std::string topic{"Retained"};
    const Sensor a{1, 2, 7, 4, 5, {11U}};
    const Sensor b{1, 3, 7, 4, 6, {22U}};
    const auto first = a.to_cdr_buffer();
    const auto second = b.to_cdr_buffer();
    std::shared_ptr<Data> retained;
    {
        Domain domain;
        Store store{domain.id, 4U * 1024U * 1024U, registry};
        require(store.register_topic_type(topic, "Sensor") &&
                store.upsert_static(topic, a) == first, "static insert");
        auto probe = Data::create(registry, "Sensor");
        require(probe && probe->from_cdr_buffer(second), "key probe");
        std::array<Bytes, DSS::MAX_COND_FIELDS> conds{};
        conds.at(Sensor::COND_SLOT_zone) = Sensor::make_cond_key_zone(b.zone);
        conds.at(Sensor::COND_SLOT_state) = Sensor::make_cond_key_state(b.state);
        auto broken = second;
        broken.pop_back();
        require(store.upsert_raw(topic, b.extract_composite_key_bytes(), conds, Sensor::COND_COUNT,
                                 broken), "seed malformed raw record");
        const auto hits = store.find_by_cond(topic, "Sensor", "zone", a.zone);
        require(hits.size() == 1U && hits.front() && hits.front()->to_cdr_buffer() == first,
                "malformed condition result escaped");
        retained = hits.front();
        require(!store.find_by_key(topic, *probe) && !store.find_by_key(topic, *probe, *retained) &&
                retained->to_cdr_buffer() == first, "malformed key result escaped");
        require(store.upsert(topic, *probe) == second, "replace malformed row");
        Sensor out{};
        require(store.find_by_key_static(topic, b, out) && out.to_cdr_buffer() == second,
                "static read after dynamic repair");
        const auto again = store.find_by_cond(topic, "Sensor", "zone", a.zone);
        require(again.size() == 2U && again.front() && again.back(), "fresh condition results");
        again.front()->clear();
        again.back()->clear();
    }
    require(retained->to_cdr_buffer() == first, "retained row depends on store or later results");
}
} // namespace

int main(int argc, char** argv) try {
    DSS::CTypeRegistry registry;
    require(argc == 2 && registry.load_idl_file(argv[1]), "Sensor IDL");
    for (const auto profile : {Profile::DssLegacy, Profile::Xcdr1Final}) {
        check_sequence(registry, profile);
        check_word_layout(profile);
        check_nested(profile);
    }
    check_output_reuse(registry);
    check_schema_slots();
    check_results(registry);
    std::cout << "PASS decode rollback, retry, aliasing and retained results\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
