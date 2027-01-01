// Measure the public typed APIs. No timing thresholds are used as correctness checks.
#include "CShmRobustMutex.h"
#include "DssShmDataStore.h"
#include "Sensor.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Store = DSS::DssDomainShmStore;
using Data = DSS::CDynamicInstance;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;
using Order = std::vector<std::size_t>;
constexpr std::size_t mib = 1024U * 1024U;
constexpr std::size_t groupSize = 4U;
constexpr std::size_t baseSize = 28U; // encapsulation + five longs + sequence length
const std::string topic{"Size"};

void require(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error{message};
    }
}

struct Domain final {
    Domain() = default;
    Domain(const Domain&) = delete;
    Domain& operator=(const Domain&) = delete;
    ~Domain() noexcept { static_cast<void>(Store::remove_segment(id)); }
    const int id = 600000000 + static_cast<int>(DSS::CShmRobustMutex::current_pid() % 1000000) * 1000
                   + static_cast<int>(Clock::now().time_since_epoch().count() % 1000);
};

Order shuffled(std::size_t count) {
    Order order(count);
    std::iota(order.begin(), order.end(), std::size_t{0U});
    std::mt19937 rng{2026U};
    std::shuffle(order.begin(), order.end(), rng);
    return order;
}

template<class F>
double elapsed(F action) {
    const auto start = Clock::now();
    action();
    return std::chrono::duration<double, std::nano>(Clock::now() - start).count();
}

struct Times {
    double insert{}, keyFind{}, condFind{}, keyErase{}, condErase{};
    std::size_t usedBytes{};
};

class Samples final {
public:
    Samples(Store& db, const DSS::CTypeRegistry& registry, std::size_t bytes,
            std::size_t count, bool dynamic)
        : store_(db), bytes_(bytes), free_(db.free_shm_bytes()), keys_(shuffled(count)),
          groups_(shuffled(count / groupSize)) {
        require(count % groupSize == 0U && bytes >= baseSize, "invalid sample dimensions");
        rows_.reserve(count);
        if (dynamic) {
            result_ = Data::create(registry, "Sensor");
            require(result_ != nullptr, "dynamic output");
            instances_.reserve(count);
        }
        for (std::size_t i = 0U; i < count; ++i) {
            const auto zone = static_cast<std::int32_t>(i / groupSize);
            const auto site = static_cast<std::int32_t>(i % groupSize);
            const auto reading = static_cast<std::int32_t>(i);
            rows_.push_back(Sensor{site, zone, zone, site, reading,
                                   Bytes(bytes - baseSize, static_cast<std::uint8_t>(i % 251U))});
            if (dynamic) {
                auto data = Data::create(registry, "Sensor");
                require(data && data->from_cdr_buffer(rows_.back().to_cdr_buffer()), "dynamic input");
                instances_.push_back(std::move(data));
            }
        }
    }

    void cycle(Times& times, bool verify) {
        times.insert += elapsed([this] { fill(); });
        require(store_.count(topic) == rows_.size(), "insert count");
        if (times.usedBytes == 0U) {
            const auto remaining = store_.free_shm_bytes();
            require(remaining < free_, "no shared-memory allocation");
            times.usedBytes = free_ - remaining;
        }
        times.keyFind += elapsed([this, verify] {
            for (const auto i : keys_) {
                require(find(i), "key lookup");
                if (verify) {
                    const auto bytes = result_ ? result_->to_cdr_buffer() : output_.to_cdr_buffer();
                    require(bytes == rows_[i].to_cdr_buffer(), "wrong key result");
                }
            }
        });
        times.condFind += elapsed([this, verify] {
            for (const auto g : groups_) {
                findGroup(static_cast<std::int32_t>(g), verify);
            }
        });
        times.keyErase += elapsed([this] {
            for (const auto i : keys_) {
                require(result_ ? store_.erase_by_key(topic, *instances_[i])
                                : store_.erase_by_key_static(topic, rows_[i]), "key erase");
            }
        });
#if defined(DSS_REFERENCE_STORE)
        // MultiIndex retains hash buckets after the first fill. Establish the
        // empty baseline after warmup, then require full recovery on every cycle.
        if (verify) {
            free_ = store_.free_shm_bytes();
        }
        checkEmpty();
#else
        checkEmpty();
        fill(); // Independent starting state for condition deletion. Excluded from timings.
        require(store_.count(topic) == rows_.size(), "refill count");
        times.condErase += elapsed([this] {
            for (const auto g : groups_) {
                const auto zone = static_cast<std::int32_t>(g);
                const auto n = result_ ? store_.erase_by_cond(topic, "Sensor", "zone", zone)
                    : store_.erase_by_cond_slot(topic, Sensor::COND_SLOT_zone, Sensor::make_cond_key_zone(zone));
                require(n == groupSize, "condition erase");
            }
        });
        checkEmpty();
#endif
    }

private:
    void fill() {
        for (std::size_t i = 0U; i < rows_.size(); ++i) {
            const auto cdr = result_ ? store_.upsert(topic, *instances_[i])
                                     : store_.upsert_static(topic, rows_[i]);
            require(cdr.size() == bytes_, "insert or CDR size");
        }
    }

