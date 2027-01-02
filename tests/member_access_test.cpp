#include "CShmRobustMutex.h"
#include "DssShmDataStore.h"
#include "Reading.hpp"

#include <array>
#include <cerrno>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using Status = DSS::MemberStatus;
using Data = DSS::CDynamicInstance;
using Store = DSS::DssDomainShmStore;
using Bytes = std::vector<std::uint8_t>;
constexpr auto wire = DSS::CdrProfile::Xcdr1Final;
constexpr std::size_t capacity{1024U * 1024U};
constexpr auto topic = "Temperatures";
static_assert(Reading::XCDR1_OPTIONAL && Reading::MEMBER_ID_id == 3U &&
              Reading::MEMBER_ID_value == 7U && Reading::MEMBER_ID_zone == 10U &&
              Reading::MEMBER_ID_state == 11U);

// Independent reference output from the Traditional API, FINAL LE,
// four-octet encapsulation, no end padding. The test links only dss_core.
const Bytes absent{0,1,0,0, 13,0,0,0, 7,0,0,0, 42,0,0,0, 11,0,0,0};
const Bytes present{0,1,0,0, 13,0,0,0, 7,0,4,0, 233,255,255,255, 42,0,0,0, 11,0,0,0};
const Bytes zero{0,1,0,0, 13,0,0,0, 7,0,4,0, 233,255,255,255, 42,0,0,0, 11,0,4,0, 0,0,0,0};

void check(bool ok, const char* label) {
    if (!ok) { throw std::runtime_error{label}; }
}

void check_access(const DSS::CTypeRegistry& types) {
    auto a = Data::create(types, "Reading");
    check(a && a->get_member_id_by_name("value") == 7U &&
          a->get_member_id_by_name("missing") == DSS::invalid_member_id, "lookup by name");
    std::int32_t out{42};
    check(a->get_value(7U, out) == Status::NotPresent && out == 42, "absent value");
    check(a->set_value(1U, out) == Status::UnknownMember, "index is not ID");
    check(a->set_value(7U, 0.5) == Status::TypeMismatch && !a->is_optional_present("value"),
          "failed write marked optional present");
    check(a->set_value(3U, std::int32_t{13}) == Status::Ok && a->set_int64("zone",42) &&
          !a->is_optional_present("id") && !a->is_optional_present("zone"), "ordinary field presence");
    check(a->clear_optional(3U) == Status::TypeMismatch, "clearing a required member");
    check(a->to_cdr_buffer(wire) == absent, "absent wire");
    check(a->set_value(7U,std::int32_t{-23}) == Status::Ok &&
          a->to_cdr_buffer(wire) == present && a->get_as_int64("value") == -23, "present wire");
    check(a->set_int64("state",0) && a->to_cdr_buffer(wire) == zero &&
          a->calculate_cdr_size(wire) == zero.size(), "present zero wire");
    check(a->get_value(11U,out) == Status::Ok && out == 0, "zero read");
    std::uint64_t wrong{101U};
    check(a->get_value(11U,wrong) == Status::TypeMismatch && wrong == 101U, "read type mismatch");
    const auto original = a->to_cdr_buffer();
    check(original != zero && a->from_cdr_buffer(original), "legacy wire");
    Reading object{};
    check(object.from_cdr_buffer(zero) && object.to_cdr_buffer() == zero, "static round trip");
    for (std::size_t n{0U}; n < absent.size(); ++n) {
        check(!a->from_cdr_buffer(absent.data(), n, wire) && a->to_cdr_buffer(wire) == zero,
              "partial input changed dynamic sample");
        check(!object.from_cdr_buffer(absent.data(), n) && object.to_cdr_buffer() == zero,
              "partial input changed static sample");
    }
    auto extra = absent;
    extra.push_back(0U);
    check(!a->from_cdr_buffer(extra, wire) && a->to_cdr_buffer(wire) == zero, "trailing bytes");
    check(a->from_cdr_buffer(absent, wire) && a->get_value(7U,out) == Status::NotPresent &&
          a->get_as_int64("value") == 0 && a->to_cdr_buffer(wire) == absent, "stale optional");
    check(a->from_cdr_buffer(zero,wire) && a->clear_optional(11U) == Status::Ok &&
          a->to_cdr_buffer(wire) == present, "clear present zero");
}

