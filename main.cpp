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

#include <fstream>
#include <iostream>

#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

void prepare_sample_schemas_if_missing(const std::filesystem::path& xml_dir, const std::filesystem::path& idl_dir) {
    std::filesystem::create_directories(xml_dir);
    std::filesystem::create_directories(idl_dir);

    auto xml1 = xml_dir / "Common_IdentifierType.xml";
    auto xml2 = xml_dir / "GlobalPoseStatusReportType.xml";
    if (!std::filesystem::exists(xml1) || !std::filesystem::exists(xml2)) {
        std::ofstream ofs1(xml1);
        ofs1 << R"xml(<?xml version="1.0" encoding="UTF-8"?>
<types xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance">
  <module name="UMAA">
    <module name="Common">
      <const name="GUID_LEN" type="int32" value="16"/>
      <typedef name="NumericGUID" type="byte" arrayDimensions="UMAA::Common::GUID_LEN"/>
      <typedef name="StringShort" type="string" stringMaxLength="64"/>
      <module name="Measurement">
        <struct name="DateTime">
          <member name="seconds" type="int64"/>
          <member name="nanoseconds" type="uint32"/>
        </struct>
      </module>
      <struct name="IdentifierType">
        <member name="id" type="nonBasic" nonBasicTypeName="UMAA::Common::NumericGUID" key="true"/>
        <member name="type" type="nonBasic" nonBasicTypeName="UMAA::Common::NumericGUID" key="true"/>
      </struct>
    </module>
  </module>
</types>
)xml";

        std::ofstream ofs2(xml2);
        ofs2 << R"xml(<?xml version="1.0" encoding="UTF-8"?>
<types xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance">
  <include file="Common_IdentifierType.xml"/>
  <module name="UMAA">
    <module name="SA">
      <module name="GlobalPoseStatus">
        <enum name="NavigationModeEnum">
          <enumerator name="MANUAL" value="0"/>
          <enumerator name="AUTONOMOUS" value="1"/>
          <enumerator name="STATION_KEEPING" value="2"/>
        </enum>
        <struct name="WaypointNode">
          <member name="latitude" type="double"/>
          <member name="longitude" type="double"/>
        </struct>
        <struct name="BaseReportType">
          <member name="timeStamp" type="nonBasic" nonBasicTypeName="UMAA::Common::Measurement::DateTime"/>
        </struct>
        <struct name="GlobalPoseStatusReportType" baseType="UMAA::SA::GlobalPoseStatus::BaseReportType">
          <member name="source" type="nonBasic" nonBasicTypeName="UMAA::Common::IdentifierType" key="true"/>
          <member name="subsystemId" type="int32" key="true"/>
          <member name="navMode" type="nonBasic" nonBasicTypeName="UMAA::SA::GlobalPoseStatus::NavigationModeEnum">
            <annotate name="cond"/>
          </member>
          <member name="vesselTag" type="nonBasic" nonBasicTypeName="UMAA::Common::StringShort">
            <annotate name="cond"/>
          </member>
          <member name="depth" type="double"/>
          <member name="route" type="nonBasic" nonBasicTypeName="UMAA::SA::GlobalPoseStatus::WaypointNode" sequenceMaxLength="16"/>
        </struct>
      </module>
    </module>
  </module>
</types>
)xml";
    }

    auto idl1 = idl_dir / "Common_IdentifierType.idl";
    auto idl2 = idl_dir / "GlobalPoseStatusReportType.idl";
    if (!std::filesystem::exists(idl1) || !std::filesystem::exists(idl2)) {
        std::ofstream ofs_idl1(idl1);
        ofs_idl1 << R"idl(
module UMAA {
  module Common {
    const long GUID_LEN = 16;
    typedef octet NumericGUID[UMAA::Common::GUID_LEN];
    typedef string<64> StringShort;

    module Measurement {
      struct DateTime {
        long long seconds;
        unsigned long nanoseconds;
      };
    };

    struct IdentifierType {
      @key UMAA::Common::NumericGUID id;
      @key UMAA::Common::NumericGUID type;
    };
  };
};
)idl";

        std::ofstream ofs_idl2(idl2);
        ofs_idl2 << R"idl(
#include "Common_IdentifierType.idl"

