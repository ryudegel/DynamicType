#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include "CTypeRegistry.h"
#include "CDynamicInstance.h"
#include "DssShmDataStore.h"
#include "DssUdpIpcAndAgent.h"
#include "CShmRobustMutex.h"
#include "CShmEventBus.h"
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <array>
#include <cassert>
#include <iostream>

#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

enum class TestStateEnum : int32_t {
    INACTIVE = 0,
    ACTIVE = 1,
    COMPLETED = 2
};

int main(int argc, char* argv[]) {
    std::cout << "====================================================================\n";
    std::cout << " [1] Testing Delayed Constant & Parenthesized Array Dimensions in XML\n";
    std::cout << "====================================================================\n";
    DSS::CTypeRegistry reg;

    // Load ObjectiveExecutionStatusReportType BEFORE NumericGUID and BEFORE constants!
    reg.load_xml_string(R"xml(
<types>
  <module name="UMAA">
    <module name="MM">
      <module name="ObjectiveExecutorControl">
        <enum name="StateEnumType">
          <enumerator name="INACTIVE" value="(0)"/>
          <enumerator name="ACTIVE" value="(1)"/>
          <enumerator name="COMPLETED" value="(2)"/>
        </enum>
        <struct name="WaypointNode">
          <member name="latitude" type="double"/>
          <member name="longitude" type="double"/>
        </struct>
        <struct name="ObjectiveExecutionStatusReportType">
          <member name="timeStamp" type="nonBasic" nonBasicTypeName="UMAA::Common::Measurement::DateTime"/>
          <member name="source" type="nonBasic" nonBasicTypeName="UMAA::Common::IdentifierType" key="true"/>
          <member name="missionID" type="nonBasic" nonBasicTypeName="UMAA::Common::Measurement::NumericGUID" key="true"/>
          <member name="specializationID" type="nonBasic" nonBasicTypeName="UMAA::Common::Measurement::NumericGUID" key="true"/>
          <member name="taskID" type="nonBasic" nonBasicTypeName="UMAA::Common::Measurement::NumericGUID" key="true"/>
          <member name="state" type="nonBasic" nonBasicTypeName="UMAA::MM::ObjectiveExecutorControl::StateEnumType">
            <annotate name="cond"/>
          </member>
          <member name="objectiveDetailedStatus" type="string" stringMaxLength="(4096)"/>
          <member name="warnings" type="string" stringMaxLength="(4096)"/>
          <member name="childObjectiveIDs" type="nonBasic" nonBasicTypeName="UMAA::Common::Measurement::NumericGUID" sequenceMaxLength="(256)"/>
          <member name="route" type="nonBasic" nonBasicTypeName="UMAA::MM::ObjectiveExecutorControl::WaypointNode" sequenceMaxLength="(16)"/>
        </struct>
      </module>
    </module>
  </module>
</types>
)xml");

    // Now load Common types with parenthesized constant reference: arrayDimensions="(UMAA::Common::Measurement::GUID_SIZE)"
    reg.load_xml_string(R"xml(
<types>
  <module name="UMAA">
    <module name="Common">
      <module name="Measurement">
        <const name="GUID_SIZE" type="int32" value="(16)"/>
        <typedef name="NumericGUID" type="byte" arrayDimensions="(UMAA::Common::Measurement::GUID_SIZE)"/>
        <struct name="DateTime">
          <member name="seconds" type="int64"/>
          <member name="nanoseconds" type="uint32"/>
        </struct>
      </module>
      <struct name="IdentifierType">
        <member name="id" type="nonBasic" nonBasicTypeName="UMAA::Common::Measurement::NumericGUID" key="true"/>
        <member name="parentID" type="nonBasic" nonBasicTypeName="UMAA::Common::Measurement::NumericGUID" key="true"/>
      </struct>
    </module>
  </module>
</types>
)xml");

    // =========================================================================
    // [1.5] Testing Trailing Comment Annotations in IDL (e.g., long aaa; //@key)
    // =========================================================================
    std::cout << "\n [1.5] Testing Trailing Comment Annotations in IDL (struct TRACK):\n";
    reg.load_idl_string(R"idl(
struct TRACK {
long aaa; //@key
long bbb; //@key 
long ccc; //@key
}
)idl");
    auto track_inst = DSS::CDynamicInstance::create(reg, "TRACK");
    assert(track_inst != nullptr);
    assert(track_inst->schema->members.size() == 3);
    assert(track_inst->schema->key_member_indices.size() == 3);
    assert(track_inst->schema->members[0].name == "aaa" && track_inst->schema->members[0].is_key);
    assert(track_inst->schema->members[1].name == "bbb" && track_inst->schema->members[1].is_key);
    assert(track_inst->schema->members[2].name == "ccc" && track_inst->schema->members[2].is_key);
    track_inst->print_field_names();
    std::cout << " * [PASS] Trailing //@key on all 3 members (aaa, bbb, ccc) parsed 100% accurately!\n";

    const std::string topic = "UMAA::MM::ObjectiveExecutorControl::ObjectiveExecutionStatusReportType";
    if (argc > 1 && std::string(argv[1]) == "--verify-python") {
        std::cout << "\n====================================================================\n";
        std::cout << " [C++ Reader Process] Verifying Shared Memory Modified by Python\n";
        std::cout << "====================================================================\n";
        DSS::DssDomainShmStore shm_store(0, 10 * 1024 * 1024, reg);
        assert(shm_store.count(topic) == 2);

        auto key_probe = DSS::CDynamicInstance::create(reg, topic);
        for (size_t j = 0; j < 16; ++j) {
            (*key_probe)["missionID"][j] = static_cast<uint8_t>(0xA0 + j);
        }
        uint8_t src_arr[] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 };
        std::array<uint8_t, 16> parent_guid = { 0x99, 0x88, 0x77, 0x66 };
        (*key_probe)["source.id"] = src_arr;
        key_probe->set("source.parentID", parent_guid);
        (*key_probe)["specializationID"] = { 0x10, 0x20, 0x30, 0x40 };
        (*key_probe)["taskID"] = "{0x55, 0x66, 0x77}";

        auto updated_rec = shm_store.find_by_key(topic, *key_probe);
        assert(updated_rec != nullptr);
        assert((*updated_rec)["warnings"] == "UPDATED_BY_PYTHON_CLIENT");
        assert((*updated_rec)["childObjectiveIDs"].size() == 4);
        assert((*updated_rec)["childObjectiveIDs"][3][0] == 0xEE);
        std::cout << " * [C++ PASS] Verified Record #1 updated by Python ('UPDATED_BY_PYTHON_CLIENT', 4 childObjectiveIDs)!\n";

        auto completed_list = shm_store.find_by_cond(topic, topic, "state", "COMPLETED");
        assert(completed_list.size() == 1);
        assert((*completed_list[0])["objectiveDetailedStatus"] == "CREATED_IN_PYTHON");
        assert((*completed_list[0])["childObjectiveIDs"].size() == 2);
        assert((*completed_list[0])["route"].size() == 2);
        assert((*completed_list[0])["route"][1]["latitude"] == 38.0);
        std::cout << " * [C++ PASS] Verified Record #2 inserted by Python (@cond 'state' == 'COMPLETED')!\n";

        DSS::DssDomainShmStore::remove_segment(0);
        std::cout << "\n[CROSS-LANGUAGE C++ <-> PYTHON SHARED MEMORY VERIFICATION PASSED 100%!]\n";
        return 0;
    }
    auto inst1 = DSS::CDynamicInstance::create(reg, topic);
    auto inst2 = DSS::CDynamicInstance::create(reg, topic);
    assert(inst1 && inst2);

    std::cout << "\n [2] Testing All Array Input Styles & Enum Input Styles:\n";
    uint8_t a[] = { 0x11, 0x22, 0x33, 0x44, 0x55 };
    assert(inst1->set("missionID", a));
    assert((*inst1)["missionID"] == a);
    std::cout << " * [PASS] Style A: uint8_t a[] = {...}; inst->set(\"missionID\", a);\n";

    uint8_t b[] = { 0xAA, 0xBB, 0xCC, 0xDD };
    (*inst1)["missionID"] = b;
    assert((*inst1)["missionID"] == b);
    std::cout << " * [PASS] Style B: uint8_t b[] = {...}; (*inst)[\"missionID\"] = b;\n";

    uint8_t src_arr[] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 };
    (*inst1)["source.id"] = src_arr;
    assert((*inst1)["source.id"] == src_arr);
    std::cout << " * [PASS] Style C: (*inst)[\"source.id\"] = src_arr; (Nested struct byte array)\n";

    (*inst1)["specializationID"] = { 0x10, 0x20, 0x30, 0x40 };
    assert((*inst1)["specializationID"][0] == 0x10);
    assert((*inst1)["specializationID"][3] == 0x40);
    std::cout << " * [PASS] Style D: (*inst)[\"specializationID\"] = { 0x10, 0x20, 0x30, 0x40 };\n";

    (*inst1)["taskID"] = "{0x55, 0x66, 0x77}";
    assert((*inst1)["taskID"][0] == 0x55);
    assert((*inst1)["taskID"][2] == 0x77);
    std::cout << " * [PASS] Style E: (*inst)[\"taskID\"] = \"{0x55, 0x66, 0x77}\";\n";

    std::array<uint8_t, 16> parent_guid = { 0x99, 0x88, 0x77, 0x66 };
    assert(inst1->set("source.parentID", parent_guid));
    assert((*inst1)["source.parentID"][0] == 0x99);
    std::cout << " * [PASS] Style F: inst->set(\"source.parentID\", std::array<uint8_t, 16>{...});\n";

    // Enum tests: string, scoped string, integer, and C++ enum class
    (*inst1)["state"] = TestStateEnum::COMPLETED;
    assert((*inst1)["state"] == 2);
    assert((*inst1)["state"] == "COMPLETED");
    (*inst1)["state"] = "StateEnumType::ACTIVE";
    assert((*inst1)["state"] == 1);
    assert((*inst1)["state"] == "ACTIVE");
    std::cout << " * [PASS] Enum Styles: C++ enum class, scoped string, plain string, and == comparison OK!\n";

    // =========================================================================
    // [3] Testing FOR-LOOP Input & Output Patterns
    // =========================================================================
    std::cout << "\n [3] Testing FOR-LOOP Input & Output Patterns:\n";

    for (size_t j = 0; j < (*inst1)["missionID"].size(); ++j) {
        (*inst1)["missionID"][j] = static_cast<uint8_t>(0xA0 + j);
    }
    for (size_t j = 0; j < 16; ++j) {
        uint8_t read_b = (*inst1)["missionID"][j];
        assert(read_b == static_cast<uint8_t>(0xA0 + j));
    }
    std::cout << " * [PASS] Loop 1: 1D byte-by-byte for-loop on fixed NumericGUID: (*inst)[\"missionID\"][j] = val;\n";

    (*inst1)["childObjectiveIDs"].clear();
    for (size_t i = 0; i < 4; ++i) {
        uint8_t child_guid[16] = {
            static_cast<uint8_t>(i + 1),
            static_cast<uint8_t>((i + 1) * 0x11),
            0xCA, 0xFE
        };
        (*inst1)["childObjectiveIDs"][i] = child_guid;
    }
    assert((*inst1)["childObjectiveIDs"].size() == 4);
    std::cout << " * [PASS] Loop 2: 1D GUID-by-GUID for-loop on sequence<NumericGUID>: (*inst)[\"childObjectiveIDs\"][i] = guid_arr;\n";

    (*inst1)["childObjectiveIDs"].clear();
    const size_t num_children = 3;
    for (size_t i = 0; i < num_children; ++i) {
        for (size_t j = 0; j < 16; ++j) {
            (*inst1)["childObjectiveIDs"][i][j] = static_cast<uint8_t>((i + 1) * 0x10 + j);
        }
    }
    assert((*inst1)["childObjectiveIDs"].size() == num_children);
    std::cout << " * [PASS] Loop 3: 2D nested for-loop on sequence<NumericGUID>: (*inst)[\"childObjectiveIDs\"][i][j] = byte_val;\n";

    for (size_t i = 0; i < num_children; ++i) {
        uint8_t g[16] = { static_cast<uint8_t>(0xD0 + i), 0x01, 0x02, 0x03 };
        inst1->set("childObjectiveIDs[" + std::to_string(i) + "]", g);
        assert((*inst1)["childObjectiveIDs"][i] == g);
    }
    std::cout << " * [PASS] Loop 4: String-path for-loop: inst->set(\"childObjectiveIDs[\" + std::to_string(i) + \"]\", g);\n";

    (*inst1)["route"].clear();
    for (size_t i = 0; i < 3; ++i) {
        (*inst1)["route"][i]["latitude"]  = 35.5 + static_cast<double>(i);
        (*inst1)["route"][i]["longitude"] = 129.5 + static_cast<double>(i);
    }
    assert((*inst1)["route"].size() == 3);
    std::cout << " * [PASS] Loop 5: Struct sequence for-loop: (*inst)[\"route\"][i][\"latitude\"] = ...;\n";

    // Populate remaining fields
    (*inst1)["timeStamp.seconds"] = 1700009999;
    (*inst1)["timeStamp.nanoseconds"] = 123456;
    (*inst1)["state"] = "ACTIVE";
    (*inst1)["objectiveDetailedStatus"] = "MISSION_IN_PROGRESS";
    (*inst1)["warnings"] = "LOW_BATTERY_WARNING";

    // =========================================================================
    // [4] Testing Policy A (Strict Upper Bound Enforcement & Rejection)
    // =========================================================================
    std::cout << "\n [4] Testing Policy A (Strict Upper Bound Enforcement & Rejection):\n";
    // (4-1) String exceeding stringMaxLength (4096) must be rejected and preserve previous value
    std::string oversized_str(5000, 'X');
    assert(inst1->set("warnings", oversized_str) == false);
    assert((*inst1)["warnings"] == "LOW_BATTERY_WARNING");
    std::cout << " * [PASS] Policy A-1: String exceeding stringMaxLength(4096) rejected & previous value preserved!\n";

    // (4-2) Fixed array (NumericGUID 16B) exceeding 16 bytes must be rejected
    uint8_t oversized_guid[20] = { 0xFF };
    assert(inst1->set("missionID", oversized_guid) == false);
    assert((*inst1)["missionID"][0] == 0xA0);
    std::cout << " * [PASS] Policy A-2: Array(20B) exceeding fixed NumericGUID(16B) rejected!\n";

    // (4-3) Sequence element (childObjectiveIDs[0]) exceeding 16 bytes must be rejected
    assert(inst1->set("childObjectiveIDs[0]", oversized_guid) == false);
    assert((*inst1)["childObjectiveIDs"][0][0] == 0xD0);
    std::cout << " * [PASS] Policy A-3: Sequence element exceeding 16B rejected!\n";

    // (4-4) Sequence index exceeding sequenceMaxLength (childObjectiveIDs max=256, route max=16) must be rejected
    assert(inst1->set("childObjectiveIDs[256]", a) == false);
    assert((*inst1)["childObjectiveIDs"].size() == num_children);
    assert(inst1->set("route[16].latitude", 40.0) == false);
    assert((*inst1)["route"].size() == 3);
    std::cout << " * [PASS] Policy A-4: Sequence index >= sequenceMaxLength rejected without growing sequence!\n";

    // (4-5) Non-existent field & out-of-bounds array index
    (*inst1)["nonExistentField"] = 999;
    (*inst1)["taskID[99]"] = 0x11;
    int dummy_val = (*inst1)["nonExistentField"];
    assert(dummy_val == 0);

    size_t cdr_size = 0;
    std::vector<uint8_t> cdr_buf = inst1->to_cdr_buffer(cdr_size);
    std::cout << "\n [5] Testing OMG CDR Serialization & Deserialization Symmetry (with Sequence Data):\n";
    std::cout << " * inst1->calculate_cdr_size() = " << inst1->calculate_cdr_size() << " bytes\n";
    std::cout << " * to_cdr_buffer() actual size = " << cdr_size << " bytes\n";
    assert(inst1->calculate_cdr_size() == cdr_size);

    bool deser_ok = inst2->from_cdr_buffer(cdr_buf);
    assert(deser_ok);
    std::cout << " * inst2->calculate_cdr_size() = " << inst2->calculate_cdr_size() << " bytes\n";
    assert(inst2->calculate_cdr_size() == cdr_size);

    assert((*inst2)["childObjectiveIDs"].size() == num_children);
    for (size_t i = 0; i < (*inst2)["childObjectiveIDs"].size(); ++i) {
        assert((*inst2)["childObjectiveIDs"][i] == (*inst1)["childObjectiveIDs"][i]);
    }
    assert((*inst2)["route"].size() == 3);
    for (size_t i = 0; i < (*inst2)["route"].size(); ++i) {
        assert((*inst2)["route"][i]["latitude"] == (*inst1)["route"][i]["latitude"]);
        assert((*inst2)["route"][i]["longitude"] == (*inst1)["route"][i]["longitude"]);
    }

    inst2->print_all_values();

    std::cout << "\n [6] Testing Shared Memory (domain_0_sm) + @key / @cond Lookup:\n";
    DSS::DssDomainShmStore::remove_segment(0);

    DSS::DssDomainShmStore shm_store(0, 10 * 1024 * 1024, reg);
    shm_store.upsert(topic, *inst1);

    auto key_probe = DSS::CDynamicInstance::create(reg, topic);
    for (size_t j = 0; j < 16; ++j) {
        (*key_probe)["missionID"][j] = static_cast<uint8_t>(0xA0 + j);
    }
    (*key_probe)["source.id"] = src_arr;
    key_probe->set("source.parentID", parent_guid);
    (*key_probe)["specializationID"] = { 0x10, 0x20, 0x30, 0x40 };
    (*key_probe)["taskID"] = "{0x55, 0x66, 0x77}";

    auto found_by_pk = shm_store.find_by_key(topic, *key_probe);
    assert(found_by_pk != nullptr);
    assert((*found_by_pk)["childObjectiveIDs"].size() == num_children);
    assert((*found_by_pk)["route"].size() == 3);
    std::cout << " * SHM @key composite lookup (with loop-populated missionID & sequences) OK!\n";

    auto cond_matches = shm_store.find_by_cond(topic, topic, "state", "ACTIVE");
    assert(cond_matches.size() == 1);
    assert((*cond_matches[0])["childObjectiveIDs"].size() == num_children);
    std::cout << " * SHM @cond secondary index lookup OK!\n";

    // =========================================================================
    // [6.5] Testing Option 1 & Option 2: Zero CDynamicInstance::create() on @cond / @key Lookup
    // =========================================================================
    std::cout << "\n [6.5] Testing Option 1 & Option 2 (Zero CDynamicInstance::create() on Lookup):\n";
    {
        // Insert a 2nd ACTIVE record to test multi-record @cond iteration
        auto inst_extra = DSS::CDynamicInstance::create(reg, topic);
        (*inst_extra) = (*inst1);
        (*inst_extra)["missionID"][0] = 0xFE;
        (*inst_extra)["warnings"] = "SECOND_ACTIVE_RECORD";
        shm_store.upsert(topic, *inst_extra);
        assert(shm_store.count(topic) == 2);

        // Pre-allocate 1 reusable cursor instance (and warm up its route sequence capacity once)
        auto reusable_cursor = DSS::CDynamicInstance::create(reg, topic);
        reusable_cursor->resize_sequence("route", 3);

        // 1) Verify Option 1: make_cond_search_key_static calls CDynamicInstance::create() 0 times
        DSS::CDynamicInstance::reset_create_call_count();
        const auto* td = reg.get_type(topic);
        int state_slot = td->get_cond_slot("state");
        for (int iter = 0; iter < 1000; ++iter) {
            auto k1 = DSS::CDynamicInstance::make_cond_search_key_static(reg, *td, state_slot, "ACTIVE");
            auto k2 = DSS::CDynamicInstance::make_cond_search_key_static(reg, *td, state_slot, 1);
            assert(k1.size() == 4 && k1 == k2);
        }
        assert(DSS::CDynamicInstance::get_create_call_count() == 0);
        std::cout << " * [PASS] Option 1: 2,000 make_cond_search_key_static() calls -> CDynamicInstance::create() count = 0!\n";

        // 2) Verify Option 2-A: find_raw_cdr_by_cond + single reusable_cursor.from_cdr_buffer()
        DSS::CDynamicInstance::reset_create_call_count();
        std::vector<std::vector<uint8_t>> raw_cdrs;
        for (int iter = 0; iter < 500; ++iter) {
            size_t cnt = shm_store.find_raw_cdr_by_cond(topic, topic, "state", "ACTIVE", raw_cdrs);
            assert(cnt == 2);
            for (const auto& cdr : raw_cdrs) {
                assert(reusable_cursor->from_cdr_buffer(cdr));
                assert((*reusable_cursor)["state"] == "ACTIVE");
                assert((*reusable_cursor)["route"].size() == 3);
            }
        }
        assert(DSS::CDynamicInstance::get_create_call_count() == 0);
        std::cout << " * [PASS] Option 2-A: 500x find_raw_cdr_by_cond() + single cursor reuse -> CDynamicInstance::create() count = 0!\n";

        // 3) Verify Option 2-B: for_each_by_cond() with single reusable_cursor
        DSS::CDynamicInstance::reset_create_call_count();
        for (int iter = 0; iter < 500; ++iter) {
            size_t visited = 0;
            size_t cnt = shm_store.for_each_by_cond(topic, topic, "state", "ACTIVE", *reusable_cursor,
                [&](const DSS::CDynamicInstance& cur) {
                    assert(cur["state"] == 1);
                    assert(cur["childObjectiveIDs"].size() == num_children);
                    assert(cur["route"].size() == 3);
                    ++visited;
                });
            assert(cnt == 2 && visited == 2);
        }
        assert(DSS::CDynamicInstance::get_create_call_count() == 0);
        std::cout << " * [PASS] Option 2-B: 500x for_each_by_cond() with single reusable cursor -> CDynamicInstance::create() count = 0!\n";

        // 4) Verify Option 2-C: find_by_key() & find_first_by_cond() into single reusable_cursor
        DSS::CDynamicInstance::reset_create_call_count();
        for (int iter = 0; iter < 500; ++iter) {
            assert(shm_store.find_by_key(topic, *key_probe, *reusable_cursor));
            assert((*reusable_cursor)["warnings"] == "LOW_BATTERY_WARNING");
            assert(shm_store.find_first_by_cond(topic, topic, "state", "ACTIVE", *reusable_cursor));
            assert((*reusable_cursor)["state"] == "ACTIVE");
        }
        assert(DSS::CDynamicInstance::get_create_call_count() == 0);
        std::cout << " * [PASS] Option 2-C: 500x find_by_key() & find_first_by_cond() into reusable cursor -> CDynamicInstance::create() count = 0!\n";

        // 5) Verify stateless find_by_cond() & find_by_key() (no internal pool/cursor cache retained)
        {
            auto matches = shm_store.find_by_cond(topic, topic, "state", "ACTIVE");
            assert(matches.size() == 2);
            auto pk_match = shm_store.find_by_key(topic, *key_probe);
            assert(pk_match != nullptr && (*pk_match)["warnings"] == "LOW_BATTERY_WARNING");
        }
        std::cout << " * [PASS] Stateless find_by_cond() & find_by_key() verified (no internal cache retained)!\n";
        assert(shm_store.erase_by_key(topic, *inst_extra));
        assert(shm_store.count(topic) == 1);
    }

    // =========================================================================
    // [6.8] Testing CDynamicInstance::clear() / reset() for Zero-Create Reuse
    // =========================================================================
    std::cout << "\n [6.8] Testing CDynamicInstance::clear() (In-place Reset for Instance Reuse):\n";
    {
        // Create a pristine reference instance of the same topic
        auto fresh_ref = DSS::CDynamicInstance::create(reg, topic);
        std::vector<uint8_t> fresh_cdr = fresh_ref->to_cdr_buffer();

        // Now clear the heavily populated inst1 (which has nested structs, fixed arrays, sequences, strings, enum)
        DSS::CDynamicInstance::reset_create_call_count();
        inst1->clear();
        assert(DSS::CDynamicInstance::get_create_call_count() == 0);

        // Verify exact byte-for-byte CDR match with a brand-new instance
        assert(inst1->calculate_cdr_size() == fresh_ref->calculate_cdr_size());
        assert(inst1->to_cdr_buffer() == fresh_cdr);

        // Verify individual fields are cleanly reset
        assert((*inst1)["timeStamp.seconds"] == 0LL);
        assert((*inst1)["timeStamp.nanoseconds"] == 0);
        assert((*inst1)["state"] == 0);
        assert((*inst1)["objectiveDetailedStatus"] == "");
        assert((*inst1)["warnings"] == "");
        assert((*inst1)["missionID"].size() == 16);
        assert((*inst1)["missionID"][0] == 0x00 && (*inst1)["missionID"][15] == 0x00);
        assert((*inst1)["source.id"].size() == 16 && (*inst1)["source.id"][0] == 0x00);
        assert((*inst1)["childObjectiveIDs"].size() == 0);
        assert((*inst1)["route"].size() == 0);

        // Also test clear() on a struct with @optional and a union type
        reg.load_idl_string(R"idl(
union SampleUnion switch (long) {
    case 1: double val_d;
    case 2: string<32> val_s;
};
struct OptUnionHolder {
    @optional long opt_num;
    SampleUnion u;
};
)idl");
        auto fresh_holder = DSS::CDynamicInstance::create(reg, "OptUnionHolder");
        auto reuse_holder = DSS::CDynamicInstance::create(reg, "OptUnionHolder");
        (*reuse_holder)["opt_num"] = 42;
        (*reuse_holder)["u.val_s"] = "HELLO";
        assert(reuse_holder->is_optional_present("opt_num") == true);
        assert((*reuse_holder)["u._d"] == 2);

        DSS::CDynamicInstance::reset_create_call_count();
        reuse_holder->clear();
        assert(DSS::CDynamicInstance::get_create_call_count() == 0);
        assert(reuse_holder->is_optional_present("opt_num") == false);
        assert((*reuse_holder)["opt_num"] == 0);
        assert((*reuse_holder)["u._d"] == 1);
        assert((*reuse_holder)["u.val_s"] == "");
        assert(reuse_holder->to_cdr_buffer() == fresh_holder->to_cdr_buffer());

        std::cout << " * [PASS] clear() reset all primitives, strings, fixed arrays (16B), sequences, nested structs, @optional, and union with 0 create() calls!\n";
    }

    // =========================================================================
    // [6.9] Testing Patch 1 (Cache Fingerprint/Atomic/Rollback), Patch 2 (CDR Header), Patch 3 (OOM/Overflow)
    // =========================================================================
    std::cout << "\n [6.9] Testing Patch 1 (Cache Fingerprint), Patch 2 (CDR Header), Patch 3 (OOM/Overflow):\n";
    {
        // --- Patch 1: Cache fingerprint detects modified & added schema files + recovers from corrupt cache ---
        namespace fs = std::filesystem;
        fs::path tmp_dir = fs::temp_directory_path() / "dss_cache_fp_verify_dir";
        std::error_code ec;
        fs::remove_all(tmp_dir, ec);
        fs::create_directories(tmp_dir / "sub", ec);

        fs::path idl1 = tmp_dir / "sub" / "model_a.idl";
        {
            std::ofstream ofs(idl1);
            ofs << "struct CacheModelA { long v1; };\n";
        }

        // First load -> builds binary cache
        {
            DSS::CTypeRegistry r1(tmp_dir, true);
            assert(r1.load() == 1);
            assert(r1.get_type("CacheModelA") != nullptr);
            assert(r1.get_type("CacheModelA")->members.size() == 1);
            assert(fs::exists(tmp_dir / ".dds_type_registry.cache"));
        }

        // Second load (unchanged) -> hits binary cache
        {
            DSS::CTypeRegistry r2(tmp_dir, true);
            assert(r2.load() == 1);
            assert(r2.get_type("CacheModelA") != nullptr);
            assert(r2.get_type("CacheModelA")->members.size() == 1);
        }

        // Modify nested file (content & size change) -> fingerprint MUST invalidate stale cache!
        {
            std::ofstream ofs(idl1, std::ios::trunc);
            ofs << "struct CacheModelA { long v1; double v2_added; };\n";
        }
        {
            DSS::CTypeRegistry r3(tmp_dir, true);
            assert(r3.load() == 1);
            assert(r3.get_type("CacheModelA") != nullptr);
            assert(r3.get_type("CacheModelA")->members.size() == 2);
        }

        // Add a second file -> fingerprint & file count MUST invalidate stale cache!
        {
            std::ofstream ofs(tmp_dir / "model_b.idl");
            ofs << "struct CacheModelB { string<32> tag; };\n";
        }
        {
            DSS::CTypeRegistry r4(tmp_dir, true);
            assert(r4.load() == 2);
            assert(r4.get_type("CacheModelA") != nullptr);
            assert(r4.get_type("CacheModelB") != nullptr);
        }

        // Corrupt/truncate the cache file -> must rollback cleanly and fall back to IDL parsing
        {
            fs::path cache_p = tmp_dir / ".dds_type_registry.cache";
            std::ifstream ifs(cache_p, std::ios::binary);
            std::vector<char> raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            ifs.close();
            assert(raw.size() > 32);
            std::ofstream ofs(cache_p, std::ios::binary | std::ios::trunc);
            ofs.write(raw.data(), 28); // Header intact, body truncated mid-stream!
        }
        {
            DSS::CTypeRegistry r5(tmp_dir, true);
            assert(r5.load() == 2);
            assert(r5.get_type("CacheModelA") != nullptr);
            assert(r5.get_type("CacheModelA")->members.size() == 2);
            assert(r5.get_type("CacheModelB") != nullptr);
        }
        fs::remove_all(tmp_dir, ec);
        std::cout << " * [PASS] Patch 1: Cache fingerprint detects nested file edit/add & recovers cleanly from truncated cache!\n";

        // --- Patch 2: CDR encapsulation header verification ---
        DSS::CTypeRegistry sec_reg;
        sec_reg.load_idl_string(R"idl(
struct SmallElem { long x; };
struct MaliciousPayloadTest {
    sequence<octet> unbounded_bytes;
    sequence<SmallElem> unbounded_structs;
    string unbounded_str;
};
)idl");
        auto sec_inst = DSS::CDynamicInstance::create(sec_reg, "MaliciousPayloadTest");
        assert(sec_inst != nullptr);

        // Null pointer rejected
        assert(!sec_inst->from_cdr_buffer(nullptr, 16));
        // Unsupported Big-Endian CDR_BE (0x00, 0x00) rejected
        uint8_t cdr_be_buf[16] = {0x00, 0x00, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        assert(!sec_inst->from_cdr_buffer(cdr_be_buf, sizeof(cdr_be_buf)));
        // Unsupported XCDR2_LE (0x00, 0x07) rejected
        uint8_t xcdr2_buf[16] = {0x00, 0x07, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        assert(!sec_inst->from_cdr_buffer(xcdr2_buf, sizeof(xcdr2_buf)));
        // Valid CDR_LE (0x00, 0x01) accepted
        uint8_t valid_cdr_le[17] = {
            0x00, 0x01, 0x00, 0x00, // CDR_LE header
            0x00, 0x00, 0x00, 0x00, // unbounded_bytes count = 0
            0x00, 0x00, 0x00, 0x00, // unbounded_structs count = 0
            0x01, 0x00, 0x00, 0x00, // unbounded_str cdr_len = 1
            0x00                    // null terminator
        };
        assert(sec_inst->from_cdr_buffer(valid_cdr_le, sizeof(valid_cdr_le)));
        std::cout << " * [PASS] Patch 2: Nullptr & unsupported CDR headers (CDR_BE 0x0000, XCDR2 0x0007) rejected; CDR_LE (0x0001) accepted!\n";

        // --- Patch 3: OOM & multiplication overflow defense ---
        // 3A) Malicious byte sequence count = 0xFFFFFFFF
        uint8_t bad_byte_seq[12] = {
            0x00, 0x01, 0x00, 0x00,
            0xFF, 0xFF, 0xFF, 0xFF, // count = 4,294,967,295
            0x00, 0x00, 0x00, 0x00
        };
        assert(!sec_inst->from_cdr_buffer(bad_byte_seq, sizeof(bad_byte_seq)));

        // 3B) Malicious struct sequence count = 0xFFFFFFFF (must NOT call reserve(0xFFFFFFFF) / OOM!)
        uint8_t bad_struct_seq[16] = {
            0x00, 0x01, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, // unbounded_bytes count = 0
            0xFF, 0xFF, 0xFF, 0xFF, // unbounded_structs count = 4,294,967,295
            0x01, 0x00, 0x00, 0x00
        };
        assert(!sec_inst->from_cdr_buffer(bad_struct_seq, sizeof(bad_struct_seq)));

        // 3C) Malicious string cdr_len = 0xFFFFFFFF
        uint8_t bad_str_len[16] = {
            0x00, 0x01, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, // unbounded_bytes count = 0
            0x00, 0x00, 0x00, 0x00, // unbounded_structs count = 0
            0xFF, 0xFF, 0xFF, 0xFF  // unbounded_str cdr_len = 0xFFFFFFFF
        };
        assert(!sec_inst->from_cdr_buffer(bad_str_len, sizeof(bad_str_len)));

        // 3D) Truncated buffer causing align_read() to exceed size
        sec_reg.load_idl_string("struct AlignTest { octet b; double d; };");
        auto align_inst = DSS::CDynamicInstance::create(sec_reg, "AlignTest");
        uint8_t trunc_align[6] = { 0x00, 0x01, 0x00, 0x00, 0x7F, 0x00 }; // offset becomes 5 -> align(8) makes offset=12 > size=6
        assert(!align_inst->from_cdr_buffer(trunc_align, sizeof(trunc_align)));

        std::cout << " * [PASS] Patch 3: Malicious 0xFFFFFFFF counts (byte seq, struct seq, string) & post-align truncation safely rejected without OOM!\n";
    }

    // =========================================================================
    // [6.10] Testing Review Fixes: Portable Cache, FieldKind Bounds, Multi-Byte Primitive Seq/Arr & XCDR1 8B Align
    // =========================================================================
    std::cout << "\n [6.10] Testing Portable Cache, FieldKind Check, Multi-Byte Primitive Seq/Arr & XCDR1 8B Align:\n";
    {
        namespace fs = std::filesystem;
        std::error_code ec;

        // 1) Relative-path cache portability across directory move
        fs::path dir_a = fs::temp_directory_path() / "dss_portable_cache_src";
        fs::path dir_b = fs::temp_directory_path() / "dss_portable_cache_dst";
        fs::remove_all(dir_a, ec);
        fs::remove_all(dir_b, ec);
        fs::create_directories(dir_a / "nested", ec);
        {
            std::ofstream ofs(dir_a / "nested" / "portable.idl");
            ofs << "struct PortableType { long id; double val; };\n";
        }
        {
            DSS::CTypeRegistry ra(dir_a, true);
            assert(ra.load() == 1);
            assert(ra.get_type("PortableType") != nullptr);
        }
        fs::path cache_a = dir_a / ".dds_type_registry.cache";
        assert(fs::exists(cache_a));
        uint64_t fp_before = 0;
        {
            std::ifstream ifs(cache_a, std::ios::binary);
            ifs.seekg(12); // skip magic(4) + file_count(8)
            ifs.read(reinterpret_cast<char*>(&fp_before), sizeof(fp_before));
            assert(fp_before != 0);
        }

        // Move directory to a brand-new path; cache MUST still hit (same fingerprint, file not rewritten)
        fs::rename(dir_a, dir_b, ec);
        assert(!ec);
        fs::path cache_b = dir_b / ".dds_type_registry.cache";
        auto cache_mtime_before = fs::last_write_time(cache_b, ec);
        {
            DSS::CTypeRegistry rb(dir_b, true);
            assert(rb.load() == 1);
            assert(rb.get_type("PortableType") != nullptr);
            assert(rb.get_type("PortableType")->members.size() == 2);
        }
        assert(fs::last_write_time(cache_b, ec) == cache_mtime_before);

        // 2) Corrupt FieldKind (> FieldKind::UNKNOWN) in cache must be rejected & rolled back
        {
            std::ifstream ifs(cache_b, std::ios::binary);
            std::vector<uint8_t> raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            ifs.close();
            // Locate member name "id" and corrupt the FieldKind byte immediately following it
            bool patched_kind = false;
            for (size_t k = 0; k + 7 < raw.size(); ++k) {
                if (raw[k] == 2 && raw[k+1] == 0 && raw[k+2] == 0 && raw[k+3] == 0 &&
                    raw[k+4] == 'i' && raw[k+5] == 'd' &&
                    raw[k+6] == static_cast<uint8_t>(DSS::FieldKind::INT32)) {
                    raw[k+6] = 250; // invalid FieldKind > UNKNOWN
                    patched_kind = true;
                    break;
                }
            }
            assert(patched_kind);
            std::ofstream ofs(cache_b, std::ios::binary | std::ios::trunc);
            ofs.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
            ofs.close();

            DSS::CTypeRegistry rc(dir_b, true);
            size_t dummy_cnt = 0;
            assert(!rc.load_binary_cache(cache_b, dummy_cnt, fp_before, 1));
            assert(rc.all_types().empty()); // cleanly rolled back
            // load() should recover by re-parsing IDL
            assert(rc.load() == 1);
            assert(rc.get_type("PortableType") != nullptr);
        }
        fs::remove_all(dir_b, ec);
        std::cout << " * [PASS] Relative-path cache portability & corrupt FieldKind rollback verified!\n";

        // 3) Multi-byte primitive sequences & arrays + XCDR1 8-byte alignment
        DSS::CTypeRegistry mb_reg;
        mb_reg.load_idl_string(R"idl(
typedef long IntVec3[3];
struct MultiBytePrimitives {
    sequence<long> longs;
    long fixed_longs[4];
    double fixed_doubles[3];
    short fixed_shorts[3];
    sequence<IntVec3, 8> vecs;
};
struct DoubleSeqAlign {
    sequence<double> dvals;
};
struct EmptyElem {};
struct EmptyStructSeqHolder {
    sequence<EmptyElem> empties;
};
)idl");

        auto mb = DSS::CDynamicInstance::create(mb_reg, "MultiBytePrimitives");
        assert(mb != nullptr);

        // Reproduce exact reported bug scenario: set("longs[2]", 5) on empty sequence<long>
        assert(mb->set("longs[2]", 5));
        assert((*mb)["longs"].size() == 3);
        assert((*mb)["longs"][0].to_int() == 0);
        assert((*mb)["longs"][1].to_int() == 0);
        assert((*mb)["longs"][2].to_int() == 5);
        assert(mb->calculate_cdr_size() == mb->to_cdr_buffer().size());

        // Assign large multi-byte values via indexing, initializer_list, vector, string, and fixed arrays
        (*mb)["longs"][0] = 1000000;
        (*mb)["longs"][1] = -2000000;
        assert(mb->set_from_string("longs[2]", "3000000"));
        assert((*mb)["longs"][0].to_int() == 1000000);
        assert((*mb)["longs"][1].to_int() == -2000000);
        assert((*mb)["longs"][2].to_int() == 3000000);
        assert((*mb)["longs"][1].str() == "-2000000");

        int32_t expected_longs[3] = {1000000, -2000000, 3000000};
        assert((*mb)["longs"] == expected_longs);

        // Fixed multi-byte arrays
        assert((*mb)["fixed_longs"].size() == 4);
        (*mb)["fixed_longs"] = {1000, -2000, 3000, 4000};
        assert((*mb)["fixed_longs"][3].to_int() == 4000);
        assert(!mb->set("fixed_longs[4]", 9999)); // out-of-bounds rejected!

        double d_init[3] = {1.25, -2.5, 3.75};
        (*mb)["fixed_doubles"] = d_init;
        assert((*mb)["fixed_doubles"].size() == 3);
        assert((*mb)["fixed_doubles"][0].to_double() == 1.25);
        assert((*mb)["fixed_doubles"][1].to_double() == -2.5);
        assert((*mb)["fixed_doubles"][2].to_double() == 3.75);

        std::vector<int16_t> s_init = {1000, -2000, 30000};
        (*mb)["fixed_shorts"] = s_init;
        assert((*mb)["fixed_shorts"][2].to_int() == 30000);

        // 2D sequence of fixed multi-byte arrays: sequence<long[3], 8>
        (*mb)["vecs"][0][2] = 77777;
        (*mb)["vecs"][1] = {10000, 20000, 30000};
        assert((*mb)["vecs"].size() == 2);
        assert((*mb)["vecs"][0].size() == 3);
        assert((*mb)["vecs"][0][2].to_int() == 77777);
        assert((*mb)["vecs"][1][0].to_int() == 10000);
        assert((*mb)["vecs"][1][1].to_int() == 20000);
        assert((*mb)["vecs"][1][2].to_int() == 30000);

        // CDR round-trip & exact size check
        std::vector<uint8_t> mb_cdr = mb->to_cdr_buffer();
        assert(mb_cdr.size() == mb->calculate_cdr_size());

        auto mb2 = DSS::CDynamicInstance::create(mb_reg, "MultiBytePrimitives");
        assert(mb2->from_cdr_buffer(mb_cdr));
        assert((*mb2)["longs"].size() == 3);
        assert((*mb2)["longs"][0].to_int() == 1000000);
        assert((*mb2)["longs"][1].to_int() == -2000000);
        assert((*mb2)["longs"][2].to_int() == 3000000);
        assert((*mb2)["fixed_longs"][1].to_int() == -2000);
        assert((*mb2)["fixed_doubles"][2].to_double() == 3.75);
        assert((*mb2)["fixed_shorts"][1].to_int() == -2000);
        assert((*mb2)["vecs"][0][2].to_int() == 77777);
        assert((*mb2)["vecs"][1][2].to_int() == 30000);

        // Proxy-to-proxy element copy for multi-byte types
        (*mb2)["fixed_longs"][0] = (*mb)["longs"][2];
        assert((*mb2)["fixed_longs"][0].to_int() == 3000000);

        // XCDR1 8-byte alignment for sequence<double>:
        // Empty sequence<double> -> 4B header + 4B count(0) = 8 bytes (NO alignment pad)
        auto dseq = DSS::CDynamicInstance::create(mb_reg, "DoubleSeqAlign");
        assert(dseq->calculate_cdr_size() == 8);
        assert(dseq->to_cdr_buffer().size() == 8);

        // Non-empty sequence<double> with 2 elems -> 4B header + 4B count(2) + 4B XCDR1 pad + 16B doubles = 28 bytes!
        (*dseq)["dvals"] = {1.5, -2.25};
        std::vector<uint8_t> dseq_cdr = dseq->to_cdr_buffer();
        assert(dseq->calculate_cdr_size() == 28);
        assert(dseq_cdr.size() == 28);
        auto dseq2 = DSS::CDynamicInstance::create(mb_reg, "DoubleSeqAlign");
        assert(dseq2->from_cdr_buffer(dseq_cdr));
        assert((*dseq2)["dvals"].size() == 2);
        assert((*dseq2)["dvals"][0].to_double() == 1.5);
        assert((*dseq2)["dvals"][1].to_double() == -2.25);

        // Empty struct sequence still works (count=3 on 8-byte buffer)
        uint8_t empty_seq_cdr[8] = {0x00, 0x01, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00};
        auto empty_holder = DSS::CDynamicInstance::create(mb_reg, "EmptyStructSeqHolder");
        assert(empty_holder->from_cdr_buffer(empty_seq_cdr, sizeof(empty_seq_cdr)));
        assert((*empty_holder)["empties"].size() == 3);

        std::cout << " * [PASS] Multi-byte primitive seq/arr (long, double, short, 2D long[3]) & XCDR1 8B alignment verified!\n";
    }

    // =========================================================================
    // [6.11] Testing Combined Fail-Fast Guard: set_raw_bytes(), Unaligned Rejection & Ambiguous vector<uint8_t>
    // =========================================================================
    std::cout << "\n [6.11] Testing set_raw_bytes(), Unaligned Rejection & Ambiguous std::vector<uint8_t> Guard:\n";
    {
        DSS::CTypeRegistry guard_reg;
        guard_reg.load_idl_string(R"idl(
typedef octet ByteGuid[16];
typedef long IntVec3[3];
struct RawGuardNested {
    sequence<long> sub_longs;
    ByteGuid sub_guid;
};
struct RawGuardTest {
    ByteGuid guid;
    sequence<ByteGuid, 8> guid_seq;
    sequence<octet> raw_octets;
    sequence<long> longs;
    long fixed_longs[4];
    sequence<IntVec3, 8> vecs;
    RawGuardNested nested;
};
)idl");
        auto g1 = DSS::CDynamicInstance::create(guard_reg, "RawGuardTest");
        auto g2 = DSS::CDynamicInstance::create(guard_reg, "RawGuardTest");
        assert(g1 && g2);

        // 1) 1-byte types still accept std::vector<uint8_t> seamlessly in set() and set_raw_bytes()
        std::vector<uint8_t> g_bytes = {0x11, 0x22, 0x33, 0x44};
        assert(g1->set("guid", g_bytes));
        assert((*g1)["guid"].size() == 16 && (*g1)["guid"][0] == 0x11 && (*g1)["guid"][4] == 0x00);
        assert(g1->set("guid_seq[0]", g_bytes));
        assert((*g1)["guid_seq"].size() == 1 && (*g1)["guid_seq"][0][3] == 0x44 && (*g1)["guid_seq"][0][4] == 0x00);
        assert(g1->set("raw_octets", g_bytes));
        assert((*g1)["raw_octets"].size() == 4 && (*g1)["raw_octets"][2] == 0x33);

        // 2) Ambiguous std::vector<uint8_t> on multi-byte fields MUST be rejected (even when byte count is a multiple of 4!)
        std::vector<uint8_t> ambig_3 = {1, 2, 3};
        std::vector<uint8_t> ambig_4 = {1, 2, 3, 4};
        assert(!g1->set("longs", ambig_3));
        assert(!g1->set("longs", ambig_4));
        assert((*g1)["longs"].size() == 0); // unchanged
        assert(!g1->set("fixed_longs", ambig_3));
        assert(!g1->set("fixed_longs", ambig_4));
        assert(!g1->set("vecs[0]", ambig_3));
        assert(!g1->set("vecs[0]", ambig_4));
        assert((*g1)["vecs"].size() == 0); // rolled back cleanly

        // 3) Typed containers & initializer_list work cleanly for multi-byte fields
        assert(g1->set("longs", std::vector<int32_t>{100, -200, 300}));
        assert((*g1)["longs"].size() == 3);
        assert((*g1)["longs"][0].to_int() == 100 && (*g1)["longs"][1].to_int() == -200 && (*g1)["longs"][2].to_int() == 300);
        (*g1)["vecs"][0] = {10, 20, 30};
        assert((*g1)["vecs"].size() == 1 && (*g1)["vecs"][0][2].to_int() == 30);

        // 4) set_raw_bytes() rejects unaligned byte lengths (NO silent 0-padding!)
        assert(!g2->set_raw_bytes("longs", ambig_3));          // 3 % 4 != 0 -> reject
        assert(!g2->set_raw_bytes("fixed_longs", ambig_3));    // 3 % 4 != 0 -> reject
        assert(!g2->set_raw_bytes("vecs", ambig_4));           // 4 % 12 != 0 -> reject
        assert(!g2->set_raw_bytes("vecs[0]", ambig_3));        // 3 % 4 != 0 -> reject
        assert(!g2->set_raw_bytes("nested.sub_longs", ambig_3)); // nested unaligned -> reject
        assert(!g2->set_raw_bytes("guid_seq", g_bytes));       // 4 % 16 != 0 on sequence<ByteGuid> -> reject

        // 5) set_raw_bytes() accepts properly aligned raw bytes (including nested & indexed paths)
        std::vector<uint8_t> raw_longs = g1->get_as_bytes("longs");
        assert(raw_longs.size() == 12);
        assert(g2->set_raw_bytes("longs", raw_longs));
        assert((*g2)["longs"].size() == 3 && (*g2)["longs"][2].to_int() == 300);
        assert(g2->set_raw_bytes("nested.sub_longs", raw_longs));
        assert((*g2)["nested.sub_longs"][1].to_int() == -200);
        assert((*g2)["fixed_longs"].set_raw_bytes(raw_longs)); // 12B (3 longs) <= 16B fixed_longs[4], 4th element zero-padded
        assert((*g2)["fixed_longs"][0].to_int() == 100 && (*g2)["fixed_longs"][3].to_int() == 0);

        // 6) Proxy-to-proxy copy delegates to set_raw_bytes() cleanly for multi-byte arrays/sequences
        (*g2)["longs"].clear();
        (*g2)["longs"] = (*g1)["longs"];
        assert((*g2)["longs"].size() == 3 && (*g2)["longs"][1].to_int() == -200);
        (*g2)["vecs"][1] = (*g1)["vecs"][0];
        assert((*g2)["vecs"].size() == 2 && (*g2)["vecs"][1][0].to_int() == 10 && (*g2)["vecs"][1][2].to_int() == 30);

        std::cout << " * [PASS] Ambiguous vector<uint8_t> rejected on multi-byte fields, unaligned raw bytes rejected without padding, and set_raw_bytes()/proxy-copy verified!\n";
    }

    // =========================================================================
    // [6.12] Testing Unified Path Parser (parse_path_segment), Strict Indices & Nested resize_sequence
    // =========================================================================
    std::cout << "\n [6.12] Testing Unified Path Parser (parse_path_segment), Strict Indices & Nested resize_sequence:\n";
    {
        DSS::CTypeRegistry pp_reg;
        pp_reg.load_idl_string(R"idl(
typedef long IntVec3[3];
struct PathSubItem {
    long id;
    sequence<long, 8> sub_vals;
};
struct PathParserTest {
    long scalar_v;
    sequence<long, 8> longs;
    sequence<IntVec3, 8> vecs;
    sequence<PathSubItem, 8> items;
    PathSubItem fixed_items[2];
};
)idl");
        auto p = DSS::CDynamicInstance::create(pp_reg, "PathParserTest");
        assert(p != nullptr);

        // 1) Reject malformed paths & non-strict indices uniformly across set, set_from_string, set_raw_bytes, try_get_raw_value, get_field_info
        const char* bad_paths[] = {
            "",
            ".scalar_v",
            "scalar_v.",
            "[0]",
            "longs[]",
            "longs[0",
            "longs[-1]",
            "longs[+1]",
            "longs[1abc]",
            "longs[ 1 ]",
            "longs[0]extra",
            "vecs[0][]",
            "vecs[0][-1]",
            "vecs[0][1xyz]",
            "vecs[0][1]extra",
            "vecs[0][1][2]",
            "longs[0][0]",          // 2D index on 1D sequence
            "items[0][0].id",       // 2D index on struct sequence
            "scalar_v[0]",          // index on scalar
            "longs[99999999999999999999999999999]" // integer overflow
        };
        const DSS::FieldValue* dummy_fv = nullptr;
        DSS::MemberDescriptor dummy_md;
        uint8_t four_bytes[4] = {1, 0, 0, 0};

        for (const char* bp : bad_paths) {
            assert(!p->set(bp, 1));
            assert(!p->set_from_string(bp, "1"));
            assert(!p->set_raw_bytes(bp, four_bytes, 4));
            assert(!p->try_get_raw_value(bp, dummy_fv));
            assert(!p->get_field_info(bp, dummy_md));
        }

        // 2) Nested resize_sequence() through struct sequence: items[0].sub_vals
        assert(p->resize_sequence("items[0].sub_vals", 3));
        assert((*p)["items"].size() == 1);
        assert((*p)["items"][0]["sub_vals"].size() == 3);
        (*p)["items"][0]["sub_vals"][2] = 42;
        assert((*p)["items"][0]["sub_vals"][2].to_int() == 42);
        (*p)["items"][0]["sub_vals"].clear();
        assert((*p)["items"][0]["sub_vals"].size() == 0);
        // Clearing non-existent parent element must NOT auto-grow parent sequence
        assert(!p->resize_sequence("items[5].sub_vals", 0));
        assert((*p)["items"].size() == 1);

        // 3) get_field_info() on 1D/2D indexed paths and zero-create lookup on existing struct sequence elements
        assert(p->get_field_info("vecs[0]", dummy_md));
        assert(!dummy_md.is_sequence() && dummy_md.is_array() && dummy_md.total_array_elements() == 3);
        assert(p->get_field_info("vecs[0][1]", dummy_md));
        assert(!dummy_md.is_sequence() && !dummy_md.is_array() && dummy_md.kind == DSS::FieldKind::INT32);

        DSS::CDynamicInstance::reset_create_call_count();
        assert(p->get_field_info("items[0].sub_vals", dummy_md));
        assert(dummy_md.is_sequence() && dummy_md.kind == DSS::FieldKind::INT32);
        assert(DSS::CDynamicInstance::get_create_call_count() == 0);

        // 4) Fixed struct array bounds check (size = 2)
        assert(p->set("fixed_items[1].id", 77));
        assert((*p)["fixed_items"][1]["id"].to_int() == 77);
        assert(!p->set("fixed_items[2].id", 88));
        assert(!p->set_from_string("fixed_items[2].id", "88"));
        assert(!p->set_raw_bytes("fixed_items[2].sub_vals", four_bytes, 4));

        std::cout << " * [PASS] Unified parse_path_segment() rejected all malformed/negative/trailing indices, supported nested resize_sequence(), and verified fixed struct array bounds!\n";
    }

    // =========================================================================
    // [6.13] Testing N-Dimensional Fixed Arrays (2D/3D Primitive & Struct), Typedef Chains, Sequence<T[M][N]> & XCDR1 Struct Arrays
    // =========================================================================
    std::cout << "\n [6.13] Testing N-Dimensional Fixed Arrays (2D/3D Primitive & Struct), Sequence<T[M][N]> & XCDR1 Struct Arrays:\n";
    {
        DSS::CTypeRegistry nd_reg;
        nd_reg.load_idl_string(R"idl(
typedef long Row3[3];
typedef short Mat2x3[2][3];
struct NdPoint {
    double x;
    double y;
    sequence<long, 4> tags;
};
typedef NdPoint PointPair[2];
struct NdArrayTest {
    short m[2][3];
    long cube[2][3][4];
    Row3 tmat[2];
    sequence<Mat2x3, 4> mats;
    NdPoint grid[2][3];
    sequence<PointPair, 4> pairs;
};
struct PureStructGrid {
    NdPoint g[2][3];
};
)idl");
        // Also verify XML arrayDimensions="2,3"
        nd_reg.load_xml_string(R"xml(
<types>
  <struct name="XmlMatrix2x3">
    <member name="mat" type="short" arrayDimensions="2,3"/>
  </struct>
</types>
)xml");

        auto nd = DSS::CDynamicInstance::create(nd_reg, "NdArrayTest");
        assert(nd != nullptr);

        // 1) 2D primitive fixed array: short m[2][3]
        assert((*nd)["m"].size() == 2);
        assert((*nd)["m"][0].size() == 3);
        assert((*nd)["m"][1].size() == 3);
        assert((*nd)["m"][1][2].size() == 1);
        assert((*nd)["m"].type_name() == "int16[2][3]");
        assert((*nd)["m"][1].type_name() == "int16[3]");
        assert((*nd)["m"][1][2].type_name() == "int16");

        // Nested loops using .size()
        for (size_t i = 0; i < (*nd)["m"].size(); ++i) {
            for (size_t j = 0; j < (*nd)["m"][i].size(); ++j) {
                (*nd)["m"][i][j] = static_cast<int16_t>((i + 1) * 100 + (j + 1));
            }
        }
        assert((*nd)["m"][0][0].to_int() == 101);
        assert((*nd)["m"][0][2].to_int() == 103);
        assert((*nd)["m"][1][0].to_int() == 201);
        assert((*nd)["m"][1][2].to_int() == 203);
        assert((*nd)["m"][1][2].str() == "203");

        // Verify exact row-major raw byte layout (m[1][2] is at flat index 1*3+2 = 5 -> byte offset 10)
        std::vector<uint8_t> m_raw = nd->get_as_bytes("m");
        assert(m_raw.size() == 12);
        int16_t m_flat[6]{};
        std::memcpy(m_flat, m_raw.data(), sizeof(m_flat));
        assert(m_flat[0] == 101 && m_flat[2] == 103 && m_flat[3] == 201 && m_flat[5] == 203);

        // 2D C-array equality & row slice assignment / copy / raw bytes
        int16_t exp_m[2][3] = {{101, 102, 103}, {201, 202, 203}};
        assert((*nd)["m"] == exp_m);
        int16_t exp_row1[3] = {201, 202, 203};
        assert((*nd)["m"][1] == exp_row1);

        (*nd)["m"][0] = {10, 20, 30};
        assert((*nd)["m"][0][0].to_int() == 10 && (*nd)["m"][0][1].to_int() == 20 && (*nd)["m"][0][2].to_int() == 30);
        assert((*nd)["m"][1][0].to_int() == 201); // row 1 untouched
        (*nd)["m"][1] = (*nd)["m"][0];            // proxy-to-proxy row copy
        assert((*nd)["m"][1][2].to_int() == 30);
        assert(nd->set_from_string("m[1]", "{400, 500, 600}"));
        assert((*nd)["m"][1][0].to_int() == 400 && (*nd)["m"][1][2].to_int() == 600);
        assert(nd->set_from_string("m[1][2]", "777"));
        assert((*nd)["m"][1][2].to_int() == 777);

        // Per-dimension bounds & ambiguity checks on m[2][3]
        assert(!nd->set("m[2][0]", 1));
        assert(!nd->set("m[0][3]", 1));
        assert(!nd->set("m[0][0][0]", 1));
        assert(!nd->set("m[1]", std::vector<uint8_t>{1, 2, 3, 4, 5, 6})); // ambiguous vector<uint8_t> on multi-byte slice
        assert(!nd->set_raw_bytes("m[1]", std::vector<uint8_t>{1, 2, 3})); // unaligned 3B on short[3]
        assert(nd->set_raw_bytes("m[0]", nd->get_as_bytes("m[1]")));
        assert((*nd)["m"][0][2].to_int() == 777);

        // 2) 3D primitive fixed array: long cube[2][3][4]
        assert((*nd)["cube"].size() == 2);
        assert((*nd)["cube"][1].size() == 3);
        assert((*nd)["cube"][1][2].size() == 4);
        (*nd)["cube"][1][2][3] = 987654;
        assert((*nd)["cube"][1][2][3].to_int() == 987654);
        assert(!nd->set("cube[2][0][0]", 1));
        assert(!nd->set("cube[0][3][0]", 1));
        assert(!nd->set("cube[0][0][4]", 1));
        assert(!nd->set("cube[0][0][0][0]", 1));
        // Verify flat index ((1*3+2)*4+3) = 23 -> byte offset 92
        std::vector<uint8_t> cube_raw = nd->get_as_bytes("cube");
        assert(cube_raw.size() == 2 * 3 * 4 * 4);
        int32_t cube_elem_23 = 0;
        std::memcpy(&cube_elem_23, cube_raw.data() + 23 * sizeof(int32_t), sizeof(int32_t));
        assert(cube_elem_23 == 987654);

        // 3) Typedef-chained 2D array: typedef long Row3[3]; Row3 tmat[2];
        assert((*nd)["tmat"].size() == 2 && (*nd)["tmat"][1].size() == 3);
        (*nd)["tmat"][1][2] = -54321;
        assert((*nd)["tmat"][1][2].to_int() == -54321);

        // 4) Sequence of 2D fixed arrays: sequence<short[2][3], 4> mats
        (*nd)["mats"][1][1][2] = 555;
        (*nd)["mats"][0][1] = {4, 5, 6};
        assert((*nd)["mats"].size() == 2);
        assert((*nd)["mats"][1].size() == 2);
        assert((*nd)["mats"][1][1].size() == 3);
        assert((*nd)["mats"][1][1][2].to_int() == 555);
        assert((*nd)["mats"][0][1][0].to_int() == 4 && (*nd)["mats"][0][1][2].to_int() == 6);
        assert(!nd->set("mats[4][0][0]", 1)); // exceeds sequenceMaxLength=4
        assert(!nd->set("mats[0][2][0]", 1)); // exceeds dim0=2
        assert(!nd->set("mats[0][0][3]", 1)); // exceeds dim1=3

        // 5) 2D fixed array of structs: NdPoint grid[2][3]
        assert((*nd)["grid"].size() == 2);
        assert((*nd)["grid"][1].size() == 3);
        (*nd)["grid"][1][2]["x"] = 12.5;
        (*nd)["grid"][1][2]["y"] = -34.25;
        assert(nd->resize_sequence("grid[1][2].tags", 2));
        (*nd)["grid"][1][2]["tags"][1] = 888;
        assert((*nd)["grid"][1][2]["x"].to_double() == 12.5);
        assert((*nd)["grid"][1][2]["y"].to_double() == -34.25);
        assert((*nd)["grid"][1][2]["tags"].size() == 2);
        assert((*nd)["grid"][1][2]["tags"][1].to_int() == 888);
        assert(!nd->set("grid[1].x", 1.0));     // partial index on 2D struct array rejected
        assert(!nd->set("grid[2][0].x", 1.0));  // dim0 out of bounds
        assert(!nd->set("grid[0][3].x", 1.0));  // dim1 out of bounds

        // 6) Sequence of 1D fixed arrays of structs: sequence<NdPoint[2], 4> pairs
        (*nd)["pairs"][1][1]["y"] = -9.5;
        assert((*nd)["pairs"].size() == 2);
        assert((*nd)["pairs"][1].size() == 2);
        assert((*nd)["pairs"][1][1]["y"].to_double() == -9.5);
        assert(!nd->set("pairs[1].y", 1.0));    // partial index rejected
        assert(!nd->set("pairs[1][2].y", 1.0)); // array dim out of bounds
        assert(!nd->set("pairs[4][0].y", 1.0)); // sequence max length out of bounds

        // 7) Full CDR round-trip on NdArrayTest
        std::vector<uint8_t> nd_cdr = nd->to_cdr_buffer();
        assert(nd_cdr.size() == nd->calculate_cdr_size());

        auto nd2 = DSS::CDynamicInstance::create(nd_reg, "NdArrayTest");
        assert(nd2->from_cdr_buffer(nd_cdr));
        assert((*nd2)["m"][0][2].to_int() == 777);
        assert((*nd2)["m"][1][2].to_int() == 777);
        assert((*nd2)["cube"][1][2][3].to_int() == 987654);
        assert((*nd2)["tmat"][1][2].to_int() == -54321);
        assert((*nd2)["mats"].size() == 2 && (*nd2)["mats"][1][1][2].to_int() == 555);
        assert((*nd2)["mats"][0][1][1].to_int() == 5);
        assert((*nd2)["grid"][1][2]["x"].to_double() == 12.5);
        assert((*nd2)["grid"][1][2]["y"].to_double() == -34.25);
        assert((*nd2)["grid"][1][2]["tags"].size() == 2 && (*nd2)["grid"][1][2]["tags"][1].to_int() == 888);
        assert((*nd2)["pairs"].size() == 2 && (*nd2)["pairs"][1][1]["y"].to_double() == -9.5);

        // 8) Verify OMG XCDR1 fixed struct array wire size (NO 4-byte count header!)
        // PureStructGrid has 6 NdPoint elements; each empty-tags NdPoint is:
        // double(8) + double(8) + seq_count(4) = 20B, padded to 8B before next double -> 24B for first 5, 20B for last
        // Total payload = 24*5 + 20 = 140B + 4B CDR header = 144B (with NO 4B array count prefix!)
        auto pg = DSS::CDynamicInstance::create(nd_reg, "PureStructGrid");
        (*pg)["g"][0][0]["x"] = 1.0;
        (*pg)["g"][1][2]["y"] = 2.0;
        std::vector<uint8_t> pg_cdr = pg->to_cdr_buffer();
        assert(pg_cdr.size() == 144);
        assert(pg->calculate_cdr_size() == 144);
        // First double 1.0 must start immediately at offset 4 (right after 4B CDR header)
        double first_x = 0.0;
        std::memcpy(&first_x, pg_cdr.data() + 4, sizeof(double));
        assert(first_x == 1.0);
        auto pg2 = DSS::CDynamicInstance::create(nd_reg, "PureStructGrid");
        assert(pg2->from_cdr_buffer(pg_cdr));
        assert((*pg2)["g"][0][0]["x"].to_double() == 1.0 && (*pg2)["g"][1][2]["y"].to_double() == 2.0);

        // 9) XML arrayDimensions="2,3" 2D access & round-trip
        auto xm = DSS::CDynamicInstance::create(nd_reg, "XmlMatrix2x3");
        assert((*xm)["mat"].size() == 2 && (*xm)["mat"][1].size() == 3);
        (*xm)["mat"][1][2] = 321;
        assert((*xm)["mat"][1][2].to_int() == 321);
        auto xm2 = DSS::CDynamicInstance::create(nd_reg, "XmlMatrix2x3");
        assert(xm2->from_cdr_buffer(xm->to_cdr_buffer()));
        assert((*xm2)["mat"][1][2].to_int() == 321);

        std::cout << " * [PASS] N-D fixed arrays (2D/3D primitive, typedef-chained, XML 2,3, sequence<T[M][N]>, 2D struct grid & XCDR1 wire format) verified!\n";
    }

    // =========================================================================
    // [6.14] Testing Numeric Range Validation, Atomic Rollback on Overflow & Sequence Array Type Name Display
    // =========================================================================
    std::cout << "\n [6.14] Testing Numeric Range Validation, Atomic Rollback & Sequence Array Type Name Display:\n";
    {
        DSS::CTypeRegistry rg_reg;
        rg_reg.load_idl_string(R"idl(
module RgMod {
    struct ElemP { long x; };
    typedef ElemP ElemPair[2];
    struct RangeTest {
        octet b;
        char ch;
        char ch_arr[2];
        octet b_arr[2];
        short s;
        unsigned short us;
        long i32;
        unsigned long u32;
        long long i64;
        unsigned long long u64;
        short s_arr[3];
        sequence<short, 8> s_seq;
        sequence<unsigned long long, 8> u64_seq;
        sequence<octet, 8> b_seq;
        sequence<ElemPair, 4> sp;
    };
    union RangeUnion switch (long) {
        case 1: long a;
        case 2: double b;
    };
};
)idl");

        auto r = DSS::CDynamicInstance::create(rg_reg, "RgMod::RangeTest");
        assert(r != nullptr);

        // 1) Sequence of fixed-size struct array type name display
        assert((*r)["sp"].type_name() == "sequence<RgMod::ElemP[2]>");

        // 2) Scalar integer range validation & preservation of existing value on failure
        assert(r->set("s", 1234));
        assert(!r->set("s", 70000));
        assert(!r->set("s", -40000));
        assert(r->get_as<int16_t>("s") == 1234);
        assert(r->set("s", 32767) && r->get_as<int16_t>("s") == 32767);
        assert(r->set("s", -32768) && r->get_as<int16_t>("s") == -32768);

        assert(r->set("us", 100));
        assert(!r->set("us", -1));
        assert(!r->set("us", 70000));
        assert(!r->set_from_string("us", "-1"));
        assert(r->get_as<uint16_t>("us") == 100);

        // 3) uint64_t negative string rejection everywhere (scalar & sequence)
        assert(r->set("u64", 42ULL));
        assert(!r->set_from_string("u64", "-1"));
        assert(!r->set_from_string("u64", "  -1"));
        assert(r->get_as<uint64_t>("u64") == 42ULL);
        assert(!r->set_from_string("u64_seq[0]", "-1"));
        assert((*r)["u64_seq"].size() == 0);
        assert(r->set_from_string("u64", "18446744073709551615"));
        assert(r->get_as<uint64_t>("u64") == std::numeric_limits<uint64_t>::max());

        // 4) Exact IEEE-754 power-of-two float-to-integer bounds (consistent on MSVC, ARM64 & Linux)
        double d_min_i64 = -std::ldexp(1.0, 63);
        double d_hi_i64  =  std::ldexp(1.0, 63);
        double d_ok_i64  =  std::nextafter(d_hi_i64, 0.0);
        double d_hi_u64  =  std::ldexp(1.0, 64);
        double d_ok_u64  =  std::nextafter(d_hi_u64, 0.0);
        assert(r->set("i64", d_min_i64));
        assert(!r->set("i64", d_hi_i64));
        assert(r->set("i64", d_ok_i64));
        assert(!r->set("u64", d_hi_u64));
        assert(r->set("u64", d_ok_u64));
        assert(!r->set("i64", std::numeric_limits<double>::quiet_NaN()));
        assert(!r->set("i64", std::numeric_limits<double>::infinity()));
        assert(!r->set("i64", -std::numeric_limits<double>::infinity()));
        assert(r->set("s", 3.9) && r->get_as<int16_t>("s") == 3);
        assert(r->set("us", -0.5) && r->get_as<uint16_t>("us") == 0);
        assert(!r->set("us", -1.0));

        // 5) Container / C-array / initializer_list pre-validation (no partial writes or sequence growth on error)
        assert(r->set("s_arr", std::vector<int32_t>{10, 20, 30}));
        assert(!r->set("s_arr", std::vector<int32_t>{1, 2, 70000}));
        assert((*r)["s_arr"][0].to_int() == 10 && (*r)["s_arr"][2].to_int() == 30);
        assert(!r->set("s_seq", {1, 2, 70000}));
        assert((*r)["s_seq"].size() == 0);
        assert(!r->set_from_string("s_seq", "{1, 2, 70000}"));
        assert((*r)["s_seq"].size() == 0);

        // 6) BYTE / CHAR8 huge numeric string rejection & CHAR8 single-character literal (including '-')
        assert(!r->set_from_string("b_arr[0]", "999999999999999999999999999"));
        assert(!r->set_from_string("b_seq", "{1, 999999999999999999999999999}"));
        assert((*r)["b_seq"].size() == 0);
        assert(!r->set_from_string("b_arr[0]", "A"));
        assert(!r->set_from_string("b_arr[0]", "-"));
        assert(r->set_from_string("ch", "A") && r->get_as<uint8_t>("ch") == 'A');
        assert(r->set_from_string("ch", "-") && r->get_as<uint8_t>("ch") == '-');
        assert(r->set_from_string("ch_arr[0]", "-") && r->get_as<uint8_t>("ch_arr[0]") == '-');
        assert(!r->set_from_string("ch", "-1"));
        assert(!r->set_from_string("ch_arr[0]", "-1"));
        assert(!r->set_from_string("ch_arr[0]", "AB"));
        assert(r->set("ch", static_cast<char>(-1)));
        assert(r->set("ch_arr[0]", static_cast<char>(-1)));
        assert(!r->set("ch", 256) && !r->set("ch", -129));

        // 7) Union _d range validation (numeric, negative string, leading '+' string)
        auto u = DSS::CDynamicInstance::create(rg_reg, "RgMod::RangeUnion");
        assert(u != nullptr);
        assert(u->set("_d", 1));
        assert(!u->set("_d", 5000000000LL));
        assert(!u->set_from_string("_d", "5000000000"));
        assert(!u->set_from_string("_d", "+5000000000"));
        assert(!u->set_from_string("_d", "-5000000000"));
        assert(u->get_as<int32_t>("_d") == 1);
        assert(u->set_from_string("_d", "+2") && u->get_as<int32_t>("_d") == 2);

        std::cout << " * [PASS] Range validation (signed/unsigned/float/uint64/CHAR8/Union _d), atomic rollback & sequence<T[N]> type name verified!\n";
    }

    // =========================================================================
    // [6.15] Testing Fast Cache Modes (FINGERPRINT / TRUST_CACHE / DISABLED), Trailing-Slash Paths & Custom Cache Path
    // =========================================================================
    std::cout << "\n [6.15] Testing Fast Cache Modes (FINGERPRINT / TRUST_CACHE / DISABLED) & Custom Local Cache Path:\n";
    {
        namespace fs = std::filesystem;
        std::error_code ec;

        fs::path schema_dir = fs::temp_directory_path() / "dss_fast_cache_schema_dir";
        fs::path local_cache_dir = fs::temp_directory_path() / "dss_fast_cache_local_out";
        fs::remove_all(schema_dir, ec);
        fs::remove_all(local_cache_dir, ec);
        fs::create_directories(schema_dir / "nested" / "deep", ec);

        {
            std::ofstream ofs(schema_dir / "nested" / "deep" / "v1.idl");
            ofs << "struct FastCacheModel { long a; };\n";
        }
        // Non-schema file should be skipped without error
        {
            std::ofstream ofs(schema_dir / "README.txt");
            ofs << "ignore me\n";
        }

        // 1) DISABLED mode must NOT write any cache file
        {
            DSS::CTypeRegistry r_dis(schema_dir, true, DSS::CacheValidationMode::DISABLED);
            assert(r_dis.get_cache_validation_mode() == DSS::CacheValidationMode::DISABLED);
            assert(r_dis.load() == 1);
            assert(r_dis.get_type("FastCacheModel") != nullptr);
            assert(!fs::exists(schema_dir / ".dds_type_registry.cache"));
        }

        // 2) Custom local cache path (keeps shared schema folder clean!) + trailing slash path normalization
        fs::path custom_cache = local_cache_dir / "sub" / "local_schema.cache";
        {
            DSS::CTypeRegistry r_loc(schema_dir.string() + "/", true, DSS::CacheValidationMode::FINGERPRINT);
            r_loc.set_cache_file_path(custom_cache);
            assert(r_loc.load() == 1);
            assert(r_loc.get_type("FastCacheModel") != nullptr);
            assert(fs::exists(custom_cache));
            assert(!fs::exists(schema_dir / ".dds_type_registry.cache"));
        }

        // Verify FINGERPRINT hit without trailing slash produces identical fingerprint (cache not rewritten)
        auto mtime_before = fs::last_write_time(custom_cache, ec);
        {
            DSS::CTypeRegistry r_hit(schema_dir, true, DSS::CacheValidationMode::FINGERPRINT);
            r_hit.set_cache_file_path(custom_cache);
            assert(r_hit.load() == 1);
            assert(r_hit.get_type("FastCacheModel") != nullptr);
            assert(r_hit.get_type("FastCacheModel")->members.size() == 1);
        }
        assert(fs::last_write_time(custom_cache, ec) == mtime_before);

        // 3) TRUST_CACHE mode skips directory scanning completely even if a new file is added
        {
            std::ofstream ofs(schema_dir / "v2.idl");
            ofs << "struct AddedAfterCache { double x; };\n";
        }
        {
            DSS::CTypeRegistry r_trust(schema_dir, true, DSS::CacheValidationMode::TRUST_CACHE);
            r_trust.set_cache_file_path(custom_cache);
            assert(r_trust.load() == 1); // Loaded straight from cache without scanning v2.idl
            assert(r_trust.get_type("FastCacheModel") != nullptr);
            assert(r_trust.get_type("AddedAfterCache") == nullptr);
        }

        // 4) Switching back to FINGERPRINT detects v2.idl immediately and refreshes cache
        {
            DSS::CTypeRegistry r_fp(schema_dir, true, DSS::CacheValidationMode::FINGERPRINT);
            r_fp.set_cache_file_path(custom_cache);
            assert(r_fp.load() == 2);
            assert(r_fp.get_type("FastCacheModel") != nullptr);
            assert(r_fp.get_type("AddedAfterCache") != nullptr);
        }

        // Now TRUST_CACHE sees both types immediately with 0 scans
        {
            DSS::CTypeRegistry r_trust2(schema_dir, true, DSS::CacheValidationMode::TRUST_CACHE);
            r_trust2.set_cache_file_path(custom_cache);
            assert(r_trust2.load() == 2);
            assert(r_trust2.get_type("AddedAfterCache") != nullptr);
        }

        fs::remove_all(schema_dir, ec);
        fs::remove_all(local_cache_dir, ec);
        std::cout << " * [PASS] Fast cache modes (DISABLED / FINGERPRINT / TRUST_CACHE), trailing-slash normalization & custom local cache path verified!\n";
    }

    // =========================================================================
    // [6.16] Testing char[N] Dual-Mode Support (Text String & Fixed-Size N-Byte Binary Buffer)
    // =========================================================================
    std::cout << "\n [6.16] Testing char[N] Dual-Mode Support (Text String & Fixed N-Byte Binary):\n";
    {
        DSS::CTypeRegistry ch_reg;
        ch_reg.load_idl_string(R"idl(
struct CharDualTest {
    char msg[128];
    char short_buf[8];
    char lines[3][16];
    sequence<char, 16> cseq;
};
)idl");
        auto c1 = DSS::CDynamicInstance::create(ch_reg, "CharDualTest");
        auto c2 = DSS::CDynamicInstance::create(ch_reg, "CharDualTest");
        assert(c1 && c2);

        // 1) Text assignment via std::string and const char* (including commas/braces)
        std::string a = "hello";
        (*c1)["msg"] = a;
        assert((*c1)["msg"].str() == "hello");
        assert((*c1)["msg"] == "hello");
        assert((*c1)["msg"].bytes().size() == 128);
        assert((*c1)["msg"].bytes()[5] == 0x00 && (*c1)["msg"].bytes()[127] == 0x00);

        (*c1)["msg"] = "hello, {world} [ok]";
        assert((*c1)["msg"].str() == "hello, {world} [ok]");

        // Exact N-byte fill (no null terminator needed) & N+1 overflow rejection
        assert(c1->set("short_buf", std::string("12345678")));
        assert((*c1)["short_buf"].str() == "12345678");
        assert(!c1->set("short_buf", std::string("123456789"))); // > 8 rejected, preserves value
        assert((*c1)["short_buf"].str() == "12345678");

        // 2D char array row slice & sequence<char>
        (*c1)["lines"][1] = "row_one";
        assert((*c1)["lines"][1].str() == "row_one");
        assert((*c1)["lines"][1].bytes().size() == 16);
        assert((*c1)["lines"][0].str() == "");
        assert(c1->set("cseq", std::string("abc")));
        assert((*c1)["cseq"].str() == "abc" && (*c1)["cseq"].size() == 3);
        assert(!c1->set("cseq", std::string(17, 'x')));

        // 2) Binary mode with embedded 0x00 bytes on char[N]
        std::vector<uint8_t> bin_payload = {0x41, 0x00, 0x42, 0xFF, 0x00, 0x7E, 0x01, 0x02};
        assert(c2->set_raw_bytes("short_buf", bin_payload));
        assert((*c2)["short_buf"].bytes() == bin_payload); // full 8 bytes preserved!
        assert((*c2)["short_buf"].str() == "A");           // text view stops at first NUL

        // Proxy-to-proxy copy & equality preserve full raw bytes including embedded NULs
        (*c1)["short_buf"] = (*c2)["short_buf"];
        assert((*c1)["short_buf"].bytes() == bin_payload);
        assert((*c1)["short_buf"] == (*c2)["short_buf"]);

        // CDR round-trip preserves both text & binary char[N] fields
        std::vector<uint8_t> ch_cdr = c1->to_cdr_buffer();
        auto c3 = DSS::CDynamicInstance::create(ch_reg, "CharDualTest");
        assert(c3->from_cdr_buffer(ch_cdr));
        assert((*c3)["msg"].str() == "hello, {world} [ok]");
        assert((*c3)["short_buf"].bytes() == bin_payload);
        assert((*c3)["lines"][1].str() == "row_one");
        assert((*c3)["cseq"].str() == "abc");

        std::cout << " * [PASS] char[N] dual-mode (std::string/text, exact N-byte, N+1 rejection, 2D slice, embedded-NUL binary & CDR round-trip) verified!\n";
    }

    // =========================================================================
    // [6.17] Testing Split Shared Library (.h/.cpp PIMPL): CShmRobustMutex, CShmEventBus & Static SHM Interop
    // =========================================================================
    std::cout << "\n [6.17] Testing CShmRobustMutex, CShmEventBus & Static SHM Interop via libdss_core:\n";
    {
        const std::string mtx_name = "verify_split_rmtx_" + std::to_string(DSS::CShmRobustMutex::current_pid());
        DSS::CShmRobustMutex::remove(mtx_name);
        {
            DSS::CShmRobustMutex rmtx(mtx_name);
            {
                std::lock_guard<DSS::CShmRobustMutex> lg(rmtx);
                assert(!rmtx.was_recovered());
            }
            {
                DSS::CShmRobustLockGuard rg(rmtx);
                assert(!rg.recovered());
            }
            assert(rmtx.try_lock_for(std::chrono::milliseconds(10)));
            rmtx.unlock();
        }
        DSS::CShmRobustMutex::remove(mtx_name);

        const std::string bus_name = "verify_split_evbus_" + std::to_string(DSS::CShmRobustMutex::current_pid());
        DSS::CShmEventBus::remove(bus_name);
        {
            DSS::CShmEventBus bus(bus_name, 64, 256);
            auto sub_a = bus.create_subscriber("TopicA", true, false);
            auto sub_all = bus.create_subscriber("", true, false);

            std::vector<uint8_t> pk = {0x01, 0x02, 0x03, 0x04};
            std::vector<uint8_t> pl = {0xAA, 0xBB};
            assert(bus.publish_upsert("TopicA", pk, pl) == 1);
            assert(bus.publish_upsert("TopicB", pk, pl) == 2);
            assert(bus.publish_erase("TopicA", pk) == 3);

            DSS::ShmEvent ev;
            assert(sub_a.wait_pop(ev, 500) && ev.topic == "TopicA" && ev.type == DSS::ShmEventType::UPSERT && ev.payload_bytes == pl);
            assert(sub_a.wait_pop(ev, 500) && ev.topic == "TopicA" && ev.type == DSS::ShmEventType::ERASE && ev.key_bytes == pk);
            assert(!sub_a.try_pop(ev));

            std::vector<DSS::ShmEvent> drained;
            assert(sub_all.drain(drained) == 3);
        }
        DSS::CShmEventBus::remove(bus_name);

        struct StaticProbeSample {
            int32_t id = 0;
            int32_t group_id = 0;
            double value = 0.0;

            enum : size_t { COND_COUNT = 1u };

            std::vector<uint8_t> extract_composite_key_bytes() const {
                std::vector<uint8_t> b(sizeof(int32_t));
                std::memcpy(b.data(), &id, sizeof(int32_t));
                return b;
            }
            std::vector<uint8_t> extract_cond_slot_bytes(size_t slot) const {
                if (slot != 0) return {};
                std::vector<uint8_t> b(sizeof(int32_t));
                std::memcpy(b.data(), &group_id, sizeof(int32_t));
                return b;
            }
            std::vector<uint8_t> to_cdr_buffer() const {
                std::vector<uint8_t> b;
                DSS::CdrStream::write_header(b);
                const uint8_t* p1 = reinterpret_cast<const uint8_t*>(&id);
                b.insert(b.end(), p1, p1 + sizeof(id));
                const uint8_t* p2 = reinterpret_cast<const uint8_t*>(&group_id);
                b.insert(b.end(), p2, p2 + sizeof(group_id));
                const uint8_t* p3 = reinterpret_cast<const uint8_t*>(&value);
                b.insert(b.end(), p3, p3 + sizeof(value));
                return b;
            }
            bool from_cdr_buffer(const uint8_t* data, size_t size) {
                size_t off = 0;
                if (!DSS::CdrStream::verify_and_skip_header(data, size, off)) return false;
                if (off + 16 > size) return false;
                std::memcpy(&id, data + off, 4); off += 4;
                std::memcpy(&group_id, data + off, 4); off += 4;
                std::memcpy(&value, data + off, 8);
                return true;
            }
        };

        DSS::CTypeRegistry st_reg;
        st_reg.load_idl_string("struct SplitInteropSample { @key long id; @cond long group_id; double value; };");
        const int dom_id = 88;
        DSS::DssDomainShmStore::remove_segment(dom_id);
        {
            DSS::DssDomainShmStore dyn_store(dom_id, 2 * 1024 * 1024, st_reg);
            DSS::DssDomainShmStore static_store(dom_id, 2 * 1024 * 1024);

            StaticProbeSample s_in{77, 9, 3.125};
            static_store.upsert_static("SplitInteropTopic", s_in);

            auto dyn_list = dyn_store.find_by_cond("SplitInteropTopic", "SplitInteropSample", "group_id", 9);
            assert(dyn_list.size() == 1);
            assert((*dyn_list[0])["id"].to_int() == 77);
            assert((*dyn_list[0])["value"].to_double() == 3.125);

            (*dyn_list[0])["value"] = 99.5;
            dyn_store.upsert("SplitInteropTopic", *dyn_list[0]);

            StaticProbeSample s_probe{};
            s_probe.id = 77;
            StaticProbeSample s_out{};
            assert(static_store.find_by_key_static("SplitInteropTopic", s_probe, s_out));
            assert(s_out.group_id == 9 && s_out.value == 99.5);
        }
        DSS::DssDomainShmStore::remove_segment(dom_id);

        std::cout << " * [PASS] CShmRobustMutex, CShmEventBus & Dynamic<->Static SHM interop verified via shared library!\n";
    }

    // =========================================================================
    // [6.18] Testing DDS-Style Pre-Registration Type Editing, Recursive Freeze & SHM Schema Hash Verification
    // =========================================================================
    std::cout << "\n [6.18] Testing Programmatic Type Creation, Pre-Registration Editing, Freeze & SHM Schema Verification:\n";
    {
        const int dom_id = 89;
        DSS::DssDomainShmStore::remove_segment(dom_id);

        DSS::CTypeRegistry reg_a;
        assert(reg_a.create_enum("DynMod::AlertLevel", {{"INFO", 0}, {"WARN", 1}}));
        assert(reg_a.add_enumerator("DynMod::AlertLevel", "CRIT", 2));

        DSS::MemberDescriptor guid_td;
        guid_td.kind = DSS::FieldKind::BYTE;
        guid_td.array_dimensions = {16};
        assert(reg_a.create_typedef("DynMod::Guid16", guid_td));

        assert(reg_a.define_struct("DynMod::GeoPos")
                   .add_field("lat", DSS::FieldKind::FLOAT64)
                   .add_field("lon", DSS::FieldKind::FLOAT64)
                   .ok());

        assert(reg_a.define_struct("DynMod::RuntimeAlert")
                   .add_field("alert_id", DSS::FieldKind::INT32, /*is_key=*/true)
                   .add_nested("guid", "DynMod::Guid16")
                   .add_nested("level", "DynMod::AlertLevel", false, /*is_cond=*/true)
                   .add_nested("pos", "DynMod::GeoPos")
                   .add_array("msg", DSS::FieldKind::CHAR8, {64})
                   .add_field("temp_unused", DSS::FieldKind::INT16)
                   .ok());

        assert(!reg_a.is_type_frozen("DynMod::RuntimeAlert"));
        assert(!reg_a.is_type_frozen("DynMod::GeoPos"));
        assert(reg_a.remove_member("DynMod::RuntimeAlert", "temp_unused"));
        assert(reg_a.add_member("DynMod::RuntimeAlert", "zone", DSS::FieldKind::STRING,
                                false, /*is_cond=*/true, /*is_optional=*/false, /*str_max=*/32));
        assert(reg_a.add_member("DynMod::RuntimeAlert", "note", DSS::FieldKind::STRING, false, false, false, 64));
        assert(reg_a.set_member_optional("DynMod::RuntimeAlert", "note", true));
        assert(reg_a.set_member_key("DynMod::RuntimeAlert", "guid", true));
        assert(reg_a.set_member_key("DynMod::RuntimeAlert", "guid", false));

        assert(reg_a.load_xml_string(R"xml(
<dds><types>
  <struct name="XmlEditable">
    <member name="id" type="long"/>
    <member name="obsolete" type="short"/>
  </struct>
</types></dds>
)xml"));
        assert(reg_a.set_member_key("XmlEditable", "id", true));
        assert(reg_a.remove_member("XmlEditable", "obsolete"));
        assert(reg_a.add_member("XmlEditable", "score", DSS::FieldKind::FLOAT64, false, true));

        DSS::DssDomainShmStore store_a(dom_id, 4 * 1024 * 1024, reg_a);
        assert(store_a.register_topic_type("AlertTopic", "DynMod::RuntimeAlert"));
        assert(reg_a.is_type_frozen("DynMod::RuntimeAlert"));
        assert(reg_a.is_type_frozen("DynMod::GeoPos"));
        assert(reg_a.is_type_frozen("DynMod::AlertLevel"));
        assert(reg_a.is_type_frozen("DynMod::Guid16"));

        assert(!reg_a.add_member("DynMod::RuntimeAlert", "late_field", DSS::FieldKind::INT32));
        assert(!reg_a.remove_member("DynMod::RuntimeAlert", "zone"));
        assert(!reg_a.set_member_key("DynMod::RuntimeAlert", "zone", true));
        assert(!reg_a.set_member_cond("DynMod::RuntimeAlert", "msg", true));
        assert(!reg_a.set_member_optional("DynMod::RuntimeAlert", "zone", true));
        assert(!reg_a.remove_type("DynMod::RuntimeAlert"));
        assert(!reg_a.add_member("DynMod::GeoPos", "alt", DSS::FieldKind::FLOAT32));
        assert(!reg_a.add_enumerator("DynMod::AlertLevel", "FATAL", 3));
        assert(!reg_a.load_idl_string("module DynMod { struct RuntimeAlert { long hacked; }; };"));

        assert(!reg_a.is_type_frozen("XmlEditable"));
        auto xml_inst = DSS::CDynamicInstance::create(reg_a, "XmlEditable");
        assert(xml_inst != nullptr);
        assert(reg_a.is_type_frozen("XmlEditable"));
        assert(!reg_a.add_member("XmlEditable", "after_create", DSS::FieldKind::INT32));

        auto a_inst = DSS::CDynamicInstance::create(reg_a, "DynMod::RuntimeAlert");
        assert(a_inst != nullptr);
        (*a_inst)["alert_id"] = 7001;
        (*a_inst)["guid"][0] = 0xDE;
        (*a_inst)["guid"][15] = 0xAD;
        (*a_inst)["level"] = "CRIT";
        (*a_inst)["pos"]["lat"] = 37.5;
        (*a_inst)["pos"]["lon"] = 127.0;
        (*a_inst)["msg"] = "reactor_hot";
        (*a_inst)["zone"] = "SEC_1";
        (*a_inst)["note"] = "check coolant";
        assert(!store_a.upsert("AlertTopic", *a_inst).empty());

        std::string reg_fq;
        uint64_t reg_hash = 0;
        assert(store_a.get_registered_topic_schema("AlertTopic", reg_fq, reg_hash));
        assert(reg_fq == "DynMod::RuntimeAlert" && reg_hash != 0);
        assert(reg_hash == reg_a.compute_type_hash("DynMod::RuntimeAlert"));

        DSS::CTypeRegistry reg_b;
        assert(reg_b.load_idl_string(R"idl(
module DynMod {
    enum AlertLevel { INFO = 0, WARN = 1, CRIT = 2 };
    typedef octet Guid16[16];
    struct GeoPos { double lat; double lon; };
    struct RuntimeAlert {
        @key long alert_id;
        Guid16 guid;
        @cond AlertLevel level;
        GeoPos pos;
        char msg[64];
        @cond string<32> zone;
        @optional string<64> note;
    };
};
)idl"));
        assert(reg_b.compute_type_hash("DynMod::RuntimeAlert") == reg_hash);

        DSS::DssDomainShmStore store_b(dom_id, 4 * 1024 * 1024, reg_b);
        assert(store_b.register_topic_type("AlertTopic", "DynMod::RuntimeAlert"));
        assert(reg_b.is_type_frozen("DynMod::RuntimeAlert"));

        auto b_matches = store_b.find_by_cond("AlertTopic", "DynMod::RuntimeAlert", "zone", "SEC_1");
        assert(b_matches.size() == 1);
        assert((*b_matches[0])["alert_id"].to_int() == 7001);
        assert((*b_matches[0])["level"] == "CRIT");
        assert((*b_matches[0])["msg"].str() == "reactor_hot");
        assert((*b_matches[0])["pos"]["lat"].to_double() == 37.5);
        assert(b_matches[0]->is_optional_present("note") && (*b_matches[0])["note"].str() == "check coolant");

        // Equivalent XML schema must share the same topic and wire representation.
        DSS::CTypeRegistry reg_xml;
        assert(reg_xml.load_xml_string(R"xml(
<types><module name="DynMod">
  <enum name="AlertLevel"><enumerator name="INFO" value="0"/><enumerator name="WARN" value="1"/><enumerator name="CRIT" value="2"/></enum>
  <typedef name="Guid16" type="octet" arrayDimensions="16"/>
  <struct name="GeoPos"><member name="lat" type="double"/><member name="lon" type="double"/></struct>
  <struct name="RuntimeAlert">
    <member name="alert_id" type="long" key="true"/>
    <member name="guid" type="nonBasic" nonBasicTypeName="DynMod::Guid16"/>
    <member name="level" type="nonBasic" nonBasicTypeName="DynMod::AlertLevel"><annotate name="cond"/></member>
    <member name="pos" type="nonBasic" nonBasicTypeName="DynMod::GeoPos"/>
    <member name="msg" type="char" arrayDimensions="64"/>
    <member name="zone" type="string" stringMaxLength="32"><annotate name="cond"/></member>
    <member name="note" type="string" stringMaxLength="64" optional="true"/>
  </struct>
</module></types>
)xml"));
        assert(reg_xml.compute_type_hash("DynMod::RuntimeAlert") == reg_hash);
        DSS::DssDomainShmStore store_xml(dom_id, 4 * 1024 * 1024, reg_xml);
        assert(store_xml.register_topic_type("AlertTopic", "DynMod::RuntimeAlert"));
        auto x = store_xml.find_by_cond("AlertTopic", "DynMod::RuntimeAlert", "zone", "SEC_1");
        assert(x.size() == 1);
        assert(x[0]->to_cdr_buffer() == a_inst->to_cdr_buffer());
        assert(b_matches[0]->to_cdr_buffer() == a_inst->to_cdr_buffer());
        (*x[0])["pos"]["lat"] = 38.25;
        assert(!store_xml.upsert("AlertTopic", *x[0]).empty());
        auto updated = store_a.find_by_key("AlertTopic", *a_inst);
        assert(updated && (*updated)["pos"]["lat"].to_double() == 38.25);
        std::cout << " * [PASS] Code/IDL/XML schema and bidirectional SHM parity!\n";

        DSS::CTypeRegistry reg_c;
        assert(reg_c.load_idl_string(R"idl(
module DynMod {
    enum AlertLevel { INFO = 0, WARN = 1, CRIT = 2 };
    typedef octet Guid16[16];
    struct GeoPos { double lat; double lon; };
    struct RuntimeAlert {
        @key long alert_id;
        Guid16 guid;
        @cond AlertLevel level;
        GeoPos pos;
        char msg[64];
        @cond string<32> zone;
        @optional string<64> note;
        long unexpected_extra_field;
    };
};
)idl"));
        assert(reg_c.compute_type_hash("DynMod::RuntimeAlert") != reg_hash);

        DSS::DssDomainShmStore store_c(dom_id, 4 * 1024 * 1024, reg_c);
        assert(!store_c.register_topic_type("AlertTopic", "DynMod::RuntimeAlert"));
        auto c_inst = DSS::CDynamicInstance::create(reg_c, "DynMod::RuntimeAlert");
        assert(c_inst != nullptr);
        (*c_inst)["alert_id"] = 7001;
        assert(store_c.upsert("AlertTopic", *c_inst).empty());
        assert(store_c.find_by_key("AlertTopic", *c_inst) == nullptr);
        assert(store_c.find_by_cond("AlertTopic", "DynMod::RuntimeAlert", "zone", "SEC_1").empty());
        assert(store_c.get_all("AlertTopic", "DynMod::RuntimeAlert").empty());

        DSS::DssDomainShmStore::remove_segment(dom_id);
        std::cout << " * [PASS] Pre-registration editing, recursive freeze, IDL<->Code hash parity & SHM mismatch rejection verified!\n";
    }

    // Golden bytes: alignment is relative to the encapsulated body.
    {
        DSS::CTypeRegistry cdr_reg;
        assert(cdr_reg.define_struct("CdrProbe")
            .add_field("id", DSS::FieldKind::INT32)
            .add_field("value", DSS::FieldKind::FLOAT64).ok());
        auto a=DSS::CDynamicInstance::create(cdr_reg,"CdrProbe");
        auto b=DSS::CDynamicInstance::create(cdr_reg,"CdrProbe");
        assert(a && b);
        (*a)["id"]=0x01020304;
        (*a)["value"]=1.0;
        const std::vector<uint8_t> golden1={0,1,0,0,4,3,2,1,0,0,0,0,0,0,0,0,0,0,0xf0,0x3f};
        const std::vector<uint8_t> golden2={0,7,0,0,4,3,2,1,0,0,0,0,0,0,0xf0,0x3f};
        assert(a->to_cdr_buffer()==golden1);
        assert(a->to_cdr_buffer(DSS::CdrVersion::XCDR1)==golden1);
        assert(a->to_cdr_buffer(DSS::CdrVersion::XCDR2)==golden2);
        assert(b->from_cdr_buffer(golden2));
        assert(b->to_cdr_buffer()==golden1);
        auto truncated=golden2;
        truncated.pop_back();
        assert(!b->from_cdr_buffer(truncated));
        assert(b->to_cdr_buffer()==golden1);
        assert(cdr_reg.define_struct("Unsupported")
            .add_field("optional",DSS::FieldKind::INT32,false,false,true).ok());
        auto unsupported=DSS::CDynamicInstance::create(cdr_reg,"Unsupported");
        assert(unsupported && unsupported->to_cdr_buffer(DSS::CdrVersion::XCDR2).empty());
        std::cout<<" * [PASS] XCDR1 ABI path and scalar PLAIN_CDR2 golden buffers\n";
    }

    {
        DSS::CTypeRegistry reg;
        assert(reg.load_idl_string("struct InnerCdr { double value; }; struct CollectionCdr { long id; double arr[2]; sequence<double,4> seq; InnerCdr inner; };"));
        auto a=DSS::CDynamicInstance::create(reg,"CollectionCdr");
        auto b=DSS::CDynamicInstance::create(reg,"CollectionCdr");
        assert(a && b);
        (*a)["id"]=7;
        (*a)["arr"][0]=1.0;
        (*a)["arr"][1]=2.0;
        (*a)["inner"]["value"]=3.0;
        const std::vector<uint8_t> golden={0,7,0,0,7,0,0,0,
            0,0,0,0,0,0,0xf0,0x3f,0,0,0,0,0,0,0,0x40,
            0,0,0,0,0,0,0,0,0,0,8,0x40};
        assert(a->to_cdr_buffer(DSS::CdrVersion::XCDR2)==golden);
        assert(b->from_cdr_buffer(golden));
        assert(b->to_cdr_buffer()==a->to_cdr_buffer());
        auto bad=golden; bad.pop_back();
        assert(!b->from_cdr_buffer(bad));
        assert(b->to_cdr_buffer()==a->to_cdr_buffer());
        std::cout<<" * [PASS] PLAIN_CDR2 primitive array, empty sequence and nested struct golden buffer\n";
    }

    if (argc > 1 && std::string(argv[1]) == "--keep-shm") {
        std::cout << "\n[C++ Writer] Keeping domain_0_sm in shared memory for Python/C# cross-process verification.\n";
        return 0;
    }

    if (argc > 1 && std::string(argv[1]) == "--verify-python") {
        std::cout << "\n [7] Verifying Records Updated & Inserted by Python Process:\n";
        assert(shm_store.count(topic) == 2);
        auto updated_rec = shm_store.find_by_key(topic, *key_probe);
        assert(updated_rec != nullptr);
        assert((*updated_rec)["warnings"] == "UPDATED_BY_PYTHON_CLIENT");
        assert((*updated_rec)["childObjectiveIDs"].size() == 4);
        assert((*updated_rec)["childObjectiveIDs"][3][0] == 0xEE);

        auto completed_list = shm_store.find_by_cond(topic, topic, "state", "COMPLETED");
        assert(completed_list.size() == 1);
        assert((*completed_list[0])["objectiveDetailedStatus"] == "CREATED_IN_PYTHON");
        assert((*completed_list[0])["childObjectiveIDs"].size() == 2);
        assert((*completed_list[0])["route"].size() == 2);
        assert((*completed_list[0])["route"][1]["latitude"] == 38.0);
        std::cout << " * [C++ PASS] Verified Python updates & newly inserted record in shared memory!\n";
    }

    DSS::DssDomainShmStore::remove_segment(0);
    std::cout << "\n[ALL AUTOMATED VERIFICATION TESTS PASSED 100%!]\n";
    return 0;
}
