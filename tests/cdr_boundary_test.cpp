// Fixed XCDR1 little-endian frames exercise both sides of the codec independently.
// No dependency on a second serialization engine in this regression target.
#include "CDynamicInstance.h"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Bytes = std::vector<std::uint8_t>;
using Instance = DSS::CDynamicInstance;
constexpr auto xcdr1 = DSS::CdrProfile::Xcdr1Final;

void require(bool result, const char* message) {
    if (!result) {
        throw std::runtime_error{message};
    }
}

void check_packet(Instance& writer, Instance& reader, const Bytes& expected) {
    require(writer.calculate_cdr_size(xcdr1) == expected.size(), "XCDR1 calculated size");
    require(writer.to_cdr_buffer(xcdr1) == expected, "XCDR1 wire bytes");
    require(reader.from_cdr_buffer(expected, xcdr1), "XCDR1 read");
    require(reader.to_cdr_buffer(xcdr1) == expected, "XCDR1 re-encode");
}

void reject_at(Instance& reader, Bytes input, std::size_t offset, std::uint8_t replacement) {
    const auto before = reader.to_cdr_buffer(xcdr1);
    input.at(offset) = replacement;
    require(!reader.from_cdr_buffer(input, xcdr1), "accepted corrupt XCDR1 packet");
    require(reader.to_cdr_buffer(xcdr1) == before, "failed read changed sample");
}

void check_numeric_limits() {
    DSS::CTypeRegistry registry;
    require(registry.load_idl_string(
        "struct Numeric { double d; float f[2]; char c; char codes[2]; long a[1]; };"),
        "numeric schema");
    const auto writer = Instance::create(registry, "Numeric");
    const auto reader = Instance::create(registry, "Numeric");
    require(writer && reader, "numeric instances");
    require(writer->set("d", 0x1p63), "set signed upper bound");
    require(writer->set("f", {std::numeric_limits<float>::infinity(), -7.5F}), "set float array");
    require(writer->set("c", -1.0), "set signed char");
    require(writer->set("codes", {-128.0, 255.0}), "set char array");
    require(reader->from_cdr_buffer(writer->to_cdr_buffer(xcdr1), xcdr1), "numeric round trip");
    require(reader->get_as_int64("d") == 0, "signed out-of-range read");
    require(reader->get_as_uint64("d") == (std::uint64_t{1U} << 63U), "unsigned high bit");
    require(reader->get_as_int64("f[0]") == 0, "infinity read");
    require(reader->get_as_uint64("f[1]") == 0U, "negative unsigned read");
    require(reader->get_as_int64("f[1]") == -7, "fractional truncation");
    require(reader->get_as_uint64("c") == 255U, "signed char encoding");
    require(reader->get_as_bytes("codes") == Bytes{128U, 255U}, "char array encoding");
    const double invalid = std::numeric_limits<double>::quiet_NaN();
    require(!reader->equals_double_array("a", &invalid, 1U), "NaN compared as integer");
    const auto overflow = (std::numeric_limits<std::size_t>::max() / 4U) + 1U;
    const std::uint8_t zero{0U};
    require(!reader->equals_bool_array("a", &zero, overflow), "array byte count overflow");
    require(!reader->equals_int64_array("a", nullptr, 1U), "null comparison");
    require(!reader->set_bool_array("a", nullptr, 1U), "null bool input");
    require(!reader->set_double_array("a", nullptr, 1U), "null floating input");
    require(!reader->set_double_array("a", &invalid, overflow), "oversize floating input");
    require(Instance::make_cond_search_key_int64_array(registry, *reader->schema, 0, nullptr, 1U).empty(),
            "null search key input");

    // A non-numeric array may internally use byte storage. That does not
    // authorize a conversion from floating point to an octet.
    require(registry.load_idl_string("struct Text { string labels[1]; };"), "string array schema");
    const auto text = Instance::create(registry, "Text");
    require(text && text->get_as_bytes("labels") == Bytes{0U}, "string array storage");
    require(!text->equals_double_array("labels", &invalid, 1U), "NaN compared as octet");
    require(!text->set_double_array("labels", &invalid, 1U), "NaN stored as octet");
    require(!text->set_double("labels[0]", 1.0), "numeric write to string element");
    require(text->get_as_bytes("labels") == Bytes{0U}, "invalid write changed string array");
}

