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

struct DynamicShmRecord {
    ShmByteVector composite_key_bytes;
    std::array<ShmByteVector, MAX_COND_FIELDS> cond_bytes;
    ShmByteVector cdr_payload_bytes;

    explicit DynamicShmRecord(const ShmByteAllocator& alloc)
        : composite_key_bytes(alloc),
          cond_bytes{ShmByteVector(alloc), ShmByteVector(alloc),
                     ShmByteVector(alloc), ShmByteVector(alloc)},
          cdr_payload_bytes(alloc) {}
};

template <size_t CondSlot>
struct CondSlotExtractor {
    using result_type = const ShmByteVector&;
    result_type operator()(const DynamicShmRecord& rec) const noexcept {
        return rec.cond_bytes[CondSlot];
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

struct DynamicTopicTrait {
    using Allocator = bip::allocator<DynamicShmRecord, SegmentManager>;

    using Container = boost::multi_index::multi_index_container<
        DynamicShmRecord,
        bmi::indexed_by<
            bmi::hashed_unique<
                bmi::tag<tag_pk>,
                bmi::member<DynamicShmRecord, ShmByteVector, &DynamicShmRecord::composite_key_bytes>,
                ShmByteVectorHash, ShmByteVectorEqual
            >,
            bmi::ordered_non_unique<bmi::tag<tag_cond_0>, CondSlotExtractor<0>, ShmByteVectorLess>,
            bmi::ordered_non_unique<bmi::tag<tag_cond_1>, CondSlotExtractor<1>, ShmByteVectorLess>,
            bmi::ordered_non_unique<bmi::tag<tag_cond_2>, CondSlotExtractor<2>, ShmByteVectorLess>,
            bmi::ordered_non_unique<bmi::tag<tag_cond_3>, CondSlotExtractor<3>, ShmByteVectorLess>
        >,
        Allocator
    >;
};

using Container = DynamicTopicTrait::Container;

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
    std::unordered_map<std::string, Container*> topic_cache;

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

    Container* get_or_create_unlocked(const std::string& topic_name) {
        auto it = topic_cache.find(topic_name);
        if (it != topic_cache.end()) {
            return it->second;
        }
        DynamicTopicTrait::Allocator alloc(seg->get_segment_manager());
        Container* ptr = seg->find_or_construct<Container>((std::string("__dss_ordered_v2__") + topic_name).c_str())(alloc);
        topic_cache[topic_name] = ptr;
        return ptr;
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
        if (topic_name.empty() || schema_hash == 0) return false;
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
        tbl->push_back(std::move(rec));
        (void)get_or_create_unlocked(topic_name);
        verified_topic_hashes[topic_name] = schema_hash;
        return true;
    }

    bool verify_schema_for_read(const std::string& topic_name, const std::string& fq_type_name) {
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
    return impl_->get_or_create_unlocked(topic_name) != nullptr;
}

bool DssDomainShmStore::remove_segment(int domain_id) noexcept {
    const std::string shm_name = "domain_" + std::to_string(domain_id) + "_sm";
    const std::string mtx_name = shm_name + "_mtx";
    bool ok_shm = true;
#ifndef _WIN32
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
    const size_t clamped_conds = std::min(MAX_COND_FIELDS, num_conds);

    CShmRobustLockGuard lock(impl_->shm_mutex);
    Container* container = impl_->get_or_create_unlocked(topic_name);
    auto& pk_index = container->get<tag_pk>();
    auto it = pk_index.find(pk_bytes);

    if (it == pk_index.end()) {
        ShmByteAllocator byte_alloc(impl_->seg->get_segment_manager());
        DynamicShmRecord rec(byte_alloc);
        rec.composite_key_bytes.assign(pk_bytes.begin(), pk_bytes.end());
        rec.cdr_payload_bytes.assign(cdr_bytes.begin(), cdr_bytes.end());
        for (size_t s = 0; s < clamped_conds; ++s) {
            rec.cond_bytes[s].assign(cond_bytes[s].begin(), cond_bytes[s].end());
        }
        pk_index.insert(std::move(rec));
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
            pk_index.modify(it, [&](DynamicShmRecord& rec) {
                rec.cdr_payload_bytes.assign(cdr_bytes.begin(), cdr_bytes.end());
                for (size_t s = 0; s < clamped_conds; ++s) {
                    rec.cond_bytes[s].assign(cond_bytes[s].begin(), cond_bytes[s].end());
                }
            });
        }
    }
    return true;
}

std::vector<uint8_t> DssDomainShmStore::upsert(const std::string& topic_name, const CDynamicInstance& inst) {
    if (!impl_ || !inst.schema) {
        std::cerr << "  [DSS ERROR] Invalid instance schema in upsert()\n";
        return {};
    }

    if (impl_->registry) {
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

    upsert_raw(topic_name, pk_std, local_conds, num_conds, cdr_std);
    return cdr_std;
}

bool DssDomainShmStore::erase_raw_by_key(const std::string& topic_name, const std::vector<uint8_t>& pk_bytes) {
    if (!impl_) return false;
    CShmRobustLockGuard lock(impl_->shm_mutex);
    Container* container = impl_->get_or_create_unlocked(topic_name);
    auto& pk_index = container->get<tag_pk>();
    auto it = pk_index.find(pk_bytes);
    if (it == pk_index.end()) return false;
    pk_index.erase(it);
    return true;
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
    CShmRobustLockGuard lock(impl_->shm_mutex);
    Container* container = impl_->get_or_create_unlocked(topic_name);
    auto& pk_index = container->get<tag_pk>();
    auto it = pk_index.find(pk_bytes);
    if (it == pk_index.end()) return false;

    out_cdr.assign(it->cdr_payload_bytes.begin(), it->cdr_payload_bytes.end());
    return true;
}

bool DssDomainShmStore::find_by_key(const std::string& topic_name,
                                    const CDynamicInstance& key_probe,
                                    CDynamicInstance& out_reusable_inst)
{
    if (!impl_ || !key_probe.schema) return false;
    if (!impl_->verify_schema_for_read(topic_name, key_probe.schema->fq_name)) return false;
    std::vector<uint8_t> pk_bytes = key_probe.extract_composite_key_bytes();
    CShmRobustLockGuard lock(impl_->shm_mutex);
    Container* container = impl_->get_or_create_unlocked(topic_name);
    auto& pk_index = container->get<tag_pk>();
    auto it = pk_index.find(pk_bytes);
    if (it == pk_index.end()) return false;
    return out_reusable_inst.from_cdr_buffer(it->cdr_payload_bytes.data(), it->cdr_payload_bytes.size());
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

    CShmRobustLockGuard lock(impl_->shm_mutex);
    Container* container = impl_->get_or_create_unlocked(topic_name);

    auto collect_raw = [&](auto& cond_idx) {
        auto range = cond_idx.equal_range(search_bytes);
        for (auto it = range.first; it != range.second; ++it) {
            out_cdr_list.emplace_back(it->cdr_payload_bytes.begin(), it->cdr_payload_bytes.end());
        }
    };

    switch (cond_slot) {
        case 0: collect_raw(container->get<tag_cond_0>()); break;
        case 1: collect_raw(container->get<tag_cond_1>()); break;
        case 2: collect_raw(container->get<tag_cond_2>()); break;
        case 3: collect_raw(container->get<tag_cond_3>()); break;
        default: break;
    }
    return out_cdr_list.size();
}

size_t DssDomainShmStore::for_each_raw_cdr_by_cond_slot(
    const std::string& topic_name,
    size_t cond_slot,
    const std::vector<uint8_t>& search_bytes,
    const std::function<void(const uint8_t*, size_t)>& cb)
{
    if (!impl_ || !cb || cond_slot >= MAX_COND_FIELDS || search_bytes.empty()) return 0;
    size_t matched = 0;

    CShmRobustLockGuard lock(impl_->shm_mutex);
    Container* container = impl_->get_or_create_unlocked(topic_name);

    auto iterate_raw = [&](auto& cond_idx) {
        auto range = cond_idx.equal_range(search_bytes);
        for (auto it = range.first; it != range.second; ++it) {
            cb(it->cdr_payload_bytes.data(), it->cdr_payload_bytes.size());
            ++matched;
        }
    };

    switch (cond_slot) {
        case 0: iterate_raw(container->get<tag_cond_0>()); break;
        case 1: iterate_raw(container->get<tag_cond_1>()); break;
        case 2: iterate_raw(container->get<tag_cond_2>()); break;
        case 3: iterate_raw(container->get<tag_cond_3>()); break;
        default: break;
    }
    return matched;
}

bool DssDomainShmStore::find_first_raw_cdr_by_cond_slot(const std::string& topic_name,
                                                        size_t cond_slot,
                                                        const std::vector<uint8_t>& search_bytes,
                                                        std::vector<uint8_t>& out_cdr)
{
    if (!impl_ || cond_slot >= MAX_COND_FIELDS || search_bytes.empty()) return false;
    CShmRobustLockGuard lock(impl_->shm_mutex);
    Container* container = impl_->get_or_create_unlocked(topic_name);

    auto pick_first = [&](auto& cond_idx) -> bool {
        auto range = cond_idx.equal_range(search_bytes);
        if (range.first == range.second) return false;
        out_cdr.assign(range.first->cdr_payload_bytes.begin(), range.first->cdr_payload_bytes.end());
        return true;
    };

    switch (cond_slot) {
        case 0: return pick_first(container->get<tag_cond_0>());
        case 1: return pick_first(container->get<tag_cond_1>());
        case 2: return pick_first(container->get<tag_cond_2>());
        case 3: return pick_first(container->get<tag_cond_3>());
        default: return false;
    }
}

bool DssDomainShmStore::find_first_by_cond_slot(const std::string& topic_name,
                                                size_t cond_slot,
                                                const std::vector<uint8_t>& search_bytes,
                                                CDynamicInstance& out_reusable_inst)
{
    if (!impl_ || cond_slot >= MAX_COND_FIELDS || search_bytes.empty()) return false;
    CShmRobustLockGuard lock(impl_->shm_mutex);
    Container* container = impl_->get_or_create_unlocked(topic_name);

    auto pick_first = [&](auto& cond_idx) -> bool {
        auto range = cond_idx.equal_range(search_bytes);
        if (range.first == range.second) return false;
        return out_reusable_inst.from_cdr_buffer(range.first->cdr_payload_bytes.data(),
                                                 range.first->cdr_payload_bytes.size());
    };

    switch (cond_slot) {
        case 0: return pick_first(container->get<tag_cond_0>());
        case 1: return pick_first(container->get<tag_cond_1>());
        case 2: return pick_first(container->get<tag_cond_2>());
        case 3: return pick_first(container->get<tag_cond_3>());
        default: return false;
    }
}

size_t DssDomainShmStore::for_each_by_cond_slot(const std::string& topic_name,
                                                size_t cond_slot,
                                                const std::vector<uint8_t>& search_bytes,
                                                CDynamicInstance& reusable_cursor,
                                                const std::function<void(CDynamicInstance&)>& cb)
{
    if (!impl_ || !cb || cond_slot >= MAX_COND_FIELDS || search_bytes.empty()) return 0;
    size_t matched = 0;

    CShmRobustLockGuard lock(impl_->shm_mutex);
    Container* container = impl_->get_or_create_unlocked(topic_name);

    auto iterate_matches = [&](auto& cond_idx) {
        auto range = cond_idx.equal_range(search_bytes);
        for (auto it = range.first; it != range.second; ++it) {
            if (reusable_cursor.from_cdr_buffer(it->cdr_payload_bytes.data(), it->cdr_payload_bytes.size())) {
                cb(reusable_cursor);
                ++matched;
            }
        }
    };

    switch (cond_slot) {
        case 0: iterate_matches(container->get<tag_cond_0>()); break;
        case 1: iterate_matches(container->get<tag_cond_1>()); break;
        case 2: iterate_matches(container->get<tag_cond_2>()); break;
        case 3: iterate_matches(container->get<tag_cond_3>()); break;
        default: break;
    }
    return matched;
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

    CShmRobustLockGuard lock(impl_->shm_mutex);
    Container* container = impl_->get_or_create_unlocked(topic_name);

    auto collect_matches = [&](auto& cond_idx) {
        auto range = cond_idx.equal_range(search_bytes);
        for (auto it = range.first; it != range.second; ++it) {
            auto inst = CDynamicInstance::create(*impl_->registry, fq_type_name);
            if (inst && inst->from_cdr_buffer(it->cdr_payload_bytes.data(), it->cdr_payload_bytes.size())) {
                results.push_back(std::move(inst));
            }
        }
    };

    switch (cond_slot) {
        case 0: collect_matches(container->get<tag_cond_0>()); break;
        case 1: collect_matches(container->get<tag_cond_1>()); break;
        case 2: collect_matches(container->get<tag_cond_2>()); break;
        case 3: collect_matches(container->get<tag_cond_3>()); break;
        default: break;
    }
    return results;
}

size_t DssDomainShmStore::get_all_raw_cdr(const std::string& topic_name,
                                          std::vector<std::vector<uint8_t>>& out_cdr_list)
{
    out_cdr_list.clear();
    if (!impl_) return 0;
    CShmRobustLockGuard lock(impl_->shm_mutex);
    Container* container = impl_->get_or_create_unlocked(topic_name);
    out_cdr_list.reserve(container->size());
    for (const auto& rec : *container) {
        out_cdr_list.emplace_back(rec.cdr_payload_bytes.begin(), rec.cdr_payload_bytes.end());
    }
    return out_cdr_list.size();
}

std::vector<std::shared_ptr<CDynamicInstance>> DssDomainShmStore::get_all(
    const std::string& topic_name,
    const std::string& fq_type_name)
{
    std::vector<std::shared_ptr<CDynamicInstance>> results;
    if (!impl_ || !impl_->registry) return results;
    if (!impl_->verify_schema_for_read(topic_name, fq_type_name)) return results;
    CShmRobustLockGuard lock(impl_->shm_mutex);
    Container* container = impl_->get_or_create_unlocked(topic_name);
    results.reserve(container->size());

    for (const auto& rec : *container) {
        auto inst = CDynamicInstance::create(*impl_->registry, fq_type_name);
        if (inst && inst->from_cdr_buffer(rec.cdr_payload_bytes.data(), rec.cdr_payload_bytes.size())) {
            results.push_back(std::move(inst));
        }
    }
    return results;
}

size_t DssDomainShmStore::count(const std::string& topic_name) {
    if (!impl_) return 0;
    CShmRobustLockGuard lock(impl_->shm_mutex);
    return impl_->get_or_create_unlocked(topic_name)->size();
}

const std::string& DssDomainShmStore::domain_shm_name() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->domain_shm_name : kEmpty;
}

size_t DssDomainShmStore::free_shm_bytes() const noexcept {
    return (impl_ && impl_->seg) ? impl_->seg->get_free_memory() : 0;
}

uint64_t DssDomainShmStore::mutex_recovery_count() const noexcept {
    return impl_ ? impl_->shm_mutex.recovery_count() : 0;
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