void check_bounds() {
    constexpr std::size_t limit{(std::numeric_limits<std::size_t>::max)()};
    std::size_t cursor{limit - 1U};
    std::uint32_t word{27U};
    check(!DSS::StaticCdr::read_prim(present.data(), present.size(), cursor, word, 0U) &&
          word == 27U && cursor == limit, "alignment wrapped into the header");
    cursor = 0U;
    check(!DSS::StaticCdr::read_prim(present.data(), present.size(), cursor, word, 4U) &&
          word == 27U, "cursor before origin");
    cursor = limit - 3U;
    Reading{}.calculate_cdr_body_size(cursor, 0U);
    check(cursor == limit, "generated size wrapped");
    DSS::CTypeRegistry reg;
    check(reg.load_idl_string("struct Limits { unsigned long long number; string<3> word;"
                              "sequence<octet, 2> bytes; };"), "parse bounds");
    const auto a = Data::create(reg,"Limits");
    check(a && a->set_value(0U, UINT64_MAX) == Status::Ok, "uint64 write");
    std::uint64_t wide{0U};
    check(a->get_value(0U,wide) == Status::Ok && wide == UINT64_MAX, "uint64 precision");
    check(a->set_value(1U,std::string{"abc"}) == Status::Ok &&
          a->set_value(1U,std::string{"abcd"}) == Status::OutOfRange &&
          a->get_as_string("word") == "abc", "string bound");
    check(a->set_value(2U,Bytes{0,255}) == Status::Ok &&
          a->set_value(2U,Bytes{1,2,3}) == Status::OutOfRange &&
          a->get_as_bytes("bytes") == Bytes{0,255}, "octet bound");
}

struct TestDomain {
    const int id{560000000 + static_cast<int>(DSS::CShmRobustMutex::current_pid() % 10000000)};
    ~TestDomain() noexcept {
        static_cast<void>(Store::remove_segment(id, wire));
        static_cast<void>(Store::remove_segment(id));
    }
};

// The child has no registry and uses only the generated C++ type.
void static_peer(int domain) {
    Store db{domain,capacity,wire};
    Reading key{};
    key.id = 13;
    Reading found{};
    check(db.find_by_key_static(topic,key,found) && found.to_cdr_buffer() == present, "child read");
    found.state = 0;
    check(db.upsert_static(topic,found) == zero && db.count(topic) == 1U, "child update");
}

void run_peer(std::string exe, int domain) {
    auto id = std::to_string(domain);
#if defined(_WIN32)
    const auto arg0 = "\"" + exe + "\"";
    const char* args[]{arg0.c_str(),"--static",id.c_str(),nullptr};
    check(_spawnvp(_P_WAIT,exe.c_str(),args) == 0, "child failed");
#else
    std::string flag{"--static"};
    char* args[]{exe.data(),flag.data(),id.data(),nullptr};
    pid_t pid{-1};
    check(posix_spawnp(&pid,exe.c_str(),nullptr,nullptr,args,environ) == 0, "spawn");
    int status{0};
    pid_t result{-1};
    do { result = waitpid(pid,&status,0); } while (result == -1 && errno == EINTR);
    check(result == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, "child failed");
#endif
}

void check_indexed_packet(Store& db) {
    const std::string name{"Packets"};
    const auto zone = IndexedPacket::make_cond_key_zone(3);
    const std::array<Bytes, DSS::MAX_COND_FIELDS> fields{zone, {}, {}, {}};
    for (const auto size : {0U, 65536U}) {
        const IndexedPacket packet{7, 3, Bytes(size, 0x5aU)};
        const auto expected = packet.to_cdr_buffer();
        const auto visit = [&] {
            return db.for_each_by_cond_static<IndexedPacket>(name, IndexedPacket::COND_SLOT_zone,
                zone, [&](const IndexedPacket& row) { check(row.to_cdr_buffer() == expected, "packet bytes"); });
        };
        check(db.upsert_static(name, packet) == expected && visit() == 1U, "valid packet");
        auto trailing = expected;
        trailing.push_back(0U);
        IndexedPacket probe = packet;
        check(db.upsert_raw(name, packet.extract_composite_key_bytes(), fields, 1U, trailing) &&
              !probe.from_cdr_buffer(trailing) && !db.find_by_key_static(name, probe, probe) &&
              probe.to_cdr_buffer() == expected && visit() == 0U, "XCDR1 trailing bytes");
    }
}

