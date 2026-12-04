#include "CTypeRegistry.h"
#include "CDynamicInstance.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
struct Cleanup {
    fs::path path;
    ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); }
};
int main() {
    try {
        const auto root = fs::temp_directory_path() /
            ("dss_parser_" + std::to_string(Clock::now().time_since_epoch().count()));
        if (!fs::create_directory(root)) return 2;
        Cleanup cleanup{root};
        for (const std::string format : {"idl", "xml"}) {
            const auto dir = root / format;
            fs::create_directory(dir);
            constexpr size_t count = 100;
            for (size_t i=0; i<count; ++i) {
                const auto name = "Sample" + std::to_string(i);
                std::ofstream f(dir / (name + "." + format));
                if (format == "idl")
                    f << "struct " << name << " { long id; double value; string<64> label; };";
                else
                    f << "<types><struct name=\"" << name << "\"><member name=\"id\" type=\"int32\"/>"
                         "<member name=\"value\" type=\"double\"/><member name=\"label\" type=\"string\" stringMaxLength=\"64\"/></struct></types>";
                f.close();
                if (!f) throw std::runtime_error("fixture write failed");
            }
            std::vector<uint64_t> hashes;
            std::vector<std::vector<uint8_t>> buffers;
            for (int pass=0; pass<4; ++pass) {
                const auto mode = pass==0 ? DSS::CacheValidationMode::DISABLED :
                    pass==3 ? DSS::CacheValidationMode::TRUST_CACHE : DSS::CacheValidationMode::FINGERPRINT;
                DSS::CTypeRegistry reg(dir, pass!=0, mode);
                const auto start=Clock::now();
                const auto loaded=reg.load();
                const auto ms=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
                if (loaded!=count || reg.all_types().size()!=count) throw std::runtime_error("schema count");
                if (pass==1 && !fs::is_regular_file(dir/".dds_type_registry.cache"))
                    throw std::runtime_error("cache not created");
                for (size_t i=0; i<count; ++i) {
                    const auto name="Sample"+std::to_string(i);
                    const auto* type=reg.get_type(name);
                    if (!type || type->members.size()!=3) throw std::runtime_error("schema members");
                    auto instance=DSS::CDynamicInstance::create(reg,name);
                    if (!instance) throw std::runtime_error("instance");
                    auto bytes=instance->to_cdr_buffer();
                    const auto hash=reg.compute_type_hash(name);
                    if (pass==0) { hashes.push_back(hash); buffers.push_back(bytes); }
                    else if (hash!=hashes[i] || bytes!=buffers[i]) throw std::runtime_error("cache mismatch");
                }
                const char* labels[]={"parse_no_cache","parse_and_save","fingerprint_reload","trust_reload"};
                std::cout<<"format="<<format<<",mode="<<labels[pass]<<",files="<<loaded<<",load_ms="<<ms<<'\n';
            }
        }
        // Preserve both file size and timestamp while changing the schema.
        for (const std::string format : {"idl", "xml"}) {
            const auto dir=root/format;
            const auto file=dir/("Sample0."+format);
            const auto stamp=fs::last_write_time(file);
            std::string content;
            { std::ifstream f(file, std::ios::binary);
              content.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()); }
            const auto pos=content.find("label");
            if (pos==std::string::npos) throw std::runtime_error("fixture label");
            content.replace(pos,5,"other");
            { std::ofstream f(file,std::ios::binary|std::ios::trunc); f<<content;
              f.close(); if (!f) throw std::runtime_error("fixture edit"); }
            fs::last_write_time(file,stamp);
            DSS::CTypeRegistry reg(dir,true,DSS::CacheValidationMode::FINGERPRINT);
            if (reg.load()!=100) throw std::runtime_error("reload count");
            const auto* type=reg.get_type("Sample0");
            if (!type || type->find_member_index("other")<0 || type->find_member_index("label")>=0)
                throw std::runtime_error("stale cache");
            std::cout<<"same_metadata_edit="<<format<<",passed=1\n";
        }
        const auto partial=root/"partial";
        fs::create_directory(partial);
        { std::ofstream f(partial/"valid.xml"); f<<"<types><struct name=\"Valid\"><member name=\"id\" type=\"int32\"/></struct></types>"; }
        { std::ofstream f(partial/"invalid.xml"); f<<"<unrecognized/>"; }
        DSS::CTypeRegistry reg(partial,true,DSS::CacheValidationMode::FINGERPRINT);
        if (reg.load()!=1 || !reg.get_type("Valid") || fs::exists(partial/".dds_type_registry.cache"))
            throw std::runtime_error("partial cache created");
        std::cout<<"partial_cache_rejected=1\n";
        return 0;
    } catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
}
