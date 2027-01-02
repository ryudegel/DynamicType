// Run against the original fixture before adding test-only carrier types.
// No store, IPC, DDS runtime or generated type code is needed here.
#include "sample.hpp"
#include <iostream>
#include <set>

namespace {
using Category = DSS::TypeDescriptor::Category;
using Registry = DSS::CTypeRegistry;

void check(bool ok, const std::string& detail) {
    if (!ok) { throw std::runtime_error(detail); }
}

void check_files(const Registry& bulk, const std::filesystem::path& root) {
    std::set<std::string> covered;
    std::size_t files{};
    std::size_t checks{};
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        if (entry.path().extension() != ".idl") { continue; }
        Registry single{entry.path(), false};
        check(single.load() > 0U && !single.all_types().empty(), entry.path().string());
        ++files;
        for (const auto& pair : single.all_types()) {
            const auto& name = pair.first;
            check(bulk.all_types().count(name) == 1U &&
                  bulk.compute_type_hash(name) == single.compute_type_hash(name), name);
            covered.insert(name);
            ++checks;
        }
    }
    check(files == 594U && covered.size() == bulk.all_types().size(), "include coverage");
    std::cout << files << " individual IDLs, " << checks << " matching schema hashes\n";
}

void check_values(const Registry& bulk) {
    std::size_t rows{};
    std::size_t branches{};
    for (const auto& pair : bulk.all_types()) {
        const auto& type = pair.second;
        if (type.category != Category::STRUCT && type.category != Category::UNION) { continue; }
        ++rows;
        const bool is_union = type.category == Category::UNION;
        const auto count = is_union ? type.resolved_members.size() : 2U;
        if (is_union) { branches += count; }
        for (unsigned seed{0U}; seed <= count; ++seed) {
            const auto& name = pair.first;
            auto value = seed == 0U ? DSS::CDynamicInstance::create(bulk, name)
                                    : uma_test::sample(bulk, name, 1U, seed);
            check(value != nullptr, name);
            if (is_union && seed > 0U) {
                const auto& arm = type.resolved_members.at(seed - 1U);
                const auto label = arm.case_discriminators.at(0U);
                const auto* selected = type.find_union_member_by_disc(label);
                check(selected && selected->name == arm.name && value->get_as_int64("_d") == label, name);
            }
            for (const auto profile : {DSS::CdrProfile::DssLegacy, DSS::CdrProfile::Xcdr1Final}) {
                const auto frame = value->to_cdr_buffer(profile);
                auto output = DSS::CDynamicInstance::create(bulk, name);
                check(output && !frame.empty() && frame.size() == value->calculate_cdr_size(profile) &&
                      output->from_cdr_buffer(frame, profile) && output->to_cdr_buffer(profile) == frame &&
                      output->extract_composite_key_bytes() == value->extract_composite_key_bytes(), name);
            }
        }
    }
    check(rows == 622U && branches == 64U, "row or union coverage");
    std::cout << rows << " dynamic types, " << branches << " union arms, both profiles passed\n";
}
}

int main(int argc, char** argv) try {
    if (argc != 2) { return 2; }
    const auto root = std::filesystem::absolute(argv[1]);
    Registry bulk{root, false};
    check(bulk.load() == 594U && bulk.all_types().size() == 858U, "bulk registry");
    check_values(bulk);
    check_files(bulk, root);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
