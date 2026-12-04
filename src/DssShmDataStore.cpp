#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include "DssShmDataStore.h"
#include "CShmRobustMutex.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <boost/interprocess/managed_windows_shared_memory.hpp>
#else
#include <boost/interprocess/managed_shared_memory.hpp>
#endif

#include <boost/interprocess/containers/vector.hpp>
#include <boost/multi_index_container.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/ordered_index.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/container_hash/hash.hpp>

#include <algorithm>
#include <cstring>
#include <iostream>
#include <unordered_map>
#include <variant>
#include <mutex>
#include <type_traits>
#include <utility>
#include <stdexcept>

#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

namespace DSS {

namespace {

namespace bip = boost::interprocess;
namespace bmi = boost::multi_index;

#ifdef _WIN32
using bim = bip::managed_windows_shared_memory;
#else
using bim = bip::managed_shared_memory;
#endif

using SegmentManager   = bim::segment_manager;
using ShmByteAllocator = bip::allocator<uint8_t, SegmentManager>;
using ShmByteVector    = bip::vector<uint8_t, ShmByteAllocator>;

// MSVC's zero-length std::array may instantiate a dummy element.
struct EmptyCondStorage {
    ShmByteVector& operator[](size_t) { throw std::out_of_range("no Cond fields"); }
    const ShmByteVector& operator[](size_t) const { throw std::out_of_range("no Cond fields"); }
};

template<size_t N>
struct DynamicShmRecord {
    static constexpr size_t cond_count = N;
    ShmByteVector composite_key_bytes;
    std::conditional_t<N == 0, EmptyCondStorage, std::array<ShmByteVector, N>> cond_bytes;
    ShmByteVector cdr_payload_bytes;
    template<size_t... I>
    DynamicShmRecord(const ShmByteAllocator& a, std::index_sequence<I...>)
        : composite_key_bytes(a), cond_bytes{(static_cast<void>(I), ShmByteVector(a))...},
          cdr_payload_bytes(a) {}
    explicit DynamicShmRecord(const ShmByteAllocator& a)
        : DynamicShmRecord(a, std::make_index_sequence<N>{}) {}
};

template<size_t N, size_t S>
struct CondSlotExtractor {
    using result_type = const ShmByteVector&;
    result_type operator()(const DynamicShmRecord<N>& r) const noexcept {
        return r.cond_bytes[S];
    }
};

inline std::size_t fast_byte_range_hash(const uint8_t* data, std::size_t len) noexcept {
    std::size_t h = 14695981039346656037ULL ^ len;
    while (len >= 8) {
        std::uint64_t word = 0;
        std::memcpy(&word, data, 8);
        h ^= word;
        h *= 1099511628211ULL;
        data += 8;
        len -= 8;
    }
    while (len > 0) {
        h ^= static_cast<std::size_t>(*data++);
        h *= 1099511628211ULL;
        --len;
    }
    return h ^ (h >> 32);
}

struct ShmByteVectorHash {
    std::size_t operator()(const ShmByteVector& v) const noexcept {
        return fast_byte_range_hash(v.data(), v.size());
    }
    std::size_t operator()(const std::vector<uint8_t>& v) const noexcept {
        return fast_byte_range_hash(v.data(), v.size());
    }
};

struct ShmByteVectorEqual {
    bool operator()(const ShmByteVector& a, const ShmByteVector& b) const noexcept {
        return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
    }
    bool operator()(const ShmByteVector& a, const std::vector<uint8_t>& b) const noexcept {
        return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
    }
    bool operator()(const std::vector<uint8_t>& a, const ShmByteVector& b) const noexcept {
        return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
    }
};

struct ShmByteVectorLess {
    template<class A, class B>
    bool operator()(const A& a, const B& b) const noexcept {
        return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
    }
};

struct tag_pk {};
struct tag_cond_0 {};
struct tag_cond_1 {};
struct tag_cond_2 {};
struct tag_cond_3 {};

template<size_t S> struct tag_cond {};
template<size_t N, class Seq> struct TopicIndices;
template<size_t N, size_t... S>
struct TopicIndices<N, std::index_sequence<S...>> {
    using Record = DynamicShmRecord<N>;
    using type = bmi::indexed_by<
        bmi::hashed_unique<bmi::tag<tag_pk>,
            bmi::member<Record, ShmByteVector, &Record::composite_key_bytes>,
            ShmByteVectorHash, ShmByteVectorEqual>,
        bmi::ordered_non_unique<bmi::tag<tag_cond<S>>, CondSlotExtractor<N,S>, ShmByteVectorLess>...>;
};
template<size_t N>
using Container = bmi::multi_index_container<DynamicShmRecord<N>,
    typename TopicIndices<N,std::make_index_sequence<N>>::type,
    bip::allocator<DynamicShmRecord<N>, SegmentManager>>;
using Topic = std::variant<Container<0>*, Container<1>*, Container<2>*, Container<3>*, Container<4>*>;

template<size_t N = 0, class C, class F>
bool visit_cond(C& c, size_t slot, F&& f) {
    if constexpr (N < C::value_type::cond_count) {
        if (slot == N) { f(c.template get<tag_cond<N>>()); return true; }
        return visit_cond<N+1>(c, slot, std::forward<F>(f));
    }
    return false;
}

class TimedTopicGuard {
    using Clock = std::chrono::steady_clock;
    CShmRobustMutex& mutex_;
    bool enabled_;
    Clock::time_point start_{}, acquired_{};
public:
    explicit TimedTopicGuard(CShmRobustMutex& m) : mutex_(m), enabled_(CShmRobustMutex::topic_timing_enabled()) {
        if (enabled_) start_ = Clock::now();
        mutex_.lock();
        if (enabled_) acquired_ = Clock::now();
    }
    ~TimedTopicGuard() noexcept {
        if (!enabled_) { mutex_.unlock(); return; }
        const auto end = Clock::now();
        mutex_.unlock();
        CShmRobustMutex::add_topic_timing(
            std::chrono::duration_cast<std::chrono::nanoseconds>(acquired_-start_).count(),
            std::chrono::duration_cast<std::chrono::nanoseconds>(end-acquired_).count());
    }
    TimedTopicGuard(const TimedTopicGuard&) = delete;
    TimedTopicGuard& operator=(const TimedTopicGuard&) = delete;
};

struct TopicSchemaRecord {
    ShmByteVector topic_name;
    ShmByteVector fq_type_name;
    uint64_t schema_hash = 0;
    uint32_t key_count = 0;
    uint32_t cond_count = 0;