module UMAA {
  module SA {
    module GlobalPoseStatus {
      enum NavigationModeEnum {
        MANUAL,
        AUTONOMOUS,
        STATION_KEEPING
      };

      struct WaypointNode {
        double latitude;
        double longitude;
      };

      struct BaseReportType {
        UMAA::Common::Measurement::DateTime timeStamp;
      };

      struct GlobalPoseStatusReportType : UMAA::SA::GlobalPoseStatus::BaseReportType {
        @key UMAA::Common::IdentifierType source;
        @key long subsystemId;
        @cond UMAA::SA::GlobalPoseStatus::NavigationModeEnum navMode;
        @cond UMAA::Common::StringShort vesselTag;
        double depth;
        sequence<UMAA::SA::GlobalPoseStatus::WaypointNode, 16> route;
      };
    };
  };
};
)idl";
    }
}

int main(int argc, char* argv[]) {
    try {
        const int domain_id = 0;
        const uint16_t AGENT_PORT = 25003;
        std::string topic_name = "UMAA::SA::GlobalPoseStatus::GlobalPoseStatusReportType";

        prepare_sample_schemas_if_missing("./mock_xml", "./mock_idl");

        std::filesystem::path input_path = (argc > 1) ? argv[1] : "./mock_idl/GlobalPoseStatusReportType.idl";

        std::cout << "====================================================================\n";
        std::cout << " [DSS Generic Type Registry: Loading Path -> " << input_path << "]\n";
        std::cout << "====================================================================\n";

        DSS::CTypeRegistry registry(input_path);
        size_t loaded_files = registry.load();

        std::cout << " * Loaded Files Count : " << loaded_files << "\n";
        std::cout << " * Total Parsed Types : " << registry.all_types().size() << "\n";

        if (!registry.get_type(topic_name)) {
            for (const auto& [name, td] : registry.all_types()) {
                if (td.category == DSS::TypeDescriptor::Category::STRUCT && !td.members.empty()) {
                    topic_name = name;
                    break;
                }
            }
        }
        std::cout << " * Active Target Type : " << topic_name << "\n\n";

        DSS::DssDomainShmStore domain_store(domain_id, 10 * 1024 * 1024, registry);
        domain_store.ensure_topic(topic_name);

        DSS::DssUdpNode app_sender_udp(0);
        DSS::DssUdpNode app_receiver_udp(0);
        DSS::DssAgentBroker dss_agent(AGENT_PORT, domain_store, registry);

        auto schema_guide_inst = DSS::CDynamicInstance::create(registry, topic_name);

        if (domain_store.count(topic_name) == 0 &&
            topic_name == "UMAA::SA::GlobalPoseStatus::GlobalPoseStatusReportType") {
            for (int i = 1; i <= 3; ++i) {
                auto inst = DSS::CDynamicInstance::create(registry, topic_name);
                (*inst)["timeStamp.seconds"]     = 1700000000 + i;
                (*inst)["timeStamp.nanoseconds"] = 500 * i;
                (*inst)["source.id"]             = i;
                (*inst)["source.type"]           = "0xAA";
                (*inst)["subsystemId"]           = 100 + i;
                (*inst)["navMode"]               = (i <= 2) ? "AUTONOMOUS" : "MANUAL";
                (*inst)["vesselTag"]             = (i <= 2) ? "ALPHA_FLEET" : "MANUAL_BOAT";
                (*inst)["depth"]                 = 15.5 * i;
                (*inst)["route[0].latitude"]     = 35.0 + i;
                (*inst)["route[0].longitude"]    = 129.0 + i;

                domain_store.upsert(topic_name, *inst);
            }
            std::cout << "[Init] Initialized 3 sample records in shared memory (" << domain_store.domain_shm_name() << ").\n";
        }

        while (true) {
            std::cout << "\n======================== [DSS Menu] ========================\n";
            std::cout << " 1. Upsert record (No-casting set & CDR size check)\n";
            std::cout << " 2. Find by @key (Primary Key lookup)\n";
            std::cout << " 3. Find by @cond (Secondary Index lookup)\n";
            std::cout << " 4. Print schema field list (" << topic_name << ")\n";
            std::cout << " 5. Inspect field type info\n";
            std::cout << " 6. Print all records in SHM (Count: " << domain_store.count(topic_name) << ")\n";
            std::cout << " 7. Load another XML/IDL file or folder at runtime\n";
            std::cout << " 0. Exit\n";
            std::cout << "=============================================================\n";
            std::cout << "Select >> ";

            int menu = -1;
            if (!(std::cin >> menu) || menu == 0) break;

            if (menu == 1) {
                auto inst = DSS::CDynamicInstance::create(registry, topic_name);
                std::cout << "\n -> Enter field path and value ('done' to finish):\n";
                while (true) {
                    std::string fpath, fval;
                    std::cout << "   Field >> ";
                    std::cin >> fpath;
                    if (fpath == "done" || fpath == "DONE") break;
                    std::cout << "   Value >> ";
                    std::cin >> fval;

                    try {
                        (*inst)[fpath] = fval;
                        std::cout << "     [OK] " << fpath << " = " << fval
                                  << " (Type: " << inst->get(fpath).type_name() << ")\n";
                    } catch (const std::exception& e) {
                        std::cout << "     [Error] " << e.what() << "\n";
                    }
                }

                size_t cdr_size = 0;
                std::vector<uint8_t> cdr_bytes = inst->to_cdr_buffer(cdr_size);
                domain_store.upsert(topic_name, *inst);

                std::cout << "\n [Success] Saved to SHM! Final CDR Size: " << cdr_size << " bytes\n";
                inst->print_all_values();

                DSS::UdpIpcFrame frame{topic_name, inst->extract_composite_key_bytes(), cdr_bytes};
                app_sender_udp.send_cdr_frame(app_receiver_udp.port(), frame);
                dss_agent.publish_raw_cdr_to_dds(topic_name, cdr_bytes);

            } else if (menu == 2) {
                auto probe = DSS::CDynamicInstance::create(registry, topic_name);
                std::cout << " -> Enter @key fields ('done' to search):\n";
                for (size_t idx : probe->schema->key_member_indices) {
                    std::cout << "    * Key Field: " << probe->schema->members[idx].name << "\n";
                }
                while (true) {
                    std::string kpath, kval;
                    std::cout << "   Key Field (or 'done') >> ";
                    std::cin >> kpath;
                    if (kpath == "done" || kpath == "DONE") break;
                    std::cout << "   Key Value >> ";
                    std::cin >> kval;
                    try { (*probe)[kpath] = kval; } catch (const std::exception& e) { std::cout << e.what() << "\n"; }
                }

                auto found = domain_store.find_by_key(topic_name, *probe);
                if (found) {
                    std::cout << "\n [Found]:\n";
                    found->print_all_values();
                } else {
                    std::cout << "\n [Not Found]\n";
                }

            } else if (menu == 3) {
                std::string cond_field, cond_val;
                std::cout << " -> Cond Field >> "; std::cin >> cond_field;
                std::cout << " -> Cond Value >> "; std::cin >> cond_val;

                try {
                    auto matches = domain_store.find_by_cond(topic_name, topic_name, cond_field, cond_val);
                    std::cout << "\n [Matched Records: " << matches.size() << "]\n";
                    for (const auto& m : matches) m->print_all_values();
                } catch (const std::exception& e) {
                    std::cout << "\n [Error] " << e.what() << "\n";
                }

            } else if (menu == 4) {
                schema_guide_inst->print_field_names();

            } else if (menu == 5) {
                std::string target_field;
                std::cout << " -> Field path to inspect >> "; std::cin >> target_field;
                schema_guide_inst->print_field_type_info(target_field);

            } else if (menu == 6) {
                auto all_recs = domain_store.get_all(topic_name, topic_name);
                std::cout << "\n [All Records: " << all_recs.size() << "]\n";
                for (const auto& inst : all_recs) inst->print_all_values();

            } else if (menu == 7) {
                std::string new_path;
                std::cout << " -> Enter XML/IDL file path or directory path >> ";
                std::cin >> new_path;
                size_t cnt = registry.load_from_path(new_path);
                std::cout << " -> Loaded " << cnt << " files. Total registered types: " << registry.all_types().size() << "\n";
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "\n[Fatal Error] " << e.what() << "\n";
        return 1;
    }
    return 0;
}
