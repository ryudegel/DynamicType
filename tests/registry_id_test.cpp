#include "CTypeRegistry.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Registry = DSS::CTypeRegistry;

void require(const bool ok, const char* const what) {
    if (!ok) { throw std::runtime_error{what}; }
}

struct Scratch final {
    const fs::path root{"registry_ids_" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count())};
    Scratch() { require(fs::create_directory(root), "create scratch"); }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    ~Scratch() noexcept {
        std::error_code ec;
        static_cast<void>(fs::remove_all(root, ec));
    }
};

void check_derived(const Registry& reg) {
    const auto* const t = reg.get_type("Child");
    require((t != nullptr) && (t->members.size() == 5U), "inheritance");
    const std::array<std::uint32_t, 5U> ids{8U, 9U, 10U, 2U, 3U};
    for (std::size_t i{0U}; i < ids.size(); ++i) {
        const auto& m = t->members.at(i);
        require((m.member_id == ids[i]) && (t->resolved_members.at(i).member_id == ids[i]),
                "member and resolved ID");
        require((t->get_member_id(m.name) == ids[i]) &&
                (t->find_member_index_by_id(ids[i]) == static_cast<int>(i)), "ID lookup");
    }
    require((t->get_member_id("unknown") == DSS::invalid_member_id) &&
            (t->find_member_index_by_id(DSS::invalid_member_id) < 0) &&
            (t->find_member_index_by_id(1U) < 0), "ID miss");
    require((t->key_member_indices == std::vector<std::size_t>{0U}) &&
            (t->get_cond_slot("zone") == 0), "index metadata");
}

