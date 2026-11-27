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
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>

#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

namespace fs = std::filesystem;

void generate_large_umaa_xml_dataset(const fs::path& dir, int num_files) {
    if (fs::exists(dir)) fs::remove_all(dir);
    fs::create_directories(dir);

    // Common header content often inlined or included across UMAA XML files
    std::ostringstream common_xml;
    common_xml << "  <module name=\"UMAA\">\n"
               << "    <module name=\"Common\">\n"
               << "      <const name=\"GUID_LEN\" type=\"int32\" value=\"(16)\"/>\n"
               << "      <typedef name=\"NumericGUID\" type=\"byte\" arrayDimensions=\"(UMAA::Common::GUID_LEN)\"/>\n"
               << "      <typedef name=\"StringShort\" type=\"string\" stringMaxLength=\"(64)\"/>\n";
    for (int c = 0; c < 30; ++c) {
        common_xml << "      <const name=\"CONST_VAL_" << c << "\" type=\"int32\" value=\"(" << (c + 10) << ")\"/>\n";
        common_xml << "      <enum name=\"CommonEnum_" << c << "\">\n"
                   << "        <enumerator name=\"ENUM_" << c << "_A\" value=\"(0)\"/>\n"
                   << "        <enumerator name=\"ENUM_" << c << "_B\" value=\"(1)\"/>\n"
                   << "      </enum>\n";
        common_xml << "      <struct name=\"CommonStruct_" << c << "\">\n"
                   << "        <member name=\"id\" type=\"nonBasic\" nonBasicTypeName=\"UMAA::Common::NumericGUID\" key=\"true\"/>\n"
                   << "        <member name=\"val\" type=\"double\"/>\n"
                   << "      </struct>\n";
    }
    common_xml << "    </module>\n  </module>\n";
    std::string common_str = common_xml.str();

    for (int i = 0; i < num_files; ++i) {
        std::ofstream ofs(dir / ("UMAA_Topic_" + std::to_string(i) + ".xml"));
        ofs << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<types>\n";
        ofs << "  <include file=\"UMAA_Topic_0.xml\"/>\n";
        ofs << common_str; // Simulate rtiddsgen inlined common types + unique types per file
        ofs << "  <module name=\"UMAA\">\n    <module name=\"SA\">\n      <module name=\"Mod_" << i << "\">\n";
        ofs << "        <union name=\"Variant_" << i << "\">\n"
            << "          <discriminator type=\"nonBasic\" nonBasicTypeName=\"CommonEnum_0\"/>\n"
            << "          <case>\n"
            << "            <caseDiscriminator value=\"(UMAA::Common::ENUM_0_A)\"/>\n"
            << "            <member name=\"branchA\" type=\"nonBasic\" nonBasicTypeName=\"CommonStruct_0\"/>\n"
            << "          </case>\n"
            << "          <case>\n"
            << "            <caseDiscriminator value=\"(UMAA::Common::ENUM_0_B)\"/>\n"
            << "            <member name=\"branchB\" type=\"double\"/>\n"
            << "          </case>\n"
            << "        </union>\n";
        ofs << "        <struct name=\"ReportType_" << i << "\" baseType=\"CommonStruct_0\">\n"
            << "          <member name=\"source\" type=\"nonBasic\" nonBasicTypeName=\"CommonStruct_1\" key=\"true\"/>\n"
            << "          <member name=\"optStatus\" type=\"nonBasic\" nonBasicTypeName=\"StringShort\" optional=\"true\"/>\n"
            << "          <member name=\"variantField\" type=\"nonBasic\" nonBasicTypeName=\"Variant_" << i << "\"/>\n"
            << "          <member name=\"items\" type=\"nonBasic\" nonBasicTypeName=\"CommonStruct_2\" sequenceMaxLength=\"(CONST_VAL_5)\"/>\n"
            << "        </struct>\n";
        ofs << "      </module>\n    </module>\n  </module>\n</types>\n";
    }
}

int main() {
    const fs::path bench_dir = "./bench_umaa_xml";
    generate_large_umaa_xml_dataset(bench_dir, 300);

    auto t0 = std::chrono::high_resolution_clock::now();
    DSS::CTypeRegistry reg(bench_dir);
    size_t cnt = reg.load();
    auto t1 = std::chrono::high_resolution_clock::now();

    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    std::cout << "[Before Optimization] Loaded " << cnt << " files (" << reg.all_types().size()
              << " unique types) in " << ms << " ms\n";
    return 0;
}
