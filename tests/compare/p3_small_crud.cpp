// Typed, single-thread trials. Prepare all input objects before timing.
// Each batch crosses three distinct record states, including the 52-byte case.
#include "key_rows.hpp"
#include "Keys.hpp"

#include <string_view>

namespace {
using namespace typed_bench;
constexpr std::size_t sampleCount{32U};
constexpr std::size_t cycles{64U};
constexpr std::int32_t shift{100};
constexpr std::array<std::size_t, 7U> sizes{key_rows::baseSize, 64U, 128U, 256U, 512U, 1024U, 2048U};

enum class Stage { insert, payload, reindex };

template<class Row>
struct Batch final {
    std::array<Row, sampleCount> rows{};
    std::array<std::shared_ptr<Data>, sampleCount> objects{};

    Batch(const DSS::CTypeRegistry& registry, bool dynamic, std::size_t bytes, Stage stage) {
        for (std::size_t i{0U}; i < sampleCount; ++i) {
            auto& row = rows[i];
            row = key_rows::makeRow<Row>(i, bytes);
            if (stage != Stage::reindex) {
                row.zone += shift;
                row.state += shift;
            }
            if (stage == Stage::insert) {
                row.reading += shift;
                std::fill(row.payload.begin(), row.payload.end(), std::uint8_t{255U});
            }
            if (dynamic) {
                objects[i] = Data::create(registry, Row::dss_type_name());
                require(objects[i] && objects[i]->from_cdr_buffer(row.to_cdr_buffer()), "dynamic input");
            }
        }
    }

    void write(Store& db, std::size_t bytes) const {
        for (std::size_t i{0U}; i < sampleCount; ++i) {
            const auto cdr = objects[i] ? db.upsert(topic, *objects[i]) : db.upsert_static(topic, rows[i]);
            require(cdr.size() == bytes, "upsert CDR size");
        }
    }