    explicit TopicSchemaRecord(const ShmByteAllocator& alloc)
        : topic_name(alloc), fq_type_name(alloc) {}
};

using TopicSchemaAllocator = bip::allocator<TopicSchemaRecord, SegmentManager>;
using TopicSchemaTable     = bip::vector<TopicSchemaRecord, TopicSchemaAllocator>;

inline bool shm_bytes_equal_str(const ShmByteVector& v, const std::string& s) noexcept {
    return v.size() == s.size() && (s.empty() || std::memcmp(v.data(), s.data(), s.size()) == 0);
}

inline void assign_str_to_shm_bytes(ShmByteVector& dst, const std::string& s) {
    dst.assign(reinterpret_cast<const uint8_t*>(s.data()),
               reinterpret_cast<const uint8_t*>(s.data()) + s.size());
}

inline std::string shm_bytes_to_str(const ShmByteVector& v) {
    return std::string(reinterpret_cast<const char*>(v.data()), v.size());
}

static constexpr const char* SHM_SCHEMA_TABLE_NAME = "__dss_topic_schema_registry__";

} // namespace

struct DssDomainShmStore::Impl {
    int domain_id = 0;
    std::string domain_shm_name;
    std::string mutex_name;
    const CTypeRegistry* registry = nullptr;
    CShmRobustMutex shm_mutex;
    std::unique_ptr<bim> seg;
    struct TopicState {
        Topic data;
        CShmRobustMutex mutex;
        TopicState(Topic t, const std::string& name) : data(t), mutex(name) {}
    };
    mutable std::mutex cache_mutex;
    std::recursive_mutex schema_mutex;
    std::unordered_map<std::string, std::unique_ptr<TopicState>> topic_cache;
    static std::string topic_mutex_name(const std::string& domain, const std::string& topic) {
        // Encode every byte, avoiding sanitize_name aliases.
        static constexpr char hex[] = "0123456789abcdef";
        std::string name = domain + "_topic_v4_";
        for (unsigned char ch : topic) {
            name += hex[ch >> 4];
            name += hex[ch & 15];
        }
        if (name.size() > 180) {
            // Hash long names deterministically; a collision only shares a lock.
            uint64_t h = 14695981039346656037ULL;
            for (unsigned char ch : topic) { h ^= ch; h *= 1099511628211ULL; }
            name = domain + "_topic_v4_long_" + std::to_string(h);
        }
        return name;
    }

    Impl(int dom_id, size_t shm_size, const CTypeRegistry* reg)
        : domain_id(dom_id),
          domain_shm_name("domain_" + std::to_string(dom_id) + "_sm"),
          mutex_name(domain_shm_name + "_mtx"),
          registry(reg),
          shm_mutex(mutex_name)
    {
        CShmRobustLockGuard lock(shm_mutex);
        seg = std::make_unique<bim>(bip::open_or_create, domain_shm_name.c_str(), shm_size, nullptr);
    }

