// Single-threaded differential test for the internal table. The oracle uses
// ordered maps and exhaustive scans, independent of the table's page indexes.
#include "NativeTable.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {
using DSS::native::Bytes;
using DSS::native::Conditions;
using DSS::native::Mapping;
using DSS::native::Results;
using DSS::native::Table;

constexpr std::size_t steps = 25000U;
constexpr std::uint32_t seed = 951753U;

struct Sample {
    Bytes payload;
    Conditions conditions{};
    std::size_t count{};
};
using Rows = std::map<Bytes, Sample>;
using Model = std::map<std::string, Rows>;

void require(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

struct Segment final {
    const std::string name;
    ~Segment() noexcept { static_cast<void>(Mapping::remove(name)); }
};

std::string segment_name() {
#if defined(_WIN32)
    const auto pid = _getpid();
#else
    const auto pid = getpid();
#endif
    return "dss_table_model_" + std::to_string(pid) + "_" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
}

void check_open_guards() {
    const Segment segment{segment_name()};
    Table table;
    bool rejected = false;
    try {
        static_cast<void>(table.available());
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    require(rejected, "operation before open");
    table.open(segment.name, 4096U);
    const Bytes key{9U};
    const Bytes data{3U, 1U, 4U};
    require(table.upsert("T", key, {}, 0U, data), "seed before second open");
    rejected = false;
    try {
        table.open(segment.name, 65536U);
    } catch (const std::logic_error&) {
        rejected = true;
    }
    require(rejected, "second open on a live table");
    Bytes observed;
    require(table.select("T", Table::primary, key, nullptr, &observed) == 1U &&
            observed == data, "rejected open changed the original mapping");
}

void check_lifetime() {
    const Segment segment{segment_name()};
    constexpr std::size_t bytes{4096U};
    {
        Mapping owner;
        owner.open(segment.name, bytes);
        require(owner.created(), "create mapping");
        owner.data()[0] = 81U;
        Mapping peer;
        peer.open(segment.name, bytes);
        require(!peer.created() && peer.data()[0] == 81U, "attach existing mapping");
    }
    Mapping reopened;
    reopened.open(segment.name, bytes);
#if defined(_WIN32)
    require(reopened.created() && reopened.data()[0] == 0U, "last Windows view must release mapping");
#else
    require(!reopened.created() && reopened.data()[0] == 81U, "POSIX name persists until unlink");
#endif
}

// Include short binary keys, long fields crossing pages and repeated values.
Bytes field(std::size_t n) {
    std::size_t length = 0U;
    if ((n % 3U) == 1U) {
        length = 1U + (n % 17U);
    } else if ((n % 3U) == 2U) {
        length = 200U + (n % 320U);
    }
    return Bytes(length, static_cast<std::uint8_t>(n));
}

Bytes primary_key(std::size_t id) {
    Bytes result = field(id);
    result.push_back(static_cast<std::uint8_t>(id));
    return result;
}

void write_row(Table& table, Rows& rows, const std::string& topic, const Bytes& key,
               std::mt19937& random, std::size_t step) {
    Sample next{};
    next.payload.assign(1U + (random() % 1700U), static_cast<std::uint8_t>(step % 256U));
    next.count = random() % (next.conditions.size() + 1U);
    for (std::size_t j = 0U; j < next.count; ++j) {
        next.conditions.at(j) = field(random() % 11U);
    }
    const auto before = table.available();
    if (table.upsert(topic, key, next.conditions, next.count, next.payload)) {
        rows.insert_or_assign(key, std::move(next));
    } else {
        require(table.available() == before, "failed write consumed pages");
    }
    Bytes found;
    const auto expected = rows.find(key);
    const auto matched = table.select(topic, Table::primary, key, nullptr, &found);
    if (expected != rows.end()) {
        require(matched == 1U && found == expected->second.payload, "bad upsert or rollback");
    } else {
        require(matched == 0U, "failed write became visible");
    }
}

void scan(Table& table, Rows& rows, const std::string& topic, std::size_t column,
          const Bytes& target, bool remove) {
    Results expected;
    auto it = rows.begin();
    while (it != rows.end()) {
        const Sample& row = it->second;
        const bool hit = (column == Table::primary) ? it->first == target :
            ((column <= row.count) && (row.conditions.at(column - 1U) == target));
        if (hit) {
            expected.push_back(row.payload);
        }
        if (hit && remove) {
            it = rows.erase(it);
        } else {
            ++it;
        }
    }
    Results found;
    if (remove) {
        require(table.erase(topic, column, target) == expected.size(), "deleted count");
        require(table.select(topic, column, target, nullptr, nullptr) == 0U, "stale index");
    } else {
        require(table.select(topic, column, target, &found, nullptr) == expected.size(), "lookup count");
        std::sort(expected.begin(), expected.end());
        std::sort(found.begin(), found.end());
        require(found == expected, "lookup values");
    }
}

void check_reopen(const std::string& name, std::size_t capacity, const Model& model) {
    Table reader;
    reader.open(name, capacity);
    for (const auto& topic : model) {
        require(reader.select(topic.first, Table::all, {}, nullptr, nullptr) == topic.second.size(),
                "reopen count");
        for (const auto& entry : topic.second) {
            Bytes observed;
            require(reader.select(topic.first, Table::primary, entry.first, nullptr, &observed) == 1U &&
                    observed == entry.second.payload, "reopen content");
        }
    }
}

void exercise(std::size_t capacity, std::mt19937& random) {
    const Segment segment{segment_name()};
    Table table;
    table.open(segment.name, capacity);
    const auto initial = table.available();
    Model model;
    std::size_t step = 0U;
    try {
        for (; step < steps; ++step) {
            const auto length = ((random() % 3U) == 0U) ? 317U : 5U;
            const std::string topic(length, static_cast<char>('a' + (random() % 5U)));
            const Bytes key = primary_key(random() % 24U);
            const auto column = random() % Table::all;
            const auto op = random() % 10U;
            auto& rows = model[topic];
            if (op < 6U) {
                write_row(table, rows, topic, key, random, step);
            } else {
                const Bytes target = (column == Table::primary) ? key : field(random() % 11U);
                scan(table, rows, topic, column, target, op < 8U);
            }
            require(table.select(topic, Table::all, {}, nullptr, nullptr) == rows.size(), "topic count");
            if ((step % 501U) == 0U) {
                check_reopen(segment.name, capacity, model);
            }
        }
        check_reopen(segment.name, capacity, model);
        std::size_t remaining = 0U;
        for (const auto& topic : model) {
            for (const auto& entry : topic.second) {
                require(table.erase(topic.first, Table::primary, entry.first) == 1U, "final erase");
                ++remaining;
            }
        }
        require(remaining > 0U && initial == table.available(), "page reclamation");
    } catch (const std::exception& e) {
        throw std::runtime_error("capacity=" + std::to_string(capacity) +
            " step=" + std::to_string(step) + " " + e.what());
    }
    std::cout << "PASS  table model  bytes=" << capacity << " steps=" << steps << " seed=" << seed << '\n';
}
} // namespace

int main() {
    try {
        check_open_guards();
        check_lifetime();
        std::mt19937 random(seed);
        for (const auto capacity : std::array<std::size_t, 3U>{4096U, 20613U, 524288U}) {
            exercise(capacity, random);
        }
    } catch (const std::exception& e) {
        std::cerr << "table_model_test failed: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
