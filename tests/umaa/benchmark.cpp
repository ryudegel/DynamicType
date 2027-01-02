// Optional offline benchmark. The IDL and generated types are supplied by the owner.
#include "typed_benchmark.hpp"
#include "Rows.hpp"

namespace {
using namespace typed_bench;
using Tank = UMAA::EO::FuelTankStatus::FuelTankReportType;
using Position = UMAA::Common::Measurement::GeoPosition2D;
constexpr std::size_t batch{256U};

void prepare(Tank& row, std::size_t i, std::size_t pass) {
    row.fuelLevel = 20.0 + static_cast<double>(i) / 10.0 + static_cast<double>(pass);
    row.waterInFuel = (i % 2U == pass);
    row.timeStamp.seconds = static_cast<decltype(row.timeStamp.seconds)>(1700000000U + i);
    row.timeStamp.nanoseconds = static_cast<decltype(row.timeStamp.nanoseconds)>(pass + 1U);
    row.source.id[0] = static_cast<std::uint8_t>(i);
    row.source.id[8] = 0x36U;
    row.source.parentID[15] = 0x75U;
}
void prepare(Position& row, std::size_t i, std::size_t pass) {
    row.geodeticLatitude = 0.41 + static_cast<double>(i) / 1000.0;
    row.geodeticLongitude = 2.13 + static_cast<double>(pass) / 10.0;
}

template<class Row, bool dynamic>
void run(Store& store, const DSS::CTypeRegistry& registry, std::size_t repeats) {
    static_assert(Row::COND_COUNT == 0U);
    constexpr bool keyed{Row::KEY_COUNT != 0U};
    constexpr std::size_t count{keyed ? batch : 1U};
    const std::string name{Row::dss_type_name()};
    const auto* type = registry.get_type(name);
    require(type && type->cond_member_indices.empty() && type->key_member_indices.size() == Row::KEY_COUNT, "descriptor");
    require(store.count(name) == 0U, "not empty");
    const auto order = shuffled(batch);
    using Dynamic = std::shared_ptr<Data>;
    std::vector<Row> rows(2U * batch), out(batch);
    std::vector<Bytes> canonical(2U * batch), encoded(batch);
    std::vector<Dynamic> samples, decoded;
    for (std::size_t id = 0U; id < rows.size(); ++id) {
        prepare(rows[id], id % batch, id / batch);
        canonical[id] = rows[id].to_cdr_buffer();
        require(canonical[id].size() == canonical.front().size(), "variable CDR length");
        if constexpr (dynamic) {
            auto item = Data::create(registry, name);
            require(item && item->from_cdr_buffer(canonical[id]) && item->to_cdr_buffer() == canonical[id], "cross API CDR");
            require(item->extract_composite_key_bytes() == rows[id].extract_composite_key_bytes(), "cross API key");
            samples.emplace_back(std::move(item));
            if (id < batch) {
                auto output = Data::create(registry, name);
                require(output != nullptr, "dynamic output");
                decoded.emplace_back(std::move(output));
            }
        }
    }
    const auto put = [&](std::size_t i) {
        if constexpr (dynamic) { return store.upsert(name, *samples[i]); }
        else { return store.upsert_static(name, rows[i]); }
    };
    const auto find = [&](std::size_t i) {
        if constexpr (dynamic) { return store.find_by_key(name, *samples[i], *decoded[i]); }
        else { return store.find_by_key_static(name, rows[i], out[i]); }
    };
    const auto actual = [&](std::size_t i) {
        if constexpr (dynamic) { return decoded[i]->to_cdr_buffer(); }
        else { return out[i].to_cdr_buffer(); }
    };
    const auto verifyStore = [&](std::size_t bank) {
        require(store.count(name) == count, "incorrect row count");
        for (const auto i : order) {
            const auto expected = bank * batch + (keyed ? i : order.back());
            require(find(i) && actual(i) == canonical[expected], "incorrect current value");
        }
    };
    // Insert and update two different values of each key before measuring.
    for (const auto bank : {1U, 0U}) {
        for (const auto i : order) {
            const auto id = bank * batch + i;
            require(put(id) == canonical[id], "initial upsert CDR");
        }
        verifyStore(bank);
    }
    const auto measure = [&](auto op) {
        const auto ns = elapsed([&] {
            for (std::size_t step = 0; step < repeats; ++step) {
                const auto offset = ((step + 1U) % 2U) * batch;
                for (const auto i : order) { op(i, offset + i); }
            }
        });
        return ns / static_cast<double>(repeats * batch);
    };
    const auto bytes = canonical.front().size();
    const auto upsertNs = measure([&](std::size_t, std::size_t id) {
        require(put(id).size() == bytes, "measured upsert");
    });
    verifyStore(repeats % 2U);
    const auto findNs = measure([&](std::size_t i, std::size_t) { require(find(i), "measured find"); });
    for (const auto i : order) {
        require(actual(i) == canonical[(repeats % 2U) * batch + (keyed ? i : order.back())], "measured find result");
    }
    // Reuse allocated buffers and output objects for both APIs. Check every
    // final output outside the timed section, including the optional boolean.
    const auto serialize = [&](std::size_t i, std::size_t id) {
        if constexpr (dynamic) { require(samples[id]->to_cdr_buffer(encoded[i]) == bytes, "dynamic encode"); }
        else { require(rows[id].to_cdr_buffer(encoded[i]) == bytes, "static encode"); }
    };
    const auto deserialize = [&](std::size_t i, std::size_t id) {
        if constexpr (dynamic) { require(decoded[i]->from_cdr_buffer(canonical[id]), "dynamic decode"); }
        else { require(out[i].from_cdr_buffer(canonical[id]), "static decode"); }
    };
    for (const auto i : order) {
        serialize(i, i);
        deserialize(i, i);
        require(encoded[i] == canonical[i] && actual(i) == canonical[i], "warmup codec");
    }
    const auto serializeNs = measure(serialize);
    const auto deserializeNs = measure(deserialize);
    for (const auto i : order) {
        const auto id = (repeats % 2U) * batch + i;
        require(encoded[i] == canonical[id] && actual(i) == canonical[id], "codec result");
    }
    for (std::size_t i = 0U; i < count; ++i) {
        if constexpr (dynamic) { require(store.erase_by_key(name, *samples[i]), "dynamic erase"); }
        else { require(store.erase_by_key_static(name, rows[i]), "static erase"); }
    }
    require(store.count(name) == 0U && !find(0U), "stale row");
    std::cout << (keyed ? "FuelTankReportType" : "GeoPosition2D") << ',' << (dynamic ? "dynamic" : "static")
              << ',' << count << ',' << bytes << ',' << (repeats * batch) << ',' << upsertNs << ',' << findNs
              << ',' << serializeNs << ',' << deserializeNs << '\n';
}
}

int main(int argc, char** argv) try {
    using namespace typed_bench;
    require(argc == 3, "usage: bench IDL_ROOT repeats");
    const auto repeats = static_cast<std::size_t>(std::stoul(argv[2]));
    require(repeats > 0U, "repeats");
    DSS::CTypeRegistry registry{argv[1], false};
    require(registry.load() == 594U && registry.all_types().size() == 858U, "UMAA load");
    Domain domain;
    Store store{domain.id, 8U * mib, registry};
    for (const auto name : {Tank::dss_type_name(), Position::dss_type_name()}) {
        require(store.register_topic_type(name, name), "register topic");
    }
    std::cout << std::fixed << std::setprecision(4);
    run<Tank, false>(store, registry, repeats);
    run<Tank, true>(store, registry, repeats);
    run<Position, false>(store, registry, repeats);
    run<Position, true>(store, registry, repeats);
    return 0;
} catch (const std::exception& e) {
    std::cerr << "UMAA benchmark failed: " << e.what() << '\n';
    return 1;
}