    bool find(std::size_t i) {
        return result_ ? store_.find_by_key(topic, *instances_[i], *result_)
                       : store_.find_by_key_static(topic, rows_[i], output_);
    }

    void findGroup(std::int32_t zone, bool verify) {
        std::vector<Bytes> actual;
        if (result_) {
            const auto matches = store_.find_by_cond(topic, "Sensor", "zone", zone);
            require(matches.size() == groupSize, "dynamic condition count");
            if (verify) {
                for (const auto& row : matches) {
                    actual.push_back(row->to_cdr_buffer());
                }
            }
        } else {
            std::vector<Sensor> matches;
            require(store_.find_by_cond_static(topic, Sensor::COND_SLOT_zone,
                    Sensor::make_cond_key_zone(zone), matches) == groupSize, "static condition count");
            if (verify) {
                for (const auto& row : matches) {
                    actual.push_back(row.to_cdr_buffer());
                }
            }
        }
        if (verify) {
            // Each expected CDR contains a distinct key, so ordering is immaterial.
            for (std::size_t i = 0U; i < groupSize; ++i) {
                const auto expected = rows_[static_cast<std::size_t>(zone) * groupSize + i].to_cdr_buffer();
                require(std::find(actual.begin(), actual.end(), expected) != actual.end(), "wrong condition result");
            }
        }
    }

    void checkEmpty() {
        require(store_.count(topic) == 0U && store_.free_shm_bytes() == free_, "unreclaimed rows");
        require(!find(keys_.front()) && store_.find_by_cond(topic, "Sensor", "zone", 0).empty()
                && store_.find_by_cond(topic, "Sensor", "state", 0).empty(), "stale index");
    }

    Store& store_;
    const std::size_t bytes_;
    std::size_t free_;
    const Order keys_, groups_;
    std::vector<Sensor> rows_;
    std::vector<std::shared_ptr<Data>> instances_;
    Sensor output_{};
    std::shared_ptr<Data> result_;
};

void benchmark(Store& store, const DSS::CTypeRegistry& registry, std::ostream& output,
               const char* sweep, std::size_t bytes, std::size_t count, bool smoke, int pairedRound) {
    const auto cycles = (std::max)(std::size_t{1U}, (std::min)(std::size_t{2048U}, 4U * mib / bytes) / count);
    for (const bool dynamic : {false, true}) {
        const char* const api = dynamic ? "dynamic" : "static";
        std::cout << sweep << ' ' << api << " bytes=" << bytes << " rows=" << count << std::endl;
        Samples samples{store, registry, bytes, count, dynamic};
        Times warmup{};
        samples.cycle(warmup, true);
        if (!smoke) {
            const int first = pairedRound == 0 ? 1 : pairedRound;
            const int last = pairedRound == 0 ? 5 : pairedRound;
            for (int round = first; round <= last; ++round) {
                Times t{};
                for (std::size_t c = 0U; c < cycles; ++c) {
                    samples.cycle(t, false);
                }
                const auto keys = static_cast<double>(cycles * count);
                const auto groups = keys / static_cast<double>(groupSize);
                output << sweep << ',' << api << ',' << bytes << ',' << count << ',' << round << ',' << cycles
                       << ',' << t.insert / keys << ',' << t.keyFind / keys << ',' << t.condFind / groups
                       << ',' << t.keyErase / keys << ',';
#if !defined(DSS_REFERENCE_STORE)
                output << t.condErase / groups;
#endif
                if (pairedRound != 0) {
                    output << ',' << t.usedBytes;
                }
                output << '\n';
            }
        }
    }
}
} // namespace

int main(int argc, char** argv) {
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
        benchmark(store, registry, output, "size", baseSize, 32U, smoke, pairedRound);
        for (std::size_t size = 32U; size <= mib; size *= 2U) {
            if (!smoke || size == 256U || size == 65536U) {
                benchmark(store, registry, output, "size", size, 32U, smoke, pairedRound);
            }
        }
        for (std::size_t count = 100U; count <= (smoke ? 100U : 100000U); count *= 10U) {
            benchmark(store, registry, output, "count", 256U, count, smoke, pairedRound);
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