void check_options() {
    DSS::CTypeRegistry registry;
    require(registry.load_idl_string(
        "@final struct T { @optional double number; @optional string text; boolean flag; };"),
        "optional schema");
    const auto writer = Instance::create(registry, "T");
    const auto reader = Instance::create(registry, "T");
    require(writer && reader, "create T");

    // The double starts immediately after its parameter header. Its local
    // origin is byte 8, whereas the enclosing CDR body starts at byte 4.
    const Bytes absent{0,1,0,0, 0,0,0,0, 1,0,0,0, 0};
    const Bytes present{0,1,0,0, 0,0,8,0, 0,0,0,0,0,0,0xf0,0x3f,
                        1,0,7,0, 3,0,0,0,'x','y',0, 1};
    check_packet(*writer, *reader, absent);
    require(writer->set("number", 1.0), "set number");
    require(writer->set("text", std::string{"xy"}), "set text");
    require(writer->set("flag", true), "set flag");
    check_packet(*writer, *reader, present);
    require(reader->is_optional_present("number"), "present member");
    require(reader->from_cdr_buffer(absent, xcdr1), "overwrite with absence");
    require(!reader->is_optional_present("number") && !reader->is_optional_present("text"),
            "stale optional presence");
    for (std::size_t n{0U}; n < present.size(); ++n) {
        require(!reader->from_cdr_buffer(present.data(), n, xcdr1), "accepted truncation");
        require(reader->to_cdr_buffer(xcdr1) == absent, "truncation changed old sample");
    }
    reject_at(*reader, present, 3U, 1U);    // unsupported encapsulation options
    reject_at(*reader, present, 4U, 1U);    // wrong member ID
    reject_at(*reader, present, 6U, 7U);    // double underflow
    reject_at(*reader, present, 6U, 9U);    // unconsumed member tail
    reject_at(*reader, present, 18U, 6U);   // string outside its parameter
    reject_at(*reader, present, 18U, 8U);
    reject_at(*reader, present, 20U, 0U);   // string length excludes terminator
    reject_at(*reader, present, 24U, 0U);   // embedded NUL
    reject_at(*reader, present, 26U, 7U);   // missing NUL
    reject_at(*reader, present, 27U, 2U);   // noncanonical boolean
    auto trailing = present;
    trailing.push_back(0U);
    require(!reader->from_cdr_buffer(trailing, xcdr1), "accepted trailing byte");

    // The length counts the string's uint32 length prefix and NUL. At 65536
    // bytes the header must use the extended encoding even for a small ID.
    require(writer->set("text", std::string(65530U, 'z')), "maximum short length");
    const auto short_form = writer->to_cdr_buffer(xcdr1);
    require(short_form.at(16U) == 1U && short_form.at(17U) == 0U &&
            short_form.at(18U) == 0xffU && short_form.at(19U) == 0xffU, "short PID limit");
    require(writer->set("text", std::string(65531U, 'z')), "first extended length");
    Bytes large{0,1,0,0, 0,0,8,0, 0,0,0,0,0,0,0xf0,0x3f,
                1,0x7f,8,0, 1,0,0,0, 0,0,1,0, 0xfc,0xff,0,0};
    large.insert(large.end(), 65531U, 'z');
    large.push_back(0U);
    large.push_back(1U);
    check_packet(*writer, *reader, large);
    reject_at(*reader, large, 18U, 7U);
    reject_at(*reader, large, 20U, 3U);
    reject_at(*reader, large, 23U, 0x10U);
    reject_at(*reader, large, 27U, 0xffU);
}

void check_extended_id() {
    DSS::CTypeRegistry registry;
    require(registry.create_struct("Q"), "create Q");
    DSS::MemberDescriptor field;
    field.name = "num";
    field.kind = DSS::FieldKind::INT32;
    field.is_optional = true;
    field.member_id = 0x12345U;
    require(registry.add_member("Q", field), "extended member ID");
    const auto writer = Instance::create(registry, "Q");
    const auto reader = Instance::create(registry, "Q");
    require(writer && reader, "create Q instances");
    check_packet(*writer, *reader, {0,1,0,0, 1,0x7f,8,0, 0x45,0x23,1,0, 0,0,0,0});
    require(writer->set("num", std::int32_t{17}), "set extended member");
    check_packet(*writer, *reader, {0,1,0,0, 1,0x7f,8,0, 0x45,0x23,1,0, 4,0,0,0, 17,0,0,0});
}

void check_nested() {
    DSS::CTypeRegistry registry;
    require(registry.load_idl_string(
        "@final struct Child { @optional double number; };"
        "@final struct Parent { octet lead; Child child; boolean flags[3]; sequence<Child> many; };"),
        "nested schema");
    const auto writer = Instance::create(registry, "Parent");
    const auto reader = Instance::create(registry, "Parent");
    require(writer && reader, "create nested instances");
    require(writer->set("lead", std::uint8_t{21U}), "lead");
    require(writer->set("child.number", 1.0), "nested member");
    require(writer->set("flags", Bytes{1U,0U,1U}), "boolean array");
    require(writer->set("many[0].number", 2.0), "nested sequence member");
    const Bytes packet{0,1,0,0, 21,0,0,0, 0,0,8,0, 0,0,0,0,0,0,0xf0,0x3f,
                       1,0,1,0, 1,0,0,0, 0,0,8,0, 0,0,0,0,0,0,0,0x40};
    check_packet(*writer, *reader, packet);
    reject_at(*reader, packet, 22U, 2U);
    auto broken = packet;
    broken.at(4U) = 42U;
    broken.at(19U) = 0x40U;
    broken.pop_back();
    require(!reader->from_cdr_buffer(broken, xcdr1), "truncated nested sequence");
    require(reader->to_cdr_buffer(xcdr1) == packet, "failed read leaked nested edits");

    Bytes legacy{0,1,0,0, 21,1,0,0, 0,0,0,0, 0,0,0,0,0,0,0xf0,0x3f,
                 1,0,1,0, 1,0,0,0, 1,0,0,0, 0,0,0,0, 0,0,0,0,0,0,0,0x40};
    require(writer->to_cdr_buffer() == legacy, "legacy writer changed");
    require(reader->from_cdr_buffer(legacy), "legacy reader");
    legacy.at(5U) = 2U;
    require(!reader->from_cdr_buffer(legacy), "legacy optional flag");
    require(reader->to_cdr_buffer(xcdr1) == packet, "legacy read changed nested values");
}
} // namespace

int main() try {
    check_numeric_limits();
    check_options();
    check_extended_id();
    check_nested();
    std::cout << "PASS CDR optional headers, lengths, scalar checks and nested rollback\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
