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

int main() {
    constexpr int domain = 28761;
    constexpr size_t n = 10000;
    DSS::DssDomainShmStore::remove_segment(domain);
    int rc = 0;
    try {
        DSS::DssDomainShmStore store(domain, 64*1024*1024);
        const std::string topic = "baseline";
        std::array<Bytes, DSS::MAX_COND_FIELDS> cond{};
        Bytes payload(256, 42), out;
        std::vector<Bytes> keys;
        keys.reserve(n);
        for (size_t i = 0; i < n; ++i) keys.push_back(key(i));
        std::cout << "operation,count,mean_us,p50_us,p99_us,p999_us,max_us,ops_per_sec\n";
        measure("insert", n, [&](size_t i) {
            cond[0] = keys[i];
            return store.upsert_raw(topic, keys[i], cond, 1, payload);
        });
        if (store.count(topic) != n) throw std::runtime_error("insert count");
        payload[0] = 43;
        measure("update", n, [&](size_t i) {
            cond[0] = keys[i];
            return store.upsert_raw(topic, keys[i], cond, 1, payload);
        });
        measure("find_key", n, [&](size_t i) {
            return store.get_raw_cdr_by_key(topic, keys[i], out) && out == payload;
        });
        measure("find_cond_first", n, [&](size_t i) {
            return store.find_first_raw_cdr_by_cond_slot(topic, 0, keys[i], out) && out == payload;
        });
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