    void verify(Store& db) const {
        // The Boost API can return the serialized input even on failed storage.
        for (const auto& row : rows) {
            Bytes cdr;
            require(db.get_raw_cdr_by_key(topic, row.extract_composite_key_bytes(), cdr)
                    && cdr == row.to_cdr_buffer(), "wrong stored CDR");
        }
        const auto offset = rows.front().zone;
        for (const auto byZone : {true, false}) {
            const auto groups = byZone ? sampleCount / groupSize : groupSize;
            const auto field = byZone ? "zone" : "state";
            for (std::size_t i{0U}; i < groups; ++i) {
                const auto value = offset + static_cast<std::int32_t>(i);
                const auto matches = db.find_by_cond(topic, Row::dss_type_name(), field, value);
                require(matches.size() == sampleCount / groups, "condition count");
                for (const auto& row : rows) {
                    if ((byZone ? row.zone : row.state) == value) {
                        const auto expected = row.to_cdr_buffer();
                        require(std::any_of(matches.begin(), matches.end(), [&](const auto& sample) {
                            return sample && sample->to_cdr_buffer() == expected;
                        }), "condition contents");
                    }
                }
                require(db.find_by_cond(topic, Row::dss_type_name(), field,
                        shift - offset + static_cast<std::int32_t>(i)).empty(), "stale condition index");
            }
        }
    }
};

template<class Row>
void trial(Store& db, const DSS::CTypeRegistry& registry, std::ostream& out,
           std::size_t round, std::size_t bytes, bool dynamic) {
    const Batch<Row> initial{registry, dynamic, bytes, Stage::insert};
    const Batch<Row> changed{registry, dynamic, bytes, Stage::payload};
    const Batch<Row> finalRows{registry, dynamic, bytes, Stage::reindex};
    Samples<Row> queries{db, registry, bytes, sampleCount, dynamic, key_rows::makeRow<Row>};
    const auto order = shuffled(sampleCount);
    double insert{}, update{}, reindex{}, key{}, cond{}, erase{};
    const auto cycle = [&](bool verify) {
        const auto apply = [&](const Batch<Row>& batch) {
            const auto ns = elapsed([&] { batch.write(db, bytes); });
            require(db.count(topic) == sampleCount, "upsert count");
            if (verify) { batch.verify(db); }
            return ns;
        };
        insert += apply(initial);
        update += apply(changed);
        reindex += apply(finalRows);
        key += elapsed([&] { queries.queries(false, verify); });
        cond += elapsed([&] { queries.queries(true, verify); });
        erase += elapsed([&] {
            for (const auto i : order) {
                require(dynamic ? db.erase_by_key(topic, *finalRows.objects[i])
                                : db.erase_by_key_static(topic, finalRows.rows[i]), "key erase");
            }
        });
        require(db.count(topic) == 0U, "erase count");
    };
    cycle(true);
    const auto freeBytes = db.free_shm_bytes();
    insert = update = reindex = key = cond = erase = 0.0;
    for (std::size_t i{0U}; i < cycles; ++i) { cycle(false); }
    const auto calls = static_cast<double>(cycles * sampleCount);
    out << (dynamic ? "dynamic" : "static") << ',' << Row::KEY_COUNT << ',' << bytes << ','
        << sampleCount << ',' << round << ',' << cycles << ',' << insert / calls << ',' << update / calls
        << ',' << reindex / calls << ',' << key / calls << ',' << cond / (calls / groupSize)
        << ',' << erase / calls << '\n';
    cycle(true);
    require(db.free_shm_bytes() == freeBytes, "unreclaimed records");
}

template<class Row>
void run(const DSS::CTypeRegistry& registry, std::ostream& out, std::size_t round) {
    Domain domain;
    Store db{domain.id, 128U * mib, registry};
    require(db.register_topic_type(topic, Row::dss_type_name()), "register key fixture");
    for (std::size_t i{0U}; i < sizes.size(); ++i) {
        const auto bytes = sizes[(i + round - 1U) % sizes.size()];
        for (const bool dynamic : {false, true}) {
            trial<Row>(db, registry, out, round, bytes, dynamic);
        }
    }
}

// Run separately so result lifetimes cannot affect the original CRUD sweep.
// Check every hit in all three modes before and after the timed queries.
void outputTrial(const DSS::CTypeRegistry& registry, std::ostream& out, std::size_t round, bool focus) {
    constexpr std::array<std::string_view, 3U> modes{"fresh", "reuse", "callback"};
    constexpr std::array<std::size_t, 13U> frames{
        52U, 256U, 1024U, 2048U, 4096U, 8192U, 16384U,
        32768U, 65536U, 131072U, 262144U, 524288U, mib};
    constexpr std::array<std::size_t, 2U> focusFrames{262144U, 524288U};
    const auto groups = shuffled(sampleCount / groupSize);
    const auto frameCount = focus ? focusFrames.size() : frames.size();
    for (std::size_t n{0U}; n < frameCount; ++n) {
        const auto index = (n + round - 1U) % frameCount;
        const auto bytes = focus ? focusFrames.at(index) : frames.at(index);
        Domain domain;
        Store db{domain.id, 128U * mib, registry};
        require(db.register_topic_type(topic, Keys4::dss_type_name()), "output fixture");
        const Batch<Keys4> data{registry, false, bytes, Stage::reindex};
        data.write(db, bytes);
        require(db.count(topic) == sampleCount, "output fixture count");
        // Keep the original sweep unchanged. Even 1 MiB rows get four full passes.
        const auto budget = (bytes > 65536U ? 128U : 16U) * mib;
        const auto runs = (std::min)(budget / (sampleCount * bytes), std::size_t{512U});
        const auto sample = [](const Keys4& item) {
            return static_cast<std::size_t>(item.reading) +
                   (item.payload.empty() ? 0U : item.payload.back());
        };
        std::size_t expectedSum{0U};
        for (const auto& row : data.rows) { expectedSum += sample(row); }
        for (std::size_t m{0U}; m < modes.size(); ++m) {
            const auto mode = modes.at((m + round - 1U) % modes.size());
            const bool callback = mode == "callback";
            const bool reuse = mode == "reuse";
            std::size_t checksum{0U};
            std::vector<Keys4> retained;
            const auto query = [&](bool verify) {
                for (const auto g : groups) {
                    std::vector<Keys4> fresh;
                    auto& rows = reuse ? retained : fresh;
                    const auto zone = Keys4::make_cond_key_zone(static_cast<std::int32_t>(g));
                    if (callback) {
                        const auto hits = db.for_each_by_cond_static<Keys4>(
                            topic, Keys4::COND_SLOT_zone, zone, [&](const Keys4& item) {
                                checksum += sample(item);
                                // The cursor is borrowed. Keep a copy only for untimed checks.
                                if (verify) { rows.push_back(item); }
                            });
                        require(hits == groupSize, "callback query count");
                    } else {
                        require(db.find_by_cond_static(topic, Keys4::COND_SLOT_zone, zone, rows) == groupSize &&
                                rows.size() == groupSize, "output query count");
                    }
                    if (verify) {
                        require(rows.size() == groupSize, "output group size");
                        for (std::size_t j{0U}; j < groupSize; ++j) {
                            const auto expected = data.rows.at(g * groupSize + j).to_cdr_buffer();
                            require(std::any_of(rows.begin(), rows.end(), [&](const auto& item) {
                                return item.to_cdr_buffer() == expected;
                            }), "output query contents");
                        }
                    }
                }
            };
            query(true);
            const auto ns = elapsed([&] {
                for (std::size_t j{0U}; j < runs; ++j) { query(false); }
            });
            query(true);
            if (callback) {
                require(checksum == (runs + 2U) * expectedSum, "callback checksum");
            }
            const auto calls = runs * groups.size();
            out << mode << ',' << bytes << ',' << round << ','
                << calls << ',' << ns / static_cast<double>(calls) << '\n';
        }
    }
}
} // namespace

