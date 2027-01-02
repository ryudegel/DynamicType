// Each process exercises a single key width on a fresh mapping.
#include "key_rows.hpp"
#include "Keys.hpp"

namespace {
using namespace typed_bench;
using key_rows::makeRow;
using key_rows::baseSize;
using key_rows::Fields;

// Untimed. Compare a zero key against neighbours differing in just one
// component, including the last. Check both API directions on the same rows.
template<class Row>
void checkIdentity(Store& db, const DSS::CTypeRegistry& registry) {
    auto probe = Data::create(registry, Row::dss_type_name());
    auto output = Data::create(registry, Row::dss_type_name());
    require(probe && output, "create key probes");
    Row base{};
    require(db.upsert_static(topic, base) == base.to_cdr_buffer(), "insert origin");
    for (std::size_t i = 0U; i < Row::KEY_COUNT; ++i) {
        Fields f{};
        f.at(i) = -1;
        Row next{f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], 0, 0, 0, {}};
        const auto cdr = next.to_cdr_buffer();
        require(probe->from_cdr_buffer(cdr), "parse neighbour");
        const auto key = probe->extract_composite_key_bytes();
        require(key.size() == 4U * Row::KEY_COUNT && key == next.extract_composite_key_bytes(),
                "static and dynamic keys differ");
        require(!db.find_by_key(topic, *probe, *output) && !db.erase_by_key(topic, *probe),
                "partial key matched origin");
        require(db.upsert(topic, *probe) == cdr && db.count(topic) == 2U, "insert neighbour");
        Row actual{};
        require(db.find_by_key_static(topic, next, actual) && actual.to_cdr_buffer() == cdr,
                "static read of dynamic neighbour");
        require(db.erase_by_key_static(topic, next) && !db.find_by_key(topic, *probe, *output),
                "deleted neighbour remained visible");
        require(db.find_by_key_static(topic, base, actual) && actual.to_cdr_buffer() == base.to_cdr_buffer(),
                "wrong neighbour erased");
    }
    auto changed = base;
    changed.reading = 42;
    changed.zone = 7;
    if constexpr (Row::KEY_COUNT < 8U) {
        changed.k8 = -2; // a candidate column outside the declared key
    }
    const auto updated = changed.to_cdr_buffer();
    require(probe->from_cdr_buffer(updated) && db.upsert(topic, *probe) == updated &&
            db.count(topic) == 1U, "non-key change duplicated a row");
    require(probe->from_cdr_buffer(base.to_cdr_buffer()) && db.find_by_key(topic, *probe, *output) &&
            output->to_cdr_buffer() == updated && db.erase_by_key(topic, *probe) &&
            db.count(topic) == 0U, "original key did not find updated row");
}

template<class Row>
void run(const DSS::CTypeRegistry& registry, std::ostream& output, bool smoke, int round,
         const Order& sizes) {
    Domain domain;
    Store store{domain.id, (smoke ? 8U : 128U) * mib, registry};
    require(store.register_topic_type(topic, Row::dss_type_name()), "register key fixture");
    checkIdentity<Row>(store, registry);
    const auto measure = [&](const char* sweep, std::size_t bytes, std::size_t count) {
        benchmark(makeRow<Row>, store, registry, output, sweep, bytes, count, smoke, round, true);
    };
    // Keep the same mapping, verification cycle and static-then-dynamic order
    // as the full sweep. Repeated sizes are separate samples in this process.
    if (!sizes.empty()) {
        for (const auto size : sizes) {
            measure("order", size, 32U);
        }
        return;
    }
    measure("size", baseSize, 32U);
    for (std::size_t size = 64U; size <= mib; size *= 2U) {
        if (!smoke || size == 256U || size == 65536U) {
            measure("size", size, 32U);
        }
    }
    for (std::size_t count = 100U; count <= (smoke ? 100U : 100000U); count *= 10U) {
        measure("count", 256U, count);
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc >= 5, "usage: keys Keys.idl <results.csv|--smoke> <round> <fields> [52|53|64 ...]");
        const bool smoke = std::string{argv[2]} == "--smoke";
        const std::string arg{argv[3]};
        require(arg.size() == 1U && arg[0] >= '1' && arg[0] <= '5', "expected round 1..5");
        const int round = arg[0] - '0';
        const std::string width{argv[4]};
        Order sizes;
        for (int i = 5; i < argc; ++i) {
            const std::string size{argv[i]};
            require(size == "52" || size == "53" || size == "64", "unexpected diagnostic size");
            sizes.push_back(std::stoul(size));
        }
        DSS::CTypeRegistry registry;
        require(registry.load_idl_file(argv[1]), "load key IDL");
        std::ofstream output;
        if (!smoke) {
            output.exceptions(std::ios::failbit | std::ios::badbit);
            output.open(argv[2]);
            output << "sweep,api,key_fields,cdr_bytes,rows,round,cycles,insert_ns,key_find_ns,"
                      "cond_find_ns,key_erase_ns,cond_erase_ns,used_bytes\n"
                   << std::fixed << std::setprecision(3);
        }
        if (width == "1") { run<Keys1>(registry, output, smoke, round, sizes); }
        else if (width == "2") { run<Keys2>(registry, output, smoke, round, sizes); }
        else if (width == "3") { run<Keys3>(registry, output, smoke, round, sizes); }
        else if (width == "4") { run<Keys4>(registry, output, smoke, round, sizes); }
        else if (width == "8") { run<Keys8>(registry, output, smoke, round, sizes); }
        else { throw std::runtime_error("unexpected key count"); }
        if (!smoke) { output.close(); }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Key benchmark failed: " << error.what() << '\n';
        return 1;
    }
}