void test_enum_limits() {
    Registry registry;
    require(registry.load_idl_string(
        "enum Limits { Last = 2147483647, Reset = -2147483648, Next, End = 0x7fffffff };"),
        "valid enum limits");
    const auto* const limits = registry.get_type("Limits");
    require((limits != nullptr) && (limits->enumerators.size() == 4U) &&
            (limits->enumerators.at(2U).value == (std::numeric_limits<std::int32_t>::lowest() + 1)) &&
            (limits->enumerators.at(3U).value == std::numeric_limits<std::int32_t>::max()),
            "enum reset and maximum");
    require(registry.load_idl_string(
        "module Ref { const long Base = 010; }; "
        "enum Values { First = (Ref::Base), Second = (- 1), Third, Fourth = + 2 };"),
        "enum constants and signed literals");
    const auto* const values = registry.get_type("Values");
    require((values != nullptr) && (values->enumerators.size() == 4U) &&
            (values->enumerators.at(0U).value == 8) && (values->enumerators.at(1U).value == -1) &&
            (values->enumerators.at(2U).value == 0) && (values->enumerators.at(3U).value == 2),
            "enum explicit and implicit values");
    for (const auto* source : {
            "enum Bad { A = 2147483647, B };", "enum Bad { A = 2147483648 };",
            "enum Bad { A = -2147483649 };", "enum Bad { A = 1oops };",
            "enum Bad { A = 1 2 };", "enum Bad { A = };", "enum Bad { A = Missing };",
            "const long Invalid = 3bad; enum Bad { A = Invalid };"}) {
        require(!registry.load_idl_string(source), "invalid enum value");
        require((registry.get_type("Bad") == nullptr) && (registry.get_type("Limits") == limits),
                "failed enum changed registry");
    }
    require(!registry.load_xml_string(R"(
        <types><enum name="Bad"><enumerator name="A" value="2147483647"/>
        <enumerator name="B"/></enum></types>)"), "XML implicit enum overflow");
    require(!registry.load_xml_string(R"(
        <types><enum name="Bad"><enumerator name="A" value=""/></enum></types>)"),
        "XML empty explicit enum value");
    require(!registry.load_xml_string(R"(
        <types><enum name="Bad"><enumerator name="A" value="0xAxyz"/></enum></types>)"),
        "XML trailing characters in enum value");
    require(registry.load_xml_string(R"(
        <types><enum name="Good"><enumerator name="A" value="2147483647"/>
        <enumerator name="B" value="-1"/></enum></types>)"), "XML enum reset");
}

void test_sources(Registry& reg) {
    require(reg.load_idl_string(R"(
        @autoid(SEQUENTIAL) struct Base { @id(8) @key long site; long n; };
        struct Child : Base { @cond long zone; @id(value=0x02) short value; long tail; };
    )"), "IDL IDs");
    check_derived(reg);
    Registry xml;
    require(xml.load_xml_string(R"(
      <types><struct name="Base">
        <member name="site" type="long" key="true" id="8"/>
        <member name="n" type="long"/>
      </struct><struct name="Child" baseType="Base">
        <member name="zone" type="long"><annotate name="cond"/></member>
        <member name="value" type="short"><annotate name="id" value="2"/></member>
        <member name="tail" type="long"/>
      </struct></types>)"), "XML IDs");
    check_derived(xml);
    require(xml.compute_type_hash("Child") == reg.compute_type_hash("Child"), "IDL/XML hash");

    Registry simple;
    require(simple.load_idl_string("struct S { @key long i; @cond string<8> s; };"), "implicit IDs");
    constexpr std::uint64_t previous{2741010901592466428ULL}; // a576117, sequential S
    require(simple.compute_type_hash("S") == previous, "legacy hash");
    require(simple.load_idl_string("struct S { @id(0) @key long i; @id(1) @cond string<8> s; };"),
            "explicit IDs");
    require(simple.compute_type_hash("S") == previous, "equivalent IDs");
    require(simple.load_idl_string("struct S { @id(0) @key long i; @id(7) @cond string<8> s; };"),
            "changed ID");
    require(simple.compute_type_hash("S") != previous, "hash ID distinction");
}

void test_failures(Registry& reg) {
    const auto* const before = reg.get_type("Child");
    const auto hash = reg.compute_type_hash("Child");
    for (const auto* source : {
            "struct Child { @id(2) long a; @id(2) long b; };",
            "struct Child { long x; @id(0) long y; };",
            "struct Child : Base { @id(8) long collides; };",
            "struct Child { @id(0x0fffbfff) long a; long b; };",
            "struct Child { @id(0x0fffc000) long reserved; };",
            "struct Child { @id(268435456) long x; };",
            "struct Child { @id(-1) long x; };",
            "struct Child { @id(4294967295) long x; };",
            "struct Child { @id() long x; };",
            "struct Child { @id(1) @id(2) long x; };",
            "struct Child { @id(12junk) long x; };",
            "struct Child { @optional @key long x; };",
            "struct Child { @hashid(\"slot\") long x; };",
            "@autoid(HASH) struct Child { long x; };",
            "struct Transient { long ok; }; struct Bad { @id(abc) long x; };"}) {
        require(!reg.load_idl_string(source), source);
        require((reg.get_type("Child") == before) && (reg.compute_type_hash("Child") == hash) &&
                (reg.get_type("Transient") == nullptr), "failed IDL changed registry");
    }
    for (const auto* attributes : {"id=''", "id=9", "id='-1'", "id='1' id='2'", "id='2147483648'",
                                   "hashid='test'", "key='true' optional='true'"}) {
        const std::string xml = std::string{"<types><struct name='Child'><member name='a' type='long' "}
            + attributes + "/></struct></types>";
        require(!reg.load_xml_string(xml), "bad XML member");
        require((reg.get_type("Child") == before) && (reg.compute_type_hash("Child") == hash),
                "failed XML changed registry");
    }
    require(!reg.load_xml_string("<types><module name='M' autoid='HASH'/></types>"),
            "unsupported module ID policy");
    require(reg.load_idl_string("struct Edge { @id(0x0fffbfff) long x; };"), "ID upper bound");
}

void test_runtime(Registry& reg) {
    DSS::MemberDescriptor field;
    field.name = "extra";
    field.kind = DSS::FieldKind::INT32;
    field.member_id = 2U;
    require(!reg.add_member("Base", field), "reject descendant collision");
    check_derived(reg);
    require(reg.create_struct("Edited"), "runtime type");
    require(reg.add_member("Edited", field), "runtime ID");
    require(reg.add_member("Edited", "next", DSS::FieldKind::INT16), "runtime sequential ID");
    require(!reg.update_member("Edited", "next", field), "reject duplicate name");
    field.name = "next";
    require(!reg.update_member("Edited", "next", field), "reject duplicate ID");
    require(reg.get_type("Edited")->get_member_id("next") == 3U, "rollback ID");
    require(reg.set_member_key("Edited", "extra", true), "set key");
    require(!reg.set_member_optional("Edited", "extra", true), "reject optional key");
    field.name = "extra";
    field.member_id = 41U;
    require(reg.update_member("Edited", "extra", field), "change first ID");
    require(reg.get_type("Edited")->get_member_id("next") == 42U, "recompute implicit ID");
}

void test_scoped_includes() {
    const Scratch scratch;
    const auto a = scratch.root / "left";
    const auto b = scratch.root / "right";
    require(fs::create_directory(a) && fs::create_directory(b), "include subdirectories");
    {
        std::ofstream{a / "types.idl"} << "module Left { enum State { IDLE = 2, READY = 42 }; };";
        std::ofstream{b / "types.idl"} << "module Right { enum State { IDLE = 5, READY = 7 }; };";
        std::ofstream{a / "entry.idl"} <<
            "#include \"types.idl\"\n"
            "#include \"../right/types.idl\"\n"
            "module Left { union Choice switch(State) { case IDLE: long a; case READY: long b; }; };";
    }

    Registry reg{scratch.root};
    require(reg.load_idl_file(fs::absolute(a / "entry.idl")), "load relative includes");
    const auto* const choice = reg.get_type("Left::Choice");
    require(reg.all_types().count("Left::State") && reg.all_types().count("Right::State") &&
            choice && choice->members.size() == 2U &&
            choice->members.at(0U).case_discriminators == std::vector<std::int32_t>{2} &&
            choice->members.at(1U).case_discriminators == std::vector<std::int32_t>{42},
            "same basename or scoped label was shadowed");
    require(!reg.load_idl_file(fs::absolute(scratch.root / "missing" / "types.idl")),
            "missing absolute path replaced by basename");

    const auto file = scratch.root / "cache.bin";
    Registry loaded;
    std::size_t count{0U};
    require(reg.save_binary_cache(file, 3U, 2027U) && loaded.load_binary_cache(file, count, 2027U, 3U) &&
            loaded.resolve_enum_or_int("READY", "Left::Choice") == 42 &&
            loaded.resolve_enum_or_int("READY", "Right") == 7 &&
            loaded.resolve_enum_or_int("Right::READY", "Left") == 7,
            "cached scoped enumerators");
}

void test_file_retry() {
    const Scratch scratch;
    const auto path = scratch.root / "source.idl";
    Registry r{scratch.root};
    {
        std::ofstream out{path};
        out << "struct Retry { @id(1) long i; @id(1) long j; };";
    }
    require(!r.load_file(path) && (r.get_type("Retry") == nullptr), "file rollback");
    {
        std::ofstream out{path};
        out << "struct Retry { @id(1) long i; @id(8) long j; };";
    }
    require(r.load_file(path) && r.get_type("Retry") &&
            (r.get_type("Retry")->get_member_id("j") == 8U), "retry after invalid file");
}

void test_cache(Registry& reg) {
    const Scratch scratch;
    const auto file = scratch.root / "schema.bin";
    require(reg.save_binary_cache(file, 1U, 2027U), "save cache");
    Registry loaded;
    std::size_t count{0U};
    require(loaded.load_binary_cache(file, count, 2027U, 1U) && (count == 1U), "cache restore");
    check_derived(loaded);
    require(loaded.compute_type_hash("Child") == reg.compute_type_hash("Child"), "cache hash");
    require(loaded.remove_member("Edited", "extra") &&
            (loaded.get_type("Edited")->get_member_id("next") == 0U), "cache assignment mode");
    const auto* const existing = loaded.get_type("Child");
    count = 22U;
    std::fstream cache{file, std::ios::in | std::ios::out | std::ios::binary};
    constexpr std::uint32_t old_magic{0x44535331U};
    std::array<char, sizeof(old_magic)> magic{};
    static_cast<void>(std::memcpy(magic.data(), &old_magic, magic.size()));
    cache.write(magic.data(), static_cast<std::streamsize>(magic.size()));
    cache.close();
    require(!cache.fail() && !loaded.load_binary_cache(file, count, 2027U, 1U) && (count == 22U),
            "reject DSS1 cache");
    require(loaded.freeze_type("Child") && loaded.is_type_frozen("Base"), "freeze inherited ID");
    require(!loaded.remove_member("Base", "n"), "frozen edit");
    require(!loaded.load_idl_string("struct Child { @id(123) long other; };"), "frozen parse");
    require(loaded.load_idl_string("struct Added { @id(6) long n; };"), "append after freeze");
    require(loaded.get_type("Child") == existing, "frozen pointer changed");
    check_derived(loaded);
}
} // namespace

int main() {
    Registry registry;
    test_enum_limits();
    test_sources(registry);
    test_failures(registry);
    test_runtime(registry);
    test_scoped_includes();
    test_file_retry();
    test_cache(registry);
    std::cout << "PASS member IDs, inheritance, validation, hash, cache and freeze\n";
    return 0;
}
