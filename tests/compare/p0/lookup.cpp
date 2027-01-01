// Build the same client twice. Only lookup_trace links the instrumented store.
#if defined(DSS_P0)
#include "trace.hpp"
#endif
#include "../../typed_benchmark.hpp"
#include "../key_rows.hpp"
#include "Keys.hpp"

#include <array>

namespace {
using namespace typed_bench;

template<class Row>
void scenario(const DSS::CTypeRegistry& registry, std::ostream& output, std::size_t round,
              bool smoke, std::size_t bytes, std::size_t rows) {
    const auto target = (std::min)(std::size_t{8192U}, 32U * mib / bytes);
    const auto cycles = smoke ? 1U : (std::max)(std::size_t{1U}, target / rows);
    for (const bool dynamic : {false, true}) {
        // Fixed mapping size keeps the native hash bucket count constant.
        // A new domain avoids carrying over Boost buckets from a prior fill.
        Domain domain;
        Store store{domain.id, (smoke ? 4U : 128U) * mib, registry};
        require(store.register_topic_type(topic, Row::dss_type_name()), "register lookup type");
        Samples<Row> samples{store, registry, bytes, rows, dynamic, key_rows::makeRow<Row>};
        samples.prepareQueries();
        for (const bool condition : {false, true}) {
            const auto calls = cycles * (condition ? rows / groupSize : rows);
            samples.queries(condition, true); // Check every result against expected CDR.
#if defined(DSS_P0)
            p0::stats = {};
#endif
            const auto duration = elapsed([&samples, cycles, condition] {
                for (std::size_t i = 0U; i < cycles; ++i) {
                    samples.queries(condition, false);
                }
            });
            const double wallNs = duration / static_cast<double>(calls);
            output << (dynamic ? "dynamic" : "static") << ',' << (condition ? "cond" : "key")
                   << ',' << Row::KEY_COUNT << ',' << bytes << ',' << rows << ',' << round
                   << ',' << cycles << ',' << calls << ',' << wallNs;
#if defined(DSS_P0)
            p0::write(output, calls, wallNs, condition, dynamic);
#endif
            output << '\n';
        }
    }
}

template<class Row>
void sweep(const DSS::CTypeRegistry& registry, std::ostream& output, std::size_t round, bool smoke) {
    std::cout << "Lookup round " << round << ", key fields " << Row::KEY_COUNT << std::endl;
    scenario<Row>(registry, output, round, smoke, 52U, 32U);
    for (std::size_t size = 64U; size <= mib; size *= 2U) {
        if (!smoke || size == 256U || size == 65536U) {
            scenario<Row>(registry, output, round, smoke, size, 32U);
        }
    }
    for (std::size_t count = 100U; count <= (smoke ? 100U : 100000U); count *= 10U) {
        scenario<Row>(registry, output, round, smoke, 256U, count);
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        const bool smoke = argc == 5 && std::string{argv[4]} == "--smoke";
        typed_bench::require(argc == 4 || smoke, "usage: lookup Keys.idl results.csv round [--smoke]");
        const std::string arg{argv[3]};
        typed_bench::require(arg.size() == 1U && arg[0] >= '1' && arg[0] <= '5', "expected round 1..5");
        const auto round = static_cast<std::size_t>(arg[0] - '0');
        DSS::CTypeRegistry registry;
        typed_bench::require(registry.load_idl_file(argv[1]), "load lookup IDL");
        std::ofstream output;
        output.exceptions(std::ios::failbit | std::ios::badbit);
        output.open(argv[2]);
        output << "api,op,key_fields,cdr_bytes,rows,round,cycles,calls,wall_ns";
#if defined(DSS_P0)
        p0::header(output);
#endif
        output << '\n' << std::fixed << std::setprecision(4);
        using Run = void (*)(const DSS::CTypeRegistry&, std::ostream&, std::size_t, bool);
        constexpr std::array<Run, 5U> runs{
            sweep<Keys1>, sweep<Keys2>, sweep<Keys3>, sweep<Keys4>, sweep<Keys8>};
        for (std::size_t i = 0U; i < runs.size(); ++i) {
            runs.at((i + round - 1U) % runs.size())(registry, output, round, smoke);
        }
        output.close();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Lookup benchmark failed: " << error.what() << '\n';
        return 1;
    }
}