void check_union(Store& db, Store& legacy, const DSS::CTypeRegistry& types) {
    using GroupOne::SampleChoice;
    using GroupOne::Kind;
    static_assert(SampleChoice::XCDR1_OPTIONAL && SampleChoice::KEY_COUNT == 0U &&
                  SampleChoice::COND_COUNT == 0U);
    const std::string name{"Choices"};
    auto row = Data::create(types, SampleChoice::dss_type_name());
    check(row && db.register_topic_type(name, SampleChoice::dss_type_name()), "union registration");

    SampleChoice value{};
    value.set_integer(42);
    const Bytes integer{0,1,0,0, 1,0,0,0, 42,0,0,0};
    check(legacy.upsert_static(name, value).empty() && db.upsert_static(name, value) == integer &&
          db.find_by_key(name, *row, *row) && row->to_cdr_buffer(wire) == integer,
          "static union insert and dynamic read");

    Reading nested{};
    check(nested.from_cdr_buffer(present), "union nested fixture");
    value.set_reading(nested);
    const auto frame = value.to_cdr_buffer();
    check(frame.size() == value.calculate_cdr_size() && row->from_cdr_buffer(frame, wire) &&
          row->to_cdr_buffer(wire) == frame && db.upsert(name, *row) == frame && db.count(name) == 1U,
          "dynamic union update");
    SampleChoice copy{};
    check(db.find_by_key_static(name, value, copy) && copy._d == Kind::SECOND &&
          copy.reading.to_cdr_buffer() == present, "static union nested read");

    value._d = Kind::OTHER;
    value.bytes = {1U, 2U, 3U};
    auto other = value.to_cdr_buffer();
    check(!copy.from_cdr_buffer(other.data(), other.size() - 1U) && copy.to_cdr_buffer() == frame,
          "truncated union changed output");
    other.push_back(0U);
    check(!copy.from_cdr_buffer(other) && copy.to_cdr_buffer() == frame, "trailing union bytes");
    other.pop_back();
    check(db.upsert_static(name, value) == other && db.count(name) == 1U &&
          db.find_by_key(name, *row, *row) && row->to_cdr_buffer(wire) == other &&
          copy.from_cdr_buffer(other) && copy._d == Kind::OTHER && copy.bytes == value.bytes,
          "union default branch");
    // The leading :: starts a type, not part of @key or @optional.
    static_assert(GroupTwo::Envelope::KEY_COUNT == 1U && GroupTwo::Envelope::COND_COUNT == 0U);
    GroupTwo::Envelope wrapper{Kind::FIRST, value, 23};
    const auto packet = wrapper.to_cdr_buffer();
    GroupTwo::Envelope decoded{};
    check(decoded.from_cdr_buffer(packet) && decoded.size == wrapper.size, "size member");
    auto wrapped = Data::create(types, GroupTwo::Envelope::dss_type_name());
    check(wrapped && wrapped->from_cdr_buffer(packet, wire) &&
          wrapped->extract_composite_key_bytes() == wrapper.extract_composite_key_bytes() &&
          wrapped->to_cdr_buffer(wire) == packet, "scoped key and optional union");

    check(db.erase_by_key_static(name, copy) && db.count(name) == 0U &&
          !db.find_by_key(name, *row, *row), "union delete");
}

void check_shared(const std::string& exe, const DSS::CTypeRegistry& types) {
    const TestDomain domain{};
    Store dynamic{domain.id,capacity,types,wire};
    Store legacy{domain.id,capacity};
    auto a = Data::create(types,"Reading");
    check(a && a->from_cdr_buffer(present,wire), "initial row");
    check(legacy.domain_shm_name() != dynamic.domain_shm_name() &&
          legacy.upsert_static(topic,Reading{}).empty(), "format mismatch");
    check(dynamic.upsert(topic,*a) == present, "dynamic insert");
    check(dynamic.find_by_cond(topic,"Reading","state",0).empty(), "absent matched zero");
    run_peer(exe,domain.id);
    check(dynamic.find_by_key(topic,*a,*a) && a->to_cdr_buffer(wire) == zero,
          "dynamic read after static upsert");
    check(dynamic.find_by_cond(topic,"Reading","state",0).size() == 1U, "zero lookup");
    check(a->clear_optional(11U) == Status::Ok && dynamic.upsert(topic,*a) == present &&
          dynamic.find_by_cond(topic,"Reading","state",0).empty(), "remove stale index");
    std::size_t visits{0U};
    check(dynamic.for_each_by_cond_static<Reading>(topic, Reading::COND_SLOT_zone,
          Reading::make_cond_key_zone(42), [&](const Reading& row) {
              check(row.to_cdr_buffer() == present, "XCDR1 visitor bytes");
              ++visits;
          }) == 1U && visits == 1U, "XCDR1 static visitor");
    check(dynamic.erase_by_cond(topic,"Reading","zone",42) == 1U &&
          dynamic.count(topic) == 0U, "condition delete");
    check_indexed_packet(dynamic);
    check_union(dynamic, legacy, types);
}
} // namespace

int main(int argc, char** argv) try {
    if (argc == 3 && std::string{argv[1]} == "--static") {
        static_peer(std::stoi(argv[2]));
        return 0;
    }
    check(argc == 2, "missing IDL");
    DSS::CTypeRegistry types;
    check(types.load_idl_file(argv[1]), "load Reading");
    check_access(types);
    check_bounds();
    check_shared(argv[0], types);
    std::cout << "PASS  XTypes reference bytes, member IDs, optional state, union CRUD, rollback, two processes\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
