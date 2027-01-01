// Compile this one file twice against the two independently built libraries.
// stdout is a canonical binary trace. stderr reports timing and slot counters.
// No Boost headers or linkage are used by the replay driver.
#include "CShmRobustMutex.h"
#include "DssShmDataStore.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

namespace {
using Store = DSS::DssDomainShmStore;
using Bytes = std::vector<std::uint8_t>;
using List = std::vector<Bytes>;
using Clock = std::chrono::steady_clock;

struct Domain final {
    const int id{620000000 + static_cast<int>(DSS::CShmRobustMutex::current_pid() % 1000000)};
    ~Domain() noexcept { static_cast<void>(Store::remove_segment(id)); }
};

void number(std::size_t value) {
    for (std::size_t i = 0U; i < 4U; ++i) {
        if (std::putchar(static_cast<int>(value & 255U)) == EOF) {
            throw std::runtime_error{"trace write failed"};
        }
        value >>= 8U;
    }
}

void output(List& results) {
    // Hash indexes need not agree on the order of equivalent elements.
    std::sort(results.begin(), results.end());
    number(results.size());
    for (const auto& row : results) {
        number(row.size());
        if (std::fwrite(row.data(), 1U, row.size(), stdout) != row.size()) {
            throw std::runtime_error{"trace write failed"};
        }
    }
}

struct Metric final {
    std::uint64_t calls{0U};
    std::uint64_t ns{0U};
    template<class Func> auto measure(Func f) {
        const auto start = Clock::now();
        const auto result = f();
        const auto elapsed = Clock::now() - start;
        ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
        ++calls;
        return result;
    }
    void show(const char* name) const {
        if (calls == 0U) {
            throw std::runtime_error{"empty metric"};
        }
        std::cerr << name << " calls=" << calls << " mean_ns=" << (ns / calls) << '\n';
    }
};
Bytes group(std::uint32_t value) {
    return {0U, static_cast<std::uint8_t>(value % 17U), 0U, 255U};
}
} // namespace

int main() try {
#if defined(_WIN32)
    if (_setmode(_fileno(stdout), _O_BINARY) == -1) {
        throw std::runtime_error{"binary trace mode failed"};
    }
#endif
    const Domain domain{};
    Store store{domain.id, 8U * 1024U * 1024U};
    const std::array<std::string, 2U> topics{"D1", "D2"};
    std::mt19937 rnd{4179U};
    std::array<Metric, 4U> reads{};
    Metric write{}, get{}, erase{};
    List results;
    for (std::uint32_t i = 0U; i < 50000U; ++i) {
        const auto& topic = topics.at(rnd() % 2U);
        const auto id = rnd() % 512U;
        const Bytes key{static_cast<std::uint8_t>(id % 256U), 0U,
                        static_cast<std::uint8_t>(id / 256U), 0U};
        const auto action = rnd() % 10U;
        number(action);
        if (action < 5U) {
            std::array<Bytes, 4U> conditions{};
            for (auto& field : conditions) {
                field = group(static_cast<std::uint32_t>(rnd()));
            }
            Bytes payload(16U + (rnd() % 251U), static_cast<std::uint8_t>(i % 256U));
            std::copy(key.begin(), key.end(), payload.begin());
            payload.at(4U) = static_cast<std::uint8_t>(i / 256U);
            const bool ok = write.measure([&] {
                return store.upsert_raw(topic, key, conditions, 4U, payload);
            });
            if (!ok) {
                throw std::runtime_error{"unexpected capacity failure"};
            }
        } else if (action == 5U) {
            number(erase.measure([&] { return store.erase_raw_by_key(topic, key); }));
        } else if (action == 6U) {
            Bytes row;
            const bool found = get.measure([&] { return store.get_raw_cdr_by_key(topic, key, row); });
            results.clear();
            if (found) {
                results.push_back(std::move(row));
            }
            output(results);
        } else {
            const auto slot = rnd() % reads.size();
            const auto query = group(static_cast<std::uint32_t>(rnd()));
            number(reads.at(slot).measure([&] {
                return store.find_raw_cdr_by_cond_slot(topic, slot, query, results);
            }));
            output(results);
        }
        if ((i % 1024U) == 0U) {
            number(store.count(topic));
        }
    }
    for (const auto& topic : topics) {
        number(store.get_all_raw_cdr(topic, results));
        output(results);
        for (std::size_t slot = 0U; slot < reads.size(); ++slot) {
            for (std::uint32_t value = 0U; value < 17U; ++value) {
                number(store.find_raw_cdr_by_cond_slot(topic, slot, group(value), results));
                output(results);
            }
        }
    }
    if (std::fflush(stdout) != 0) {
        throw std::runtime_error{"trace flush failed"};
    }
    write.show("upsert");
    erase.show("erase");
    get.show("get");
    for (std::size_t slot = 0U; slot < reads.size(); ++slot) {
        reads.at(slot).show(("cond" + std::to_string(slot)).c_str());
    }
    std::cerr << "PASS 50000 operations, 2 topics, 4 non-unique indexes, seed=4179\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
