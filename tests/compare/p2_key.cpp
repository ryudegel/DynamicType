// The trace client measures phases separately, on one thread only.
#if defined(DSS_P0)
#include "trace.hpp"
#endif
#include "key_rows.hpp"
#include "Keys.hpp"

#include <array>
#include <future>

namespace {
using namespace typed_bench;
constexpr std::size_t sampleCount{32U};
#if !defined(DSS_P0)
constexpr std::size_t batches{8U};

void report(std::ostream& out, const char* op, std::size_t keys, std::size_t bytes,
            std::size_t count, std::size_t round, std::size_t cycles, std::size_t calls, double ns) {
    out << op << ',' << keys << ',' << bytes << ',' << count << ',' << round << ','
        << cycles << ',' << calls << ',' << ns / static_cast<double>(calls) << '\n';
}

#endif

template<class Row>
void sweep(const DSS::CTypeRegistry& registry, std::ostream& out, std::size_t round, std::size_t bytes) {
    Domain domain;
    Store store{domain.id, 128U * mib, registry};
    require(store.register_topic_type(topic, Row::dss_type_name()), "key topic");
    Samples<Row> samples{store, registry, bytes, sampleCount, true, key_rows::makeRow<Row>};
    samples.prepareQueries();
    samples.queries(false, true);
    const auto cycles = (std::min)(std::size_t{16384U}, 64U * mib / bytes) / sampleCount;
#if defined(DSS_P0)
    p0::stats = {};
#endif
    const double ns = elapsed([&] {
        for (std::size_t i{0U}; i < cycles; ++i) { samples.queries(false, false); }
    });
#if defined(DSS_P0)
    const auto calls = cycles * sampleCount;
    const auto wall = ns / static_cast<double>(calls);
    out << "dynamic,key," << Row::KEY_COUNT << ',' << bytes << ',' << sampleCount << ','
        << round << ',' << cycles << ',' << calls << ',' << wall;
    p0::write(out, calls, wall, false, true);
    out << '\n';
#else
    report(out, "key", Row::KEY_COUNT, bytes, sampleCount, round, cycles, cycles * sampleCount, ns);
#endif
    samples.queries(false, true);
    require(store.count(topic) == sampleCount, "key sweep count");
}

#if !defined(DSS_P0)
// One key and two distinct messages. Keep serialization, thread startup,
// rendezvous and full byte checks out of each timed batch.
void hot(const DSS::CTypeRegistry& registry, std::ostream& out, std::size_t round, std::size_t bytes) {
    Domain domain;
    Store reader{domain.id, 128U * mib, registry};
    Store writer{domain.id, 128U * mib, registry};
    const std::string type = Keys4::dss_type_name();
    require(reader.register_topic_type(topic, type) && writer.register_topic_type(topic, type),
            "hot topic");
    auto row = key_rows::makeRow<Keys4>(1U, bytes);
    const Bytes key = row.extract_composite_key_bytes();
    std::array<Bytes, DSS::MAX_COND_FIELDS> conds{};
    conds.at(Keys4::COND_SLOT_zone) = Keys4::make_cond_key_zone(row.zone);
    conds.at(Keys4::COND_SLOT_state) = Keys4::make_cond_key_state(row.state);
    const Bytes a = row.to_cdr_buffer();
    row.reading = 2;
    std::fill(row.payload.begin(), row.payload.end(), std::uint8_t{2U});
    const Bytes b = row.to_cdr_buffer();
    const auto probe = Data::create(registry, type);
    const auto result = Data::create(registry, type);
    require(a.size() == bytes && b.size() == bytes && probe && result && probe->from_cdr_buffer(a),
            "hot input");

    const auto put = [&](const Bytes& sample) {
        require(writer.upsert_raw(topic, key, conds, Keys4::COND_COUNT, sample), "hot write");
    };
    const auto get = [&] { require(reader.find_by_key(topic, *probe, *result), "hot read"); };
    const auto check = [&](const Bytes& expected) {
        get();
        require(result->to_cdr_buffer() == expected && reader.count(topic) == 1U, "hot final state");
    };
    put(b);
    check(b);
    put(a);
    check(a);

    const auto calls = 16U * mib / bytes;
    require(calls > 0U && (calls % 2U) == 0U, "hot workload");
    const auto reads = [&] {
        for (std::size_t i{0U}; i < calls; ++i) { get(); }
    };
    double readSolo{}, writeSolo{}, readPair{}, writePair{};
    for (std::size_t batch{0U}; batch < batches; ++batch) {
        const auto& last = (batch % 2U == 0U) ? b : a;
        const auto& other = (batch % 2U == 0U) ? a : b;
        const auto writes = [&] {
            for (std::size_t i{0U}; i < calls; ++i) { put((i % 2U == 0U) ? other : last); }
        };
        const auto solo = [&] {
            readSolo += elapsed(reads);
            writeSolo += elapsed(writes);
            check(last);
        };
        const auto pair = [&] {
            std::promise<void> ready, start;
            auto waiting = ready.get_future();
            auto go = start.get_future();
            auto worker = std::async(std::launch::async, [&] {
                ready.set_value();
                go.get();
                return elapsed(writes);
            });
            waiting.get();
            start.set_value();
            readPair += elapsed(reads);
            writePair += worker.get();
            const auto observed = result->to_cdr_buffer();
            require(observed == a || observed == b, "torn hot sample");
            check(last);
        };
        if (((round + batch) % 2U) == 0U) { solo(); pair(); }
        else { pair(); solo(); }
    }
    const auto emit = [&](const char* op, double ns) {
        report(out, op, Keys4::KEY_COUNT, bytes, 1U, round, batches, batches * calls, ns);
    };
    emit("read_solo", readSolo);
    emit("write_solo", writeSolo);
    emit("read_pair", readPair);
    emit("write_pair", writePair);
}
#endif
} // namespace

