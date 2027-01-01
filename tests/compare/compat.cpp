// One executable per native library. The original creator holds the mapping
// open throughout the peer call, including on Windows.
#include "CShmRobustMutex.h"
#include "DssShmDataStore.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Store = DSS::DssDomainShmStore;
using Bytes = std::vector<std::uint8_t>;
constexpr std::size_t capacity = 4U * 1024U * 1024U;
const std::string topic{"revision"};
const Bytes small{9U, 0U, 7U};

struct Domain final {
    const int id = 710000000 + static_cast<int>(DSS::CShmRobustMutex::current_pid() % 1000000) * 100
        + static_cast<int>(std::chrono::steady_clock::now().time_since_epoch().count() % 100);
    ~Domain() noexcept { static_cast<void>(Store::remove_segment(id)); }
};

void require(bool ok, const char* why) {
    if (!ok) {
        throw std::runtime_error(why);
    }
}

Bytes large(bool changed) {
    Bytes result(changed ? 131073U : 65539U);
    for (std::size_t i = 0; i < result.size(); ++i) {
        result[i] = static_cast<std::uint8_t>((i * 23U + i / 251U) % 256U);
    }
    return result;
}

void writeLarge(Store& db, bool changed) {
    std::array<Bytes, DSS::MAX_COND_FIELDS> conditions{};
    conditions[0] = changed ? Bytes{4U} : Bytes{3U};
    require(db.upsert_raw(topic, {1U}, conditions, 1U, large(changed)), "large write");
}

void check(Store& db, bool changed) {
    Bytes row;
    const auto expected = large(changed);
    require(db.count(topic) == (changed ? 1U : 2U), "row count");
    require(db.get_raw_cdr_by_key(topic, {1U}, row) && row == expected, "large read");
    const bool found = db.get_raw_cdr_by_key(topic, {2U}, row);
    require(changed ? !found : found && row == small, "small read");
    std::vector<Bytes> rows;
    require(db.find_raw_cdr_by_cond_slot(topic, 0U, changed ? Bytes{4U} : Bytes{3U}, rows) == 1U
            && rows.at(0) == expected, "condition read");
    require(db.find_raw_cdr_by_cond_slot(topic, 0U, changed ? Bytes{3U} : Bytes{4U}, rows) == 0U,
            "stale condition");
}

void hold(bool expectChange) {
    const Domain domain{};
    Store db(domain.id, capacity);
    const auto free = db.free_shm_bytes();
    writeLarge(db, false);
    require(db.upsert_raw(topic, {2U}, {}, 0U, small), "small write");
    check(db, false);
    std::cout << domain.id << std::endl;
    std::string signal;
    require(std::getline(std::cin, signal) && signal == "verify", "peer failed");
    Store reopened(domain.id, capacity);
    check(reopened, expectChange);
    require(db.erase_raw_by_key(topic, {1U}), "large cleanup");
    if (!expectChange) {
        require(db.erase_raw_by_key(topic, {2U}), "small cleanup");
    }
    require(db.count(topic) == 0U && db.free_shm_bytes() == free, "reclaim");
}
} // namespace

int main(int argc, char** argv) try {
    require(argc >= 2, "missing mode");
    const std::string mode{argv[1]};
    if (mode == "hold-v1" || mode == "hold-v2") {
        hold(mode == "hold-v1");
    } else {
        require(argc == 3, "missing domain");
        const int domain = std::stoi(argv[2]);
        if (mode == "update") {
            Store db(domain, capacity);
            check(db, false);
            writeLarge(db, true);
            require(db.erase_raw_by_key(topic, {2U}), "peer erase");
            check(db, true);
        } else {
            require(mode == "reject", "invalid mode");
            try {
                Store db(domain, capacity);
            } catch (const std::runtime_error& e) {
                require(std::string{e.what()} == "DSS: invalid native segment or damaged page chain",
                        "unexpected open error");
                return 0;
            }
            throw std::runtime_error("legacy reader accepted new segment");
        }
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << "Compatibility check failed: " << e.what() << '\n';
    return 1;
}
