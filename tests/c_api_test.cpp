#include "dss_c_api.h"
#include "CShmRobustMutex.h"
#include "DssShmDataStore.h"

#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>

namespace {
void require(const bool test, const char* const message) {
    if (!test) {
        throw std::runtime_error{message};
    }
}

void check_registry_arguments(DssRegistryHandle registry) {
    require(dss_registry_create_struct(registry, "Matrix", nullptr) == 1, "create Matrix");
    const auto add = [registry](int kind, const std::uint32_t* dims, std::size_t count) {
        return dss_registry_add_member(registry, "Matrix", "m", kind, 0, 0, 0, 0, 0,
                                       dims, count, nullptr);
    };
    constexpr auto kind = static_cast<int>(DSS::FieldKind::INT32);
    const std::array<std::uint32_t, 2U> overflow{65536U, 65536U};
    const std::array<std::uint32_t, 2U> zero{8U, 0U};
    const std::array<std::uint32_t, 2U> valid{2U, 3U};
    require(add(kind, nullptr, 1U) == 0 && add(kind, overflow.data(), overflow.size()) == 0 &&
            add(kind, zero.data(), zero.size()) == 0 &&
            add(kind, valid.data(), std::numeric_limits<std::size_t>::max()) == 0 &&
            add(kind + 256, nullptr, 0U) == 0 && add(-1, nullptr, 0U) == 0, "invalid shape or kind");
    require(add(kind, valid.data(), valid.size()) == 1, "invalid input changed Matrix");
}

void check_member_flag_updates(DssRegistryHandle registry) {
    require(dss_registry_load_idl_string(registry,
        "struct Flags { @id(41) @key long value; long tail; };", ".") == 1, "parse key flags");
    const auto hash = [registry]() { return dss_registry_compute_type_hash(registry, "Flags"); };
    const auto set = [registry](int key, int cond, int optional) {
        return dss_registry_set_member_flags(registry, "Flags", "value", key, cond, optional);
    };
    // Compare the edited schema to a separately parsed declaration containing
    // the explicit member ID and its implicitly numbered successor.
    DSS::CTypeRegistry expected;
    require(expected.load_idl_string(
        "struct Flags { @id(41) @optional long value; long tail; };"), "parse optional flags");
    const auto as_optional = expected.compute_type_hash("Flags");
    const auto as_key = hash();
    require(as_key != 0U && as_optional != 0U && as_key != as_optional, "flag hashes");
    require(set(-1, 1, 1) == 0 && hash() == as_key, "invalid flags changed condition index");
    require(set(0, -1, 1) == 1 && hash() == as_optional, "key to optional lost member ID");
    require(set(1, -1, 0) == 1 && hash() == as_key, "optional to key lost member ID");
    require(dss_registry_freeze_type(registry, "Flags") == 1, "freeze flag test");
    require(set(0, 1, 1) == 0 && hash() == as_key, "changed frozen flags");
}

struct Domain final {
    const int id = 420000000 + static_cast<int>(DSS::CShmRobustMutex::current_pid() % 10000000);
    ~Domain() noexcept { dss_store_remove_segment(id); }
};
} // namespace

int main() try {
    const Domain domain{};
    constexpr std::size_t capacity{262144U};
    std::unique_ptr<DssRegistryOpaque, decltype(&dss_registry_destroy)> registry{
        dss_registry_create(".", 0), dss_registry_destroy};
    require(registry && dss_registry_load_idl_string(registry.get(),
        "struct Device { @key long id; @cond string<16> room; @cond long state; };", "."),
        "parse Device");
    check_registry_arguments(registry.get());
    check_member_flag_updates(registry.get());
    std::unique_ptr<DssStoreOpaque, decltype(&dss_store_destroy)> store{
        dss_store_create(domain.id, capacity, registry.get()), dss_store_destroy};
    std::unique_ptr<DssInstanceOpaque, decltype(&dss_instance_destroy)> row{
        dss_instance_create(registry.get(), "Device"), dss_instance_destroy};
    require(store && row, "create handles");
    require(dss_store_create(domain.id, capacity / 2U, registry.get()) == nullptr, "wrong size");
    DSS::DssDomainShmStore peer{domain.id, capacity};
    for (int i = 1; i <= 4; ++i) {
        require(dss_instance_set_int64(row.get(), "id", i) &&
                dss_instance_set_string(row.get(), "room", i < 3 ? "A" : "B") &&
                dss_instance_set_int64(row.get(), "state", i % 2) &&
                dss_store_upsert(store.get(), "T", row.get(), nullptr, 0U) > 0U, "write");
    }
    require(peer.count("T") == 4U, "C++ peer");
    std::array<DssInstanceHandle, 2U> matched{nullptr, row.get()};
    require(dss_store_find_by_cond_str(store.get(), "T", "Device", "room", "A",
            matched.data(), 1U) == 2U && matched.front() != nullptr && matched.back() == row.get(),
            "truncated matches or overwritten guard");
    std::unique_ptr<DssInstanceOpaque, decltype(&dss_instance_destroy)> snapshot{
        matched.front(), dss_instance_destroy};
    matched.front() = nullptr;
    require(dss_store_get_all(store.get(), "T", "Device", matched.data(), 0U) == 4U &&
            matched.front() == nullptr, "query-only handle output");
    const std::uint8_t byte{1U};
    require(dss_instance_from_cdr(row.get(), &byte, std::numeric_limits<std::size_t>::max()) == 0,
            "oversized input");
    registry.reset();
    require(dss_store_get_registered_topic_hash(store.get(), "T") != 0U, "early registry release");
    require(dss_store_find_by_cond_int(store.get(), "T", "Device", "state", 1, nullptr, 0U) == 2U,
            "read condition");
    require(dss_store_erase_by_cond_int(store.get(), "T", "Device", "state",
            std::numeric_limits<std::int64_t>::max()) == 0U, "range check");
    require(dss_store_erase_by_cond_str(store.get(), "T", "Device", "room", "A") == 2U &&
            dss_store_erase_by_cond_int(store.get(), "T", "Device", "state", 1) == 1U &&
            peer.count("T") == 1U, "secondary indexes");
    require(dss_store_erase_by_key(store.get(), "T", row.get()) == 1U && peer.count("T") == 0U,
            "remove by key");
    row.reset();
    store.reset();
    std::unique_ptr<DssInstanceOpaque, decltype(&dss_instance_destroy)> clone{
        dss_instance_clone(snapshot.get()), dss_instance_destroy};
    snapshot.reset();
    std::array<char, 3U> text{'X', 'X', 'Z'};
    require(clone && dss_instance_get_string(clone.get(), "room", text.data(), 2U) == 1U &&
            text[0] == 'A' && text[1] == '\0' && text[2] == 'Z', "snapshot lifetime and bounds");
    std::cout << "PASS C API interop, handle lifetime, bounds, indexes, validation, deletion\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
