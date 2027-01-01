// Use the same client against Boost, the pre-P1 store and the current build.
#include "key_rows.hpp"
#include "Keys.hpp"

#include <array>

#if defined(DSS_P0)
#error The P1 comparison requires an uninstrumented library.
#endif

namespace {
using namespace typed_bench;
constexpr std::size_t batch = 32U;

template<class Row>
double decodeBatch(const DSS::CTypeRegistry& registry, const std::array<Bytes, batch>& input,
                   bool reuse) {
    std::array<std::shared_ptr<Data>, batch> values;
    for (std::size_t i = 0U; i < batch; ++i) {
        auto& value = values[i];
        value = Data::create(registry, Row::dss_type_name());
        require(value != nullptr, "create dynamic result");
        if (reuse) {
            // Prime both sides of the transactional decoder with different
            // records. The measured sample must replace the previous values.
            require(value->from_cdr_buffer(input[(i + 1U) % batch]), "prime first");
            require(value->from_cdr_buffer(input[(i + 2U) % batch]), "prime second");
        }
    }
    const auto duration = elapsed([&] {
        for (std::size_t i = 0U; i < batch; ++i) {
            require(values[i]->from_cdr_buffer(input[i]), "decode");
        }
    });
    for (std::size_t i = 0U; i < batch; ++i) {
        require(values[i]->to_cdr_buffer() == input[i], "CDR mismatch");
    }
    return duration;
}

template<class Row>
void scenario(const DSS::CTypeRegistry& registry, std::ostream& output, std::size_t round,
              std::size_t bytes, std::size_t rows) {
    const auto cycles = (std::max)(std::size_t{1U}, (std::min)(std::size_t{2048U}, 8U * mib / bytes) / rows);
    const auto report = [&](const char* op, double duration, std::size_t calls) {
        output << op << ',' << Row::KEY_COUNT << ',' << bytes << ',' << rows << ',' << round
               << ',' << cycles << ',' << calls << ',' << duration / static_cast<double>(calls) << '\n';
    };

    if (rows == batch) {
        std::array<Bytes, batch> input;
        for (std::size_t i = 0U; i < batch; ++i) {
            input[i] = key_rows::makeRow<Row>(i, bytes).to_cdr_buffer();
            require(input[i].size() == bytes, "unexpected CDR size");
        }
        double first{}, reuse{};
        for (std::size_t i = 0U; i <= cycles; ++i) {
            const bool reverse = ((i + round) % 2U) != 0U;
            const auto a = decodeBatch<Row>(registry, input, reverse);
            const auto b = decodeBatch<Row>(registry, input, !reverse);
            if (i != 0U) { // Exclude one verified warm-up pair.
                first += reverse ? b : a;
                reuse += reverse ? a : b;
            }
        }
        report("first", first, cycles * rows);
        report("reuse", reuse, cycles * rows);
    }

    // Keep the mapping independent and at the same size as the P0 runs.
    Domain domain;
    Store store{domain.id, 128U * mib, registry};
    require(store.register_topic_type(topic, Row::dss_type_name()), "register topic");
    Samples<Row> samples{store, registry, bytes, rows, true, key_rows::makeRow<Row>};
    samples.prepareQueries();
    for (const bool condition : {false, true}) {
        samples.queries(condition, true); // Verify CDR for every hit before timing.
        const auto duration = elapsed([&] {
            for (std::size_t i = 0U; i < cycles; ++i) {
                samples.queries(condition, false);
            }
        });
        report(condition ? "cond" : "key", duration, cycles * (condition ? rows / groupSize : rows));
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        typed_bench::require(argc == 4, "usage: decode Keys.idl output.csv ROUND");
        const std::string arg{argv[3]};
        typed_bench::require(arg.size() == 1U && arg[0] >= '1' && arg[0] <= '5', "expected round 1..5");
        const auto round = static_cast<std::size_t>(arg[0] - '0');
        DSS::CTypeRegistry registry;
        typed_bench::require(registry.load_idl_file(argv[1]), "load key IDL");
        std::ofstream output;
        output.exceptions(std::ios::failbit | std::ios::badbit);
        output.open(argv[2]);
        output << "op,key_fields,cdr_bytes,rows,round,cycles,calls,ns\n"
               << std::fixed << std::setprecision(4);
        using Run = void (*)(const DSS::CTypeRegistry&, std::ostream&, std::size_t, std::size_t, std::size_t);
        constexpr std::array<Run, 5U> runs{
            scenario<Keys1>, scenario<Keys2>, scenario<Keys3>, scenario<Keys4>, scenario<Keys8>};
        for (std::size_t i = 0U; i < runs.size(); ++i) {
            runs[(i + round - 1U) % runs.size()](registry, output, round, 256U, batch);
        }
        constexpr std::array<std::size_t, 5U> sizes{key_rows::baseSize, 4096U, 65536U, 131072U, typed_bench::mib};
        for (const auto bytes : sizes) {
            scenario<Keys4>(registry, output, round, bytes, batch);
        }
        scenario<Keys4>(registry, output, round, 256U, 100000U);
        output.close();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Decode benchmark failed: " << error.what() << '\n';
        return 1;
    }
}
