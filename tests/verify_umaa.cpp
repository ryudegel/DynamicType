#include "CTypeRegistry.h"
#include "CDynamicInstance.h"
#include <chrono>
#include <iostream>
#include <algorithm>

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        DSS::CTypeRegistry reg(argv[1], false);
        const auto start = std::chrono::steady_clock::now();
        const auto files = reg.load();
        const auto ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        std::cout << "loaded_files=" << files << ",types=" << reg.all_types().size()
                  << ",load_ms=" << ms << '\n';
        std::vector<std::string> names;
        for (const auto& entry : reg.all_types())
            if (entry.second.category == DSS::TypeDescriptor::Category::STRUCT)
                names.push_back(entry.first);
        std::sort(names.begin(), names.end());
        size_t passed = 0, failed = 0;
        for (const auto& name : names) {
            try {
                auto a = DSS::CDynamicInstance::create(reg, name);
                auto b = DSS::CDynamicInstance::create(reg, name);
                if (!a || !b) throw std::runtime_error("create");
                auto bytes = a->to_cdr_buffer();
                if (bytes.size() < 4 || !b->from_cdr_buffer(bytes) ||
                    b->to_cdr_buffer() != bytes) throw std::runtime_error("roundtrip");
                ++passed;
            } catch (const std::exception& e) {
                ++failed;
                std::cerr << name << ": " << e.what() << '\n';
            }
        }
        std::cout << "structs=" << names.size() << ",passed=" << passed
                  << ",failed=" << failed << '\n';
        return files && passed && !failed ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
