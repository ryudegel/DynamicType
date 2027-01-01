#pragma once

// Measure the public typed APIs. No timing thresholds are used as correctness checks.
#include "CShmRobustMutex.h"
#include "DssShmDataStore.h"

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

namespace typed_bench {
using Store = DSS::DssDomainShmStore;
using Data = DSS::CDynamicInstance;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;
using Order = std::vector<std::size_t>;
constexpr std::size_t mib = 1024U * 1024U;
constexpr std::size_t groupSize = 4U;
const std::string topic{"Size"};

inline void require(bool ok, const char* message) {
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

inline Order shuffled(std::size_t count) {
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

template<class Row>
class Samples final {
public:
    Samples(Store& db, const DSS::CTypeRegistry& registry, std::size_t bytes,
            std::size_t count, bool dynamic, Row (*makeRow)(std::size_t, std::size_t))
        : store_(db), bytes_(bytes), free_(db.free_shm_bytes()), keys_(shuffled(count)),
          groups_(shuffled(count / groupSize)) {
        require(count > 0U && count % groupSize == 0U, "invalid sample dimensions");
        rows_.reserve(count);
        if (dynamic) {
            result_ = Data::create(registry, Row::dss_type_name());
            require(result_ != nullptr, "dynamic output");
            instances_.reserve(count);
        }
        for (std::size_t i = 0U; i < count; ++i) {
            rows_.push_back(makeRow(i, bytes));
            if (dynamic) {
                auto data = Data::create(registry, Row::dss_type_name());
                require(data && data->from_cdr_buffer(rows_.back().to_cdr_buffer()), "dynamic input");
                instances_.push_back(std::move(data));
            }
        }
    }

    void prepareQueries() {
        fill();
        require(store_.count(topic) == rows_.size(), "insert count");
    }

    void queries(bool condition, bool verify) {
        if (condition) {
            for (const auto g : groups_) {
                findGroup(static_cast<std::int32_t>(g), verify);
            }
        } else {
            for (const auto i : keys_) {
                require(find(i), "key lookup");
                if (verify) {
                    const auto bytes = result_ ? result_->to_cdr_buffer() : output_.to_cdr_buffer();
                    require(bytes == rows_[i].to_cdr_buffer(), "wrong key result");
                }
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
        times.keyFind += elapsed([this, verify] { queries(false, verify); });
        times.condFind += elapsed([this, verify] { queries(true, verify); });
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
                const auto n = result_ ? store_.erase_by_cond(topic, Row::dss_type_name(), "zone", zone)
                    : store_.erase_by_cond_slot(topic, Row::COND_SLOT_zone, Row::make_cond_key_zone(zone));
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
            const auto matches = store_.find_by_cond(topic, Row::dss_type_name(), "zone", zone);
            require(matches.size() == groupSize, "dynamic condition count");
            if (verify) {
                for (const auto& row : matches) {
                    actual.push_back(row->to_cdr_buffer());
                }
            }
        } else {
            std::vector<Row> matches;
            require(store_.find_by_cond_static(topic, Row::COND_SLOT_zone,
                    Row::make_cond_key_zone(zone), matches) == groupSize, "static condition count");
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
        require(!find(keys_.front()) && store_.find_by_cond(topic, Row::dss_type_name(), "zone", 0).empty()
                && store_.find_by_cond(topic, Row::dss_type_name(), "state", 0).empty(), "stale index");
    }

    Store& store_;
    const std::size_t bytes_;
    std::size_t free_;
    const Order keys_, groups_;
    std::vector<Row> rows_;
    std::vector<std::shared_ptr<Data>> instances_;
    Row output_{};
    std::shared_ptr<Data> result_;
};

template<class Row>
void benchmark(Row (*makeRow)(std::size_t, std::size_t), Store& store, const DSS::CTypeRegistry& registry, std::ostream& output,
               const char* sweep, std::size_t bytes, std::size_t count, bool smoke, int pairedRound,
               bool reportKeys = false) {
    const auto cycles = (std::max)(std::size_t{1U}, (std::min)(std::size_t{2048U}, 4U * mib / bytes) / count);
    for (const bool dynamic : {false, true}) {
        const char* const api = dynamic ? "dynamic" : "static";
        std::cout << sweep << ' ' << api << " bytes=" << bytes << " rows=" << count << std::endl;
        Samples<Row> samples{store, registry, bytes, count, dynamic, makeRow};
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
                output << sweep << ',' << api << ',';
                if (reportKeys) {
                    output << Row::KEY_COUNT << ',';
                }
                output << bytes << ',' << count << ',' << round << ',' << cycles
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
} // namespace typed_bench