int main(int argc, char** argv) try {
    using namespace typed_bench;
    const bool focus = (argc == 5) && (std::string_view{argv[4]} == "--outputs-focus");
    const bool outputs = focus || ((argc == 5) && (std::string_view{argv[4]} == "--outputs"));
    require((argc == 4) || outputs, "usage: small_crud Keys.idl output.csv ROUND [--outputs|--outputs-focus]");
    const std::string_view arg{argv[3]};
    const bool single = (arg.size() == 1U) && (arg[0] >= '1') && (arg[0] <= (focus ? '9' : '5'));
    const bool two = focus && (arg.size() == 2U) && (arg[0] == '1') && (arg[1] >= '0') && (arg[1] <= '5');
    require(single || two, focus ? "expected round 1..15" : "expected round 1..5");
    const auto round = static_cast<std::size_t>(arg.back() - '0') + (two ? 10U : 0U);
    DSS::CTypeRegistry registry;
    require(registry.load_idl_file(argv[1]), "load key IDL");
    std::ofstream out;
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.open(argv[2]);
    if (outputs) {
        out << "mode,cdr_bytes,round,calls,cond_find_ns\n" << std::fixed << std::setprecision(4);
        outputTrial(registry, out, round, focus);
        out.close();
        return 0;
    }
    out << "api,key_fields,cdr_bytes,rows,round,cycles,insert_ns,update_ns,reindex_ns,"
           "key_find_ns,cond_find_ns,key_erase_ns\n" << std::fixed << std::setprecision(4);
    using Run = void (*)(const DSS::CTypeRegistry&, std::ostream&, std::size_t);
    constexpr std::array<Run, 5U> widths{run<Keys1>, run<Keys2>, run<Keys3>, run<Keys4>, run<Keys8>};
    for (std::size_t i{0U}; i < widths.size(); ++i) {
        widths[(i + round - 1U) % widths.size()](registry, out, round);
    }
    out.close();
    return 0;
} catch (const std::exception& error) {
    std::cerr << "Small CRUD benchmark failed: " << error.what() << '\n';
    return 1;
}
