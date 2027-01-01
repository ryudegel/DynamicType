#include "typed_benchmark.hpp"
#include "Sensor.hpp"

namespace {
constexpr std::size_t baseSize = 28U; // encapsulation + five longs + sequence length

Sensor makeSensor(std::size_t i, std::size_t bytes) {
    using namespace typed_bench;
    require(bytes >= baseSize, "invalid sample size");
    const auto zone = static_cast<std::int32_t>(i / groupSize);
    const auto site = static_cast<std::int32_t>(i % groupSize);
    return Sensor{site, zone, zone, site, static_cast<std::int32_t>(i),
                  Bytes(bytes - baseSize, static_cast<std::uint8_t>(i % 251U))};
}
} // namespace

int main(int argc, char** argv) {
    using namespace typed_bench;
    try {
        require(argc == 3 || argc == 4, "usage: dss_size_benchmark Sensor.idl <results.csv|--smoke> [round]");
        const bool smoke = std::string{argv[2]} == "--smoke";
        int pairedRound = 0;
        if (argc == 4) {
            const std::string arg{argv[3]};
            require(!smoke && arg.size() == 1U && arg[0] >= '1' && arg[0] <= '5', "expected round 1..5");
            pairedRound = arg[0] - '0';
        }
        std::ofstream output;
        if (!smoke) {
            output.exceptions(std::ios::failbit | std::ios::badbit);
            output.open(argv[2]);
            output << "sweep,api,cdr_bytes,rows,round,cycles,insert_ns,key_find_ns,cond_find_ns,"
                      "key_erase_ns,cond_erase_ns";
            output << (pairedRound == 0 ? "\n" : ",used_bytes\n") << std::fixed << std::setprecision(3);
        }
        DSS::CTypeRegistry registry;
        require(registry.load_idl_file(argv[1]), "Sensor IDL");
        Domain domain;
        Store store{domain.id, (smoke ? 4U : (pairedRound == 0 ? 60U : 128U)) * mib, registry};
        require(store.register_topic_type(topic, "Sensor"), "register Sensor");
        benchmark(makeSensor, store, registry, output, "size", baseSize, 32U, smoke, pairedRound);
        for (std::size_t size = 32U; size <= mib; size *= 2U) {
            if (!smoke || size == 256U || size == 65536U) {
                benchmark(makeSensor, store, registry, output, "size", size, 32U, smoke, pairedRound);
            }
        }
        for (std::size_t count = 100U; count <= (smoke ? 100U : 100000U); count *= 10U) {
            benchmark(makeSensor, store, registry, output, "count", 256U, count, smoke, pairedRound);
        }
        if (!smoke) {
            output.close();
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Benchmark failed: " << error.what() << '\n';
        return 1;
    }
}
