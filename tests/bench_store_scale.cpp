#include "DssShmDataStore.h"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <stdexcept>

using Clock = std::chrono::steady_clock;
using Bytes = std::vector<uint8_t>;

static Bytes key(size_t n) {
    Bytes b(8);
    for (size_t i = 0; i < b.size(); ++i)
        b[i] = static_cast<uint8_t>(static_cast<uint64_t>(n) >> (8*i));
    return b;
}

template<class F>
void measure(const char* op, size_t n, F f) {
    std::vector<double> samples;
    samples.reserve(n);
    auto start = Clock::now();
    for (size_t i = 0; i < n; ++i) {
        auto t = Clock::now();
        if (!f(i)) throw std::runtime_error(op);
        samples.push_back(std::chrono::duration<double, std::micro>(Clock::now()-t).count());
    }
    double seconds = std::chrono::duration<double>(Clock::now()-start).count();
    std::sort(samples.begin(), samples.end());
    double sum = 0;
    for (double x : samples) sum += x;
    auto q = [&](double p) { return samples[static_cast<size_t>(p*(n-1))]; };
    std::cout << op << ',' << n << ',' << sum/n << ',' << q(.50) << ','
              << q(.99) << ',' << q(.999) << ',' << samples.back() << ',' << n/seconds << '\n';
}

int main(int argc, char** argv) {
    const int domain = 28762;
    const size_t n = argc > 1 ? std::stoull(argv[1]) : 100000;
    const size_t bytes = argc > 2 ? std::stoull(argv[2]) : 256;
    const size_t nc = argc > 3 ? std::stoull(argv[3]) : 1;
    if (nc > DSS::MAX_COND_FIELDS || n == 0 || n > 1000000 || bytes == 0 || bytes > 65536 ||
        static_cast<uint64_t>(n) * (bytes + 1024ULL) > 1500000000ULL) {
        std::cerr << "Unsupported benchmark size\n";
        return 2;
    }
    const size_t segment = n * (bytes + 1024) + 16*1024*1024;
    std::cout << "records=" << n << ",payload=" << bytes << ",conds=" << nc << ",segment=" << segment << '\n';
    DSS::DssDomainShmStore::remove_segment(domain);
    int rc = 0;
    try {
        DSS::DssDomainShmStore store(domain, segment);
        const std::string topic = "baseline";
        std::array<Bytes, DSS::MAX_COND_FIELDS> cond{};
        Bytes payload(bytes, 42), out;
        std::vector<Bytes> keys;
        keys.reserve(n);
        for (size_t i = 0; i < n; ++i) keys.push_back(key(i));
        std::cout << "operation,count,mean_us,p50_us,p99_us,p999_us,max_us,ops_per_sec\n";
        measure("insert", n, [&](size_t i) {
            for (size_t s = 0; s < nc; ++s) cond[s] = key(i + s*n);
            return store.upsert_raw(topic, keys[i], cond, nc, payload);
        });
        if (store.count(topic) != n) throw std::runtime_error("insert count");
        payload[0] = 43;
        measure("update", n, [&](size_t i) {
            for (size_t s = 0; s < nc; ++s) cond[s] = key(i + s*n);
            return store.upsert_raw(topic, keys[i], cond, nc, payload);
        });
        measure("find_key", n, [&](size_t i) {
            return store.get_raw_cdr_by_key(topic, keys[i], out) && out == payload;
        });
        for (size_t s = 0; s < nc; ++s) {
            const auto op = "find_cond_first_" + std::to_string(s);
            measure(op.c_str(), n, [&](size_t i) {
                return store.find_first_raw_cdr_by_cond_slot(topic, s, key(i+s*n), out) && out == payload;
            });
        }
        measure("find_miss", n, [&](size_t i) {
            return !store.get_raw_cdr_by_key(topic, key(n+i), out);
        });
        if (nc) {
        measure("update_cond", n, [&](size_t i) {
            for (size_t s = 0; s < nc; ++s) cond[s] = key(i % 100 + s*n);
            return store.upsert_raw(topic, keys[i], cond, nc, payload);
        });
        // Separate traversal from allocation/copy and result validation.
        measure("cond_traverse", 100, [&](size_t i) {
            size_t seen = 0;
            const size_t expected = n / 100 + (i < n % 100 ? 1 : 0);
            const auto count = store.for_each_raw_cdr_by_cond_slot(topic, 0, key(i),
                [&](const uint8_t*, size_t len) { if (len == bytes) ++seen; });
            return count == expected && seen == expected;
        });
        std::vector<Bytes> matches;
        measure("cond_copy", 100, [&](size_t i) {
            const size_t expected = n / 100 + (i < n % 100 ? 1 : 0);
            return store.find_raw_cdr_by_cond_slot(topic, 0, key(i), matches) == expected
                && matches.size() == expected;
        });
        measure("cond_validate", 100, [&](size_t) {
            return std::all_of(matches.begin(), matches.end(),
                [&](const Bytes& b) { return b == payload; });
        });
        measure("find_cond_all", 100, [&](size_t i) {
            matches.clear();
            const size_t expected = n / 100 + (i < n % 100 ? 1 : 0);
            return store.find_raw_cdr_by_cond_slot(topic, 0, key(i), matches) == expected
                && matches.size() == expected
                && std::all_of(matches.begin(), matches.end(), [&](const Bytes& b) { return b == payload; });
        });
        }
        std::cout << "free_shm_bytes=" << store.free_shm_bytes() << '\n';
        measure("erase", n, [&](size_t i) {
            return store.erase_raw_by_key(topic, keys[i]);
        });
        if (store.count(topic) != 0) throw std::runtime_error("erase count");
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        rc = 1;
    }
    DSS::DssDomainShmStore::remove_segment(domain);
    return rc;
}