    TopicSchemaTable* schema_table_cache = nullptr;
    std::unordered_map<std::string, uint64_t> verified_topic_hashes;
    std::unordered_map<std::string, uint64_t> local_type_hash_cache;

    template<size_t N>
    Topic create_topic(const std::string& name) {
        using C = Container<N>;
        typename C::allocator_type alloc(seg->get_segment_manager());
        return seg->find_or_construct<C>(name.c_str())(alloc);
    }

    // A persistent count is selected only by registration or first write.
    // Read/ensure on an unknown topic must not fix its layout.
    // Caller holds the domain lock on cache misses.
    TopicState* get_topic_unlocked(const std::string& topic, size_t requested = MAX_COND_FIELDS+1) {
        std::lock_guard<std::mutex> guard(cache_mutex);
        auto it = topic_cache.find(topic);
        if (it != topic_cache.end())
            return requested <= MAX_COND_FIELDS && it->second->data.index() != requested ? nullptr : it->second.get();
        const auto mutex_name_for_topic = topic_mutex_name(domain_shm_name, topic);
        const auto name = std::string("__dss_v4_data__") + topic;
        const auto meta = std::string("__dss_v4_count__") + topic;
        auto count = seg->find<size_t>(meta.c_str()).first;
        if (!count) {
            if (requested > MAX_COND_FIELDS) return nullptr;
            count = seg->construct<size_t>(meta.c_str())(requested);
        }
        if (*count > MAX_COND_FIELDS || (requested <= MAX_COND_FIELDS && requested != *count)) return nullptr;
        Topic t;
        switch (*count) {
            case 0: t = create_topic<0>(name); break;
            case 1: t = create_topic<1>(name); break;
            case 2: t = create_topic<2>(name); break;
            case 3: t = create_topic<3>(name); break;
            case 4: t = create_topic<4>(name); break;
            default: return nullptr;
        }
        return topic_cache.emplace(topic, std::make_unique<TopicState>(t, mutex_name_for_topic)).first->second.get();
    }

    TopicState* get_topic(const std::string& topic, size_t requested = MAX_COND_FIELDS+1) {
        {
            std::lock_guard<std::mutex> guard(cache_mutex);
            auto it = topic_cache.find(topic);
            if (it != topic_cache.end())
                return requested <= MAX_COND_FIELDS && it->second->data.index() != requested
                    ? nullptr : it->second.get();
        }
        CShmRobustLockGuard lock(shm_mutex);
        return get_topic_unlocked(topic, requested);
    }

    TopicSchemaTable* get_or_create_schema_table_unlocked() {
        if (schema_table_cache) return schema_table_cache;
        TopicSchemaAllocator alloc(seg->get_segment_manager());
        schema_table_cache = seg->find_or_construct<TopicSchemaTable>(SHM_SCHEMA_TABLE_NAME)(alloc);
        return schema_table_cache;
    }

    uint64_t get_local_type_hash(const std::string& fq_type_name) {
        if (!registry) return 0;
        if (registry->is_type_frozen(fq_type_name)) {
            auto it = local_type_hash_cache.find(fq_type_name);
            if (it != local_type_hash_cache.end()) return it->second;
            uint64_t h = registry->compute_type_hash(fq_type_name);
            if (h != 0) local_type_hash_cache[fq_type_name] = h;
            return h;
        }
        return registry->compute_type_hash(fq_type_name);
    }

    bool register_or_verify_schema_raw_unlocked(const std::string& topic_name,
                                                const std::string& fq_type_name,
                                                uint64_t schema_hash,
                                                uint32_t key_count,
                                                uint32_t cond_count)
    {
        if (topic_name.empty() || schema_hash == 0 || cond_count > MAX_COND_FIELDS) return false;
        TopicSchemaTable* tbl = get_or_create_schema_table_unlocked();
        for (const auto& rec : *tbl) {
            if (shm_bytes_equal_str(rec.topic_name, topic_name)) {
                if (rec.schema_hash != schema_hash) {
                    std::cerr << "  [DSS ERROR] Schema mismatch for SHM topic '" << topic_name
                              << "': SHM registered type='" << shm_bytes_to_str(rec.fq_type_name)
                              << "' (hash=0x" << std::hex << rec.schema_hash
                              << "), local type='" << fq_type_name
                              << "' (hash=0x" << schema_hash << ")" << std::dec << "\n";
                    return false;
                }
                if (!get_topic_unlocked(topic_name, cond_count)) return false;
                verified_topic_hashes[topic_name] = schema_hash;
                return true;
            }
        }
        ShmByteAllocator balloc(seg->get_segment_manager());
        TopicSchemaRecord rec(balloc);
        assign_str_to_shm_bytes(rec.topic_name, topic_name);
        assign_str_to_shm_bytes(rec.fq_type_name, fq_type_name);
        rec.schema_hash = schema_hash;
        rec.key_count = key_count;
        rec.cond_count = cond_count;
        if (!get_topic_unlocked(topic_name, cond_count)) return false;
        tbl->push_back(std::move(rec));
        verified_topic_hashes[topic_name] = schema_hash;
        return true;
    }

