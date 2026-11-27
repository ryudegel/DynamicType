import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dss_client import DdsTypeRegistry, DynamicInstance, DssDomainShmStore

XML_PART_1 = """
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
"""

XML_PART_2 = """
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
"""

def main():
    print("====================================================================")
    print(" [Python Client] Attaching to Shared Memory (domain_0_sm)")
    print("====================================================================")
    reg = DdsTypeRegistry()
    assert reg.load_xml_string(XML_PART_1)
    assert reg.load_xml_string(XML_PART_2)

    topic = "UMAA::MM::ObjectiveExecutorControl::ObjectiveExecutionStatusReportType"
    store = DssDomainShmStore(domain_id=0, shm_size=10 * 1024 * 1024, registry=reg)

    # 1. Verify record count written by C++ process
    cnt = store.count(topic)
    print(f" * [Python] Current record count in SHM '{topic}': {cnt}")
    assert cnt == 1

    # 2. Query C++ record via @cond ("state" == "ACTIVE")
    matches = store.find_by_cond(topic, topic, "state", "ACTIVE")
    assert len(matches) == 1
    cpp_rec = matches[0]

    assert int(cpp_rec["timeStamp.seconds"]) == 1700009999
    assert int(cpp_rec["timeStamp.nanoseconds"]) == 123456
    assert cpp_rec["state"] == "ACTIVE"
    assert cpp_rec["state"] == 1
    assert cpp_rec["objectiveDetailedStatus"] == "MISSION_IN_PROGRESS"
    assert cpp_rec["warnings"] == "LOW_BATTERY_WARNING"
    assert cpp_rec["source.id"] == [0x01, 0x02, 0x03, 0x04, 0x05, 0x06]
    assert len(cpp_rec["childObjectiveIDs"]) == 3
    for i in range(len(cpp_rec["childObjectiveIDs"])):
        assert cpp_rec["childObjectiveIDs"][i] == [0xD0 + i, 0x01, 0x02, 0x03]
    assert len(cpp_rec["route"]) == 3
    for i in range(len(cpp_rec["route"])):
        assert float(cpp_rec["route"][i]["latitude"]) == 35.5 + i
        assert float(cpp_rec["route"][i]["longitude"]) == 129.5 + i
    print(" * [Python PASS] Read & verified C++ record via @cond ('state' == 'ACTIVE')!")

    # 3. Query C++ record via @key composite lookup
    probe = reg.create_instance(topic)
    for j in range(16):
        probe["missionID"][j] = 0xA0 + j
    probe["source.id"] = [0x01, 0x02, 0x03, 0x04, 0x05, 0x06]
    probe["source.parentID"] = [0x99, 0x88, 0x77, 0x66]
    probe["specializationID"] = [0x10, 0x20, 0x30, 0x40]
    probe["taskID"] = "{0x55, 0x66, 0x77}"

    found_pk = store.find_by_key(topic, probe)
    assert found_pk is not None
    assert found_pk["objectiveDetailedStatus"] == "MISSION_IN_PROGRESS"
    print(" * [Python PASS] Read & verified C++ record via @key composite lookup!")

    # 4. Test Policy A validation in Python
    assert found_pk.set("warnings", "X" * 5000) is False
    assert found_pk["warnings"] == "LOW_BATTERY_WARNING"
    assert found_pk.set("missionID", [0xFF] * 20) is False
    assert found_pk.set("childObjectiveIDs[256]", [0x01, 0x02]) is False
    assert found_pk.set("route[16].latitude", 99.0) is False
    print(" * [Python PASS] Policy A upper-bound rejection verified in Python!")

    # 5. Update the existing C++ record from Python & Upsert back to SHM
    found_pk["warnings"] = "UPDATED_BY_PYTHON_CLIENT"
    found_pk["childObjectiveIDs"][3] = [0xEE, 0xFF, 0x11, 0x22]
    store.upsert(topic, found_pk)
    print(" * [Python PASS] Updated existing C++ record in SHM from Python!")

    # 6. Insert a brand-new 2nd record from Python
    py_inst = reg.create_instance(topic)
    py_inst["timeStamp.seconds"] = 1700010000
    py_inst["timeStamp.nanoseconds"] = 999999
    py_inst["source.id"] = [0xAA, 0xBB, 0xCC, 0xDD]
    py_inst["source.parentID"] = [0x01, 0x01, 0x01, 0x01]
    py_inst["missionID"] = [0x77, 0x88, 0x99, 0xAA]
    py_inst["specializationID"] = [0x11, 0x22, 0x33, 0x44]
    py_inst["taskID"] = [0x55, 0x44, 0x33, 0x22]
    py_inst["state"] = "COMPLETED"
    py_inst["objectiveDetailedStatus"] = "CREATED_IN_PYTHON"
    py_inst["warnings"] = "NONE"
    for i in range(2):
        py_inst["childObjectiveIDs"][i] = [0xB0 + i, 0x10, 0x20]
        py_inst["route"][i]["latitude"] = 37.0 + i
        py_inst["route"][i]["longitude"] = 131.0 + i

    store.upsert(topic, py_inst)
    assert store.count(topic) == 2
    print(" * [Python PASS] Inserted 2nd record ('COMPLETED') into SHM! Total count =", store.count(topic))
    py_inst.print_all_values()

if __name__ == "__main__":
    main()