int main(int argc, char** argv) try {
    using namespace typed_bench;
    require(argc == 4, "usage: key_read Keys.idl output.csv ROUND");
    const std::string arg{argv[3]};
    require(arg.size() == 1U && arg[0] >= '1' && arg[0] <= '5', "expected round 1..5");
    const auto round = static_cast<std::size_t>(arg[0] - '0');
    DSS::CTypeRegistry registry;
    require(registry.load_idl_file(argv[1]), "load key IDL");
    std::ofstream out;
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.open(argv[2]);
#if defined(DSS_P0)
    out << "api,op,key_fields,cdr_bytes,rows,round,cycles,calls,wall_ns";
    p0::header(out);
    out << '\n';
#else
    out << "op,key_fields,cdr_bytes,rows,round,cycles,calls,ns\n";
#endif
    out << std::fixed << std::setprecision(4);
    constexpr std::array<std::size_t, 12U> sizes{
        key_rows::baseSize, 256U, 4095U, 4096U, 4097U, 8192U, 16384U, 32767U, 32768U, 32769U, 131072U, mib};
    for (std::size_t i{0U}; i < sizes.size(); ++i) {
        sweep<Keys4>(registry, out, round, sizes[(i + round - 1U) % sizes.size()]);
    }
    using Run = void (*)(const DSS::CTypeRegistry&, std::ostream&, std::size_t, std::size_t);
    constexpr std::array<Run, 5U> widths{sweep<Keys1>, sweep<Keys2>, sweep<Keys3>, sweep<Keys4>, sweep<Keys8>};
    for (std::size_t i{0U}; i < widths.size(); ++i) {
        widths[(i + round - 1U) % widths.size()](registry, out, round, 65536U);
    }
#if !defined(DSS_P0)
    hot(registry, out, round, 65536U);
    hot(registry, out, round, mib);
#endif
    out.close();
    return 0;
} catch (const std::exception& error) {
    std::cerr << "P2 key benchmark failed: " << error.what() << '\n';
    return 1;
}