    bool verify_schema_for_read(const std::string& topic_name, const std::string& fq_type_name) {
        std::lock_guard<std::recursive_mutex> guard(schema_mutex);
        if (!registry) return true;
        const TypeDescriptor* td = registry->get_type(fq_type_name);
        if (!td) return false;
        const uint64_t local_hash = get_local_type_hash(td->fq_name);
        if (local_hash == 0) return false;

        auto vit = verified_topic_hashes.find(topic_name);
        if (vit != verified_topic_hashes.end()) {
            if (vit->second != local_hash) {
                std::cerr << "  [DSS ERROR] Schema mismatch on read for SHM topic '" << topic_name
                          << "': expected hash=0x" << std::hex << vit->second
                          << ", got type='" << td->fq_name << "' hash=0x" << local_hash << std::dec << "\n";
                return false;
            }
            return true;
        }

        CShmRobustLockGuard lock(shm_mutex);
        TopicSchemaTable* tbl = get_or_create_schema_table_unlocked();
        for (const auto& rec : *tbl) {
            if (shm_bytes_equal_str(rec.topic_name, topic_name)) {
                if (rec.schema_hash != local_hash) {
                    std::cerr << "  [DSS ERROR] Schema mismatch on read for SHM topic '" << topic_name
                              << "': SHM type='" << shm_bytes_to_str(rec.fq_type_name)
                              << "' (hash=0x" << std::hex << rec.schema_hash
                              << "), local type='" << td->fq_name
                              << "' (hash=0x" << local_hash << ")" << std::dec << "\n";
                    return false;
                }
                registry->freeze_type(td->fq_name);
                local_type_hash_cache[td->fq_name] = local_hash;
                verified_topic_hashes[topic_name] = local_hash;
                return true;
            }
        }
        return true;
    }
};

DssDomainShmStore::DssDomainShmStore(int domain_id, size_t shm_size, const CTypeRegistry& registry)
    : impl_(std::make_unique<Impl>(domain_id, shm_size, &registry)) {}

DssDomainShmStore::DssDomainShmStore(int domain_id, size_t shm_size)
    : impl_(std::make_unique<Impl>(domain_id, shm_size, nullptr)) {}

DssDomainShmStore::~DssDomainShmStore() noexcept = default;

bool DssDomainShmStore::ensure_topic(const std::string& topic_name) {
    if (!impl_) return false;
    CShmRobustLockGuard lock(impl_->shm_mutex);
    return !topic_name.empty();
}

bool DssDomainShmStore::remove_segment(int domain_id) noexcept {
    const std::string shm_name = "domain_" + std::to_string(domain_id) + "_sm";
    const std::string mtx_name = shm_name + "_mtx";
    bool ok_shm = true;
#ifndef _WIN32
    // Offline cleanup only: all attached processes must have exited.
    try {
        bim segment(bip::open_only, shm_name.c_str());
        const std::string prefix = "__dss_v4_count__";
        for (auto it = segment.named_begin(); it != segment.named_end(); ++it) {
            const std::string name(it->name(), it->name_length());
            if (name.compare(0, prefix.size(), prefix) == 0)
                CShmRobustMutex::remove(Impl::topic_mutex_name(shm_name, name.substr(prefix.size())));
        }
    } catch (...) {
        // Missing segment or inaccessible metadata: still attempt removal.
    }
    ok_shm = bip::shared_memory_object::remove(shm_name.c_str());
#endif
    bool ok_mtx = CShmRobustMutex::remove(mtx_name);
    return ok_shm && ok_mtx;
}

bool DssDomainShmStore::register_topic_type(const std::string& topic_name, const std::string& fq_type_name) {
    if (!impl_ || !impl_->registry || topic_name.empty()) {
        std::cerr << "  [DSS ERROR] register_topic_type requires a valid CTypeRegistry and non-empty topic name.\n";
        return false;
    }
    std::lock_guard<std::recursive_mutex> schema_guard(impl_->schema_mutex);
    const TypeDescriptor* td = impl_->registry->get_type(fq_type_name);
    if (!td) {
        std::cerr << "  [DSS ERROR] register_topic_type: type '" << fq_type_name << "' not found in registry.\n";
        return false;
    }
    const uint64_t local_hash = impl_->get_local_type_hash(td->fq_name);
    if (local_hash == 0) return false;

    {
        CShmRobustLockGuard lock(impl_->shm_mutex);
        if (!impl_->register_or_verify_schema_raw_unlocked(
                topic_name,
                td->fq_name,
                local_hash,
                static_cast<uint32_t>(td->key_member_indices.size()),
                static_cast<uint32_t>(td->cond_member_indices.size())))
        {
            return false;
        }
    }
    impl_->registry->freeze_type(td->fq_name);
    impl_->local_type_hash_cache[td->fq_name] = local_hash;
    return true;
}

bool DssDomainShmStore::register_topic_schema_raw(const std::string& topic_name,
                                                  const std::string& fq_type_name,
                                                  uint64_t schema_hash,
                                                  uint32_t key_count,
                                                  uint32_t cond_count)
{
    if (!impl_) return false;
    std::lock_guard<std::recursive_mutex> schema_guard(impl_->schema_mutex);
    CShmRobustLockGuard lock(impl_->shm_mutex);
    return impl_->register_or_verify_schema_raw_unlocked(topic_name, fq_type_name, schema_hash, key_count, cond_count);
}

bool DssDomainShmStore::get_registered_topic_schema(const std::string& topic_name,
                                                    std::string& out_fq_type_name,
                                                    uint64_t& out_schema_hash) const
{
    out_fq_type_name.clear();
    out_schema_hash = 0;
    if (!impl_ || topic_name.empty()) return false;
    CShmRobustLockGuard lock(impl_->shm_mutex);
    TopicSchemaTable* tbl = impl_->get_or_create_schema_table_unlocked();
    for (const auto& rec : *tbl) {
        if (shm_bytes_equal_str(rec.topic_name, topic_name)) {
            out_fq_type_name = shm_bytes_to_str(rec.fq_type_name);
            out_schema_hash = rec.schema_hash;
            return true;
        }
    }
    return false;
}

bool DssDomainShmStore::upsert_raw(
    const std::string& topic_name,
    const std::vector<uint8_t>& pk_bytes,
    const std::array<std::vector<uint8_t>, MAX_COND_FIELDS>& cond_bytes,
    size_t num_conds,
    const std::vector<uint8_t>& cdr_bytes)
{
    if (!impl_) return false;
    if (num_conds > MAX_COND_FIELDS) return false;
    const size_t clamped_conds = num_conds;

    auto* topic = impl_->get_topic(topic_name, clamped_conds);
    if (!topic) return false;
    TimedTopicGuard lock(topic->mutex);
    return std::visit([&](auto* container) -> bool {
    auto& pk_index = container->template get<tag_pk>();
    auto it = pk_index.find(pk_bytes);

    if (it == pk_index.end()) {
        ShmByteAllocator byte_alloc(impl_->seg->get_segment_manager());
        typename std::remove_reference_t<decltype(*container)>::value_type rec(byte_alloc);
        rec.composite_key_bytes.assign(pk_bytes.begin(), pk_bytes.end());
        rec.cdr_payload_bytes.assign(cdr_bytes.begin(), cdr_bytes.end());
        for (size_t s = 0; s < clamped_conds; ++s) {
            rec.cond_bytes[s].assign(cond_bytes[s].begin(), cond_bytes[s].end());
        }
        return pk_index.insert(std::move(rec)).second;
    } else {
        bool cond_changed = false;
        ShmByteVectorEqual eq;
        for (size_t s = 0; s < clamped_conds; ++s) {
            if (!eq(it->cond_bytes[s], cond_bytes[s])) {
                cond_changed = true;
                break;
            }
        }
        if (!cond_changed) {
            auto& mutable_payload = const_cast<ShmByteVector&>(it->cdr_payload_bytes);
            mutable_payload.assign(cdr_bytes.begin(), cdr_bytes.end());
        } else {
            return pk_index.modify(it, [&](auto& rec) {
                rec.cdr_payload_bytes.assign(cdr_bytes.begin(), cdr_bytes.end());
                for (size_t s = 0; s < clamped_conds; ++s) {
                    rec.cond_bytes[s].assign(cond_bytes[s].begin(), cond_bytes[s].end());
                }
            });
        }
    }
    return true;
    }, topic->data);
}

std::vector<uint8_t> DssDomainShmStore::upsert(const std::string& topic_name, const CDynamicInstance& inst) {
    if (!impl_ || !inst.schema) {
        std::cerr << "  [DSS ERROR] Invalid instance schema in upsert()\n";
        return {};
    }

    if (impl_->registry) {
        std::lock_guard<std::recursive_mutex> schema_guard(impl_->schema_mutex);
        const uint64_t inst_hash = impl_->get_local_type_hash(inst.schema->fq_name);
        auto vit = impl_->verified_topic_hashes.find(topic_name);
        if (vit == impl_->verified_topic_hashes.end()) {
            if (!register_topic_type(topic_name, inst.schema->fq_name)) {
                return {};
            }
        } else if (inst_hash != 0 && vit->second != inst_hash) {
            std::cerr << "  [DSS ERROR] upsert(): schema hash mismatch for SHM topic '" << topic_name
                      << "' (registered=0x" << std::hex << vit->second
                      << ", instance type='" << inst.schema->fq_name << "' hash=0x" << inst_hash
                      << ")" << std::dec << "\n";
            return {};
        }
    }

    std::vector<uint8_t> pk_std = inst.extract_composite_key_bytes();
    std::vector<uint8_t> cdr_std = inst.to_cdr_buffer();

    const size_t num_conds = std::min(MAX_COND_FIELDS, inst.schema->cond_member_indices.size());
    std::array<std::vector<uint8_t>, MAX_COND_FIELDS> local_conds;
    for (size_t s = 0; s < num_conds; ++s) {
        local_conds[s] = inst.extract_cond_slot_bytes(s);
    }

    if (!upsert_raw(topic_name, pk_std, local_conds, num_conds, cdr_std)) return {};
    return cdr_std;
}

bool DssDomainShmStore::erase_raw_by_key(const std::string& topic_name, const std::vector<uint8_t>& pk_bytes) {
    if (!impl_) return false;
    auto* topic = impl_->get_topic(topic_name);
    if (!topic) return false;
    TimedTopicGuard lock(topic->mutex);
    return std::visit([&](auto* container) -> bool {
    auto& pk_index = container->template get<tag_pk>();
    auto it = pk_index.find(pk_bytes);
    if (it == pk_index.end()) return false;
    pk_index.erase(it);
    return true;
    }, topic->data);
}
bool DssDomainShmStore::erase_by_key(const std::string& topic_name, const CDynamicInstance& key_probe) {
    if (!key_probe.schema) return false;
    return erase_raw_by_key(topic_name, key_probe.extract_composite_key_bytes());
}

bool DssDomainShmStore::get_raw_cdr_by_key(const std::string& topic_name,
                                           const std::vector<uint8_t>& pk_bytes,
                                           std::vector<uint8_t>& out_cdr)
{
    if (!impl_) return false;
    auto* topic = impl_->get_topic(topic_name);
    if (!topic) return false;
    TimedTopicGuard lock(topic->mutex);
    return std::visit([&](auto* container) -> bool {
    auto& pk_index = container->template get<tag_pk>();
    auto it = pk_index.find(pk_bytes);
    if (it == pk_index.end()) return false;

    out_cdr.assign(it->cdr_payload_bytes.begin(), it->cdr_payload_bytes.end());
    return true;
    }, topic->data);
}
bool DssDomainShmStore::find_by_key(const std::string& topic_name,
                                    const CDynamicInstance& key_probe,
                                    CDynamicInstance& out_reusable_inst)
{
    if (!impl_ || !key_probe.schema) return false;
    if (!impl_->verify_schema_for_read(topic_name, key_probe.schema->fq_name)) return false;
    std::vector<uint8_t> pk_bytes = key_probe.extract_composite_key_bytes();
    auto* topic = impl_->get_topic(topic_name);
    if (!topic) return false;
    TimedTopicGuard lock(topic->mutex);
    return std::visit([&](auto* container) -> bool {
    auto& pk_index = container->template get<tag_pk>();
    auto it = pk_index.find(pk_bytes);
    if (it == pk_index.end()) return false;
    return out_reusable_inst.from_cdr_buffer(it->cdr_payload_bytes.data(), it->cdr_payload_bytes.size());
    }, topic->data);
}
std::shared_ptr<CDynamicInstance> DssDomainShmStore::find_by_key(const std::string& topic_name,
                                                                 const CDynamicInstance& key_probe)
{
    if (!impl_ || !impl_->registry || !key_probe.schema) return nullptr;
    if (!impl_->verify_schema_for_read(topic_name, key_probe.schema->fq_name)) return nullptr;
    std::vector<uint8_t> raw_cdr;
    if (!get_raw_cdr_by_key(topic_name, key_probe.extract_composite_key_bytes(), raw_cdr)) {
        return nullptr;
    }
    auto result = CDynamicInstance::create(*impl_->registry, key_probe.schema->fq_name);
    if (!result || !result->from_cdr_buffer(raw_cdr)) return nullptr;
    return result;
}

size_t DssDomainShmStore::find_raw_cdr_by_cond_slot(const std::string& topic_name,
                                                    size_t cond_slot,
                                                    const std::vector<uint8_t>& search_bytes,
                                                    std::vector<std::vector<uint8_t>>& out_cdr_list)
{
    out_cdr_list.clear();
    if (!impl_ || cond_slot >= MAX_COND_FIELDS || search_bytes.empty()) return 0;

    auto* topic = impl_->get_topic(topic_name);
    if (!topic) return 0;
    TimedTopicGuard lock(topic->mutex);
    return std::visit([&](auto* container) -> size_t {

    auto collect_raw = [&](auto& cond_idx) {
        auto range = cond_idx.equal_range(search_bytes);
        for (auto it = range.first; it != range.second; ++it) {
            out_cdr_list.emplace_back(it->cdr_payload_bytes.begin(), it->cdr_payload_bytes.end());
        }
    };

    visit_cond(*container, cond_slot, collect_raw);
    return out_cdr_list.size();
    }, topic->data);
}
size_t DssDomainShmStore::for_each_raw_cdr_by_cond_slot(
    const std::string& topic_name,
    size_t cond_slot,
    const std::vector<uint8_t>& search_bytes,
    const std::function<void(const uint8_t*, size_t)>& cb)
{
    if (!impl_ || !cb || cond_slot >= MAX_COND_FIELDS || search_bytes.empty()) return 0;
    size_t matched = 0;

    auto* topic = impl_->get_topic(topic_name);
    if (!topic) return 0;
    TimedTopicGuard lock(topic->mutex);
    return std::visit([&](auto* container) -> size_t {

    auto iterate_raw = [&](auto& cond_idx) {
        auto range = cond_idx.equal_range(search_bytes);
        for (auto it = range.first; it != range.second; ++it) {
            cb(it->cdr_payload_bytes.data(), it->cdr_payload_bytes.size());
            ++matched;
        }
    };

    visit_cond(*container, cond_slot, iterate_raw);
    return matched;
    }, topic->data);
}
bool DssDomainShmStore::find_first_raw_cdr_by_cond_slot(const std::string& topic_name,
                                                        size_t cond_slot,
                                                        const std::vector<uint8_t>& search_bytes,
                                                        std::vector<uint8_t>& out_cdr)
{
    if (!impl_ || cond_slot >= MAX_COND_FIELDS || search_bytes.empty()) return false;
    auto* topic = impl_->get_topic(topic_name);
    if (!topic) return false;
    TimedTopicGuard lock(topic->mutex);
    return std::visit([&](auto* container) -> bool {

    auto pick_first = [&](auto& cond_idx) -> bool {
        auto range = cond_idx.equal_range(search_bytes);
        if (range.first == range.second) return false;
        out_cdr.assign(range.first->cdr_payload_bytes.begin(), range.first->cdr_payload_bytes.end());
        return true;
    };

    bool found = false;
    visit_cond(*container, cond_slot, [&](auto& idx) { found = pick_first(idx); });
    return found;
    }, topic->data);
}
bool DssDomainShmStore::find_first_by_cond_slot(const std::string& topic_name,
                                                size_t cond_slot,
                                                const std::vector<uint8_t>& search_bytes,
                                                CDynamicInstance& out_reusable_inst)
{
    if (!impl_ || cond_slot >= MAX_COND_FIELDS || search_bytes.empty()) return false;
    auto* topic = impl_->get_topic(topic_name);
    if (!topic) return false;
    TimedTopicGuard lock(topic->mutex);
    return std::visit([&](auto* container) -> bool {

    auto pick_first = [&](auto& cond_idx) -> bool {
        auto range = cond_idx.equal_range(search_bytes);
        if (range.first == range.second) return false;
        return out_reusable_inst.from_cdr_buffer(range.first->cdr_payload_bytes.data(),
                                                 range.first->cdr_payload_bytes.size());
    };

    bool found = false;
    visit_cond(*container, cond_slot, [&](auto& idx) { found = pick_first(idx); });
    return found;
    }, topic->data);
}
size_t DssDomainShmStore::for_each_by_cond_slot(const std::string& topic_name,
                                                size_t cond_slot,
                                                const std::vector<uint8_t>& search_bytes,
                                                CDynamicInstance& reusable_cursor,
                                                const std::function<void(CDynamicInstance&)>& cb)
{
    if (!impl_ || !cb || cond_slot >= MAX_COND_FIELDS || search_bytes.empty()) return 0;
    size_t matched = 0;

    auto* topic = impl_->get_topic(topic_name);
    if (!topic) return 0;
    TimedTopicGuard lock(topic->mutex);
    return std::visit([&](auto* container) -> size_t {

    auto iterate_matches = [&](auto& cond_idx) {
        auto range = cond_idx.equal_range(search_bytes);
        for (auto it = range.first; it != range.second; ++it) {
            if (reusable_cursor.from_cdr_buffer(it->cdr_payload_bytes.data(), it->cdr_payload_bytes.size())) {
                cb(reusable_cursor);
                ++matched;
            }
        }
    };

    visit_cond(*container, cond_slot, iterate_matches);
    return matched;
    }, topic->data);
}
std::vector<std::shared_ptr<CDynamicInstance>> DssDomainShmStore::find_by_cond_slot(
    const std::string& topic_name,
    const std::string& fq_type_name,
    size_t cond_slot,
    const std::vector<uint8_t>& search_bytes)
{
    std::vector<std::shared_ptr<CDynamicInstance>> results;
    if (!impl_ || !impl_->registry || cond_slot >= MAX_COND_FIELDS || search_bytes.empty()) return results;
    if (!impl_->verify_schema_for_read(topic_name, fq_type_name)) return results;

    auto* topic = impl_->get_topic(topic_name);
    if (!topic) return results;
    TimedTopicGuard lock(topic->mutex);
    return std::visit([&](auto* container) -> std::vector<std::shared_ptr<CDynamicInstance>> {

    auto collect_matches = [&](auto& cond_idx) {
        auto range = cond_idx.equal_range(search_bytes);
        for (auto it = range.first; it != range.second; ++it) {
            auto inst = CDynamicInstance::create(*impl_->registry, fq_type_name);
            if (inst && inst->from_cdr_buffer(it->cdr_payload_bytes.data(), it->cdr_payload_bytes.size())) {
                results.push_back(std::move(inst));
            }
        }
    };

    visit_cond(*container, cond_slot, collect_matches);
    return results;
    }, topic->data);
}
size_t DssDomainShmStore::get_all_raw_cdr(const std::string& topic_name,
                                          std::vector<std::vector<uint8_t>>& out_cdr_list)
{
    out_cdr_list.clear();
    if (!impl_) return 0;
    auto* topic = impl_->get_topic(topic_name);
    if (!topic) return 0;
    TimedTopicGuard lock(topic->mutex);
    return std::visit([&](auto* container) -> size_t {
    out_cdr_list.reserve(container->size());
    for (const auto& rec : *container) {
        out_cdr_list.emplace_back(rec.cdr_payload_bytes.begin(), rec.cdr_payload_bytes.end());
    }
    return out_cdr_list.size();
    }, topic->data);
}
std::vector<std::shared_ptr<CDynamicInstance>> DssDomainShmStore::get_all(
    const std::string& topic_name,
    const std::string& fq_type_name)
{
    std::vector<std::shared_ptr<CDynamicInstance>> results;
    if (!impl_ || !impl_->registry) return results;
    if (!impl_->verify_schema_for_read(topic_name, fq_type_name)) return results;
    auto* topic = impl_->get_topic(topic_name);
    if (!topic) return results;
    TimedTopicGuard lock(topic->mutex);
    return std::visit([&](auto* container) -> std::vector<std::shared_ptr<CDynamicInstance>> {
    results.reserve(container->size());

    for (const auto& rec : *container) {
        auto inst = CDynamicInstance::create(*impl_->registry, fq_type_name);
        if (inst && inst->from_cdr_buffer(rec.cdr_payload_bytes.data(), rec.cdr_payload_bytes.size())) {
            results.push_back(std::move(inst));
        }
    }
    return results;
    }, topic->data);
}
size_t DssDomainShmStore::count(const std::string& topic_name) {
    if (!impl_) return 0;
    auto* topic = impl_->get_topic(topic_name);
    if (!topic) return 0;
    TimedTopicGuard lock(topic->mutex);
    return std::visit([](auto* p) { return p->size(); }, topic->data);
}

const std::string& DssDomainShmStore::domain_shm_name() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->domain_shm_name : kEmpty;
}

size_t DssDomainShmStore::free_shm_bytes() const noexcept {
    return (impl_ && impl_->seg) ? impl_->seg->get_free_memory() : 0;
}

uint64_t DssDomainShmStore::mutex_recovery_count() const noexcept {
    if (!impl_) return 0;
    std::lock_guard<std::mutex> guard(impl_->cache_mutex);
    uint64_t total = impl_->shm_mutex.recovery_count();
    for (const auto& entry : impl_->topic_cache) total += entry.second->mutex.recovery_count();
    return total;
}

const CTypeRegistry* DssDomainShmStore::get_registry_ptr() const noexcept {
    return impl_ ? impl_->registry : nullptr;
}

const TypeDescriptor* DssDomainShmStore::resolve_cond_type_and_slot(
    const std::string& fq_type_name,
    const std::string& cond_field_name,
    int& out_slot) const
{
    out_slot = -1;
    if (!impl_ || !impl_->registry) return nullptr;
    const TypeDescriptor* td = impl_->registry->get_type(fq_type_name);
    if (!td) {
        std::cerr << "  [DSS ERROR] Type not found: " << fq_type_name << "\n";
        return nullptr;
    }
    int slot = td->get_cond_slot(cond_field_name);
    if (slot < 0 || slot >= static_cast<int>(MAX_COND_FIELDS)) {
        std::cerr << "  [DSS ERROR] Field '" << cond_field_name << "' is not marked with @cond\n";
        return nullptr;
    }
    out_slot = slot;
    return td;
}

} // namespace DSS
