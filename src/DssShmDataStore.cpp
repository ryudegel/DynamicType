#include "DssShmDataStore.h"

#include "CShmRobustMutex.h"
#include "NativeTable.hpp"

#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace DSS {
namespace {
using native::Bytes;
using native::Conditions;
using native::Results;
using native::Schema;
using native::Table;
using Instances = std::vector<std::shared_ptr<CDynamicInstance>>;
static_assert(MAX_COND_FIELDS == 4U, "Revise the native segment format before extending indexes");

std::string domainName(const int domain, const CdrProfile profile)
{
    // Distinct namespace prevents a native process from overwriting old segments.
    if ((profile != CdrProfile::DssLegacy) && (profile != CdrProfile::Xcdr1Final)) {
        throw std::invalid_argument{"DSS: unsupported CDR profile"};
    }
    const auto base = "domain_" + std::to_string(domain) + "_sm_native_v2";
    return (profile == CdrProfile::Xcdr1Final) ? base + "_xcdr1" : base;
}

bool describe(const CTypeRegistry& registry, const TypeDescriptor& type, Schema& out)
{
    const auto keys{type.key_member_indices.size()};
    const auto conditions{type.cond_member_indices.size()};
    if ((keys > std::numeric_limits<std::uint32_t>::max()) || (conditions > MAX_COND_FIELDS)) {
        return false;
    }
    out = Schema{type.fq_name, registry.compute_type_hash(type.fq_name),
                 static_cast<std::uint32_t>(keys), static_cast<std::uint32_t>(conditions)};
    return out.hash != 0U;
}

} // namespace

struct DssDomainShmStore::Impl final {
    const std::string name;
    const CTypeRegistry* const registry;
    const CdrProfile profile;
    CShmRobustMutex mutex;
    Table table{};
    // Accessed only under the domain mutex. Cache committed, immutable metadata
    // by value, never a caller's registry or its borrowed descriptor address.
    std::unordered_map<std::string, Schema> registered{};

    Impl(const int domain, const std::size_t bytes, const CTypeRegistry* const types,
         const CdrProfile wire)
        : name{domainName(domain, wire)}, registry{types}, profile{wire}, mutex{name + "_mtx"}
    {
        const CShmRobustLockGuard guard{mutex};
        table.open(name, bytes);
    }

    static bool matches(const Schema& actual, const Schema& stored) noexcept
    {
        return (actual.hash == stored.hash) && (actual.keys == stored.keys) &&
               (actual.conditions == stored.conditions) && (actual.type == stored.type);
    }

    bool bind(const std::string& topic, const Schema& value)
    {
        const auto known{registered.find(topic)};
        if (known != registered.end()) {
            return matches(value, known->second);
        }
        if (!table.registerSchema(topic, value)) {
            return false;
        }
        static_cast<void>(registered.emplace(topic, value));
        return true;
    }

    // Unregistered static topics are permitted. Never cache a miss or a
    // placeholder, since another process can register a schema later.
    bool compatible(const std::string& topic, const CTypeRegistry* const types,
                    const std::string& type)
    {
        if (types == nullptr) {
            return false;
        }
        const auto* const descriptor{types->get_type(type)};
        if (descriptor == nullptr) {
            return false;
        }
        auto known{registered.find(topic)};
        if (known == registered.end()) {
            Schema stored{};
            if (!table.schema(topic, stored)) {
                return true;
            }
            known = registered.emplace(topic, std::move(stored)).first;
        }
        Schema actual{};
        return describe(*types, *descriptor, actual) && matches(actual, known->second) &&
               types->freeze_type(descriptor->fq_name);
    }

    Instances collect(const std::string& topic, const std::string& type,
                      const std::size_t column, const Bytes& target)
    {
        Results snapshot{};
        {
            const CShmRobustLockGuard guard{mutex};
            if (!compatible(topic, registry, type)) {
                return {};
            }
            static_cast<void>(table.select(topic, column, target, &snapshot, nullptr));
        }
        Instances values{};
        values.reserve(snapshot.size());
        for (const auto& bytes : snapshot) {
            auto value = CDynamicInstance::create(*registry, type);
            if (value != nullptr) {
                if (value->from_cdr_buffer(bytes, profile)) {
                    values.push_back(std::move(value));
                }
            }
        }
        return values;
    }
};

DssDomainShmStore::DssDomainShmStore(const int domain, const std::size_t size, const CTypeRegistry& registry)
    : DssDomainShmStore{domain, size, registry, CdrProfile::DssLegacy} {}

DssDomainShmStore::DssDomainShmStore(const int domain, const std::size_t size)
    : DssDomainShmStore{domain, size, CdrProfile::DssLegacy} {}

DssDomainShmStore::DssDomainShmStore(const int domain, const std::size_t size,
                                     const CTypeRegistry& registry, const CdrProfile profile)
    : impl_{std::make_unique<Impl>(domain, size, &registry, profile)} {}

DssDomainShmStore::DssDomainShmStore(const int domain, const std::size_t size, const CdrProfile profile)
    : impl_{std::make_unique<Impl>(domain, size, nullptr, profile)} {}

CdrProfile DssDomainShmStore::profile() const noexcept
{
    return impl_->profile;
}

DssDomainShmStore::~DssDomainShmStore() noexcept = default;

bool DssDomainShmStore::remove_segment(const int domain) noexcept
{
    return remove_segment(domain, CdrProfile::DssLegacy);
}

bool DssDomainShmStore::remove_segment(const int domain, const CdrProfile profile) noexcept
{
    bool success{false};
    try {
        const auto name = domainName(domain, profile);
        const auto mutex = name + "_mtx";
        if (native::Mapping::remove(name)) {
            success = CShmRobustMutex::remove(mutex);
        }
    } catch (...) {
        success = false;
    }
    return success;
}

bool DssDomainShmStore::ensure_topic(const std::string& topic)
{
    const CShmRobustLockGuard guard{impl_->mutex};
    return impl_->table.registerSchema(topic, {});
}

bool DssDomainShmStore::register_topic_type(const std::string& topic, const std::string& type)
{
    const auto* const types{impl_->registry};
    if ((types == nullptr) || topic.empty()) {
        return false;
    }
    const CShmRobustLockGuard guard{impl_->mutex};
    const auto* const descriptor{types->get_type(type)};
    Schema schema{};
    if (descriptor == nullptr) {
        return false;
    }
    if (!describe(*types, *descriptor, schema)) {
        return false;
    }
    if (!impl_->bind(topic, schema)) {
        return false;
    }
    return types->freeze_type(schema.type);
}

bool DssDomainShmStore::register_topic_schema_raw(const std::string& topic, const std::string& type,
                                                 const std::uint64_t hash, const std::uint32_t keys,
                                                 const std::uint32_t conditions)
{
    const CShmRobustLockGuard guard{impl_->mutex};
    if (hash == 0U) {
        return false;
    }
    return impl_->table.registerSchema(topic, Schema{type, hash, keys, conditions});
}

bool DssDomainShmStore::get_registered_topic_schema(const std::string& topic, std::string& type,
                                                    std::uint64_t& hash) const
{
    const CShmRobustLockGuard guard{impl_->mutex};
    Schema value{};
    const bool found{impl_->table.schema(topic, value)};
    type = std::move(value.type);
    hash = value.hash;
    return found;
}

bool DssDomainShmStore::upsert_raw(const std::string& topic, const Bytes& key,
                                  const Conditions& conditions, const std::size_t count,
                                  const Bytes& cdr)
{
    const CShmRobustLockGuard guard{impl_->mutex};
    return impl_->table.upsert(topic, key, conditions, count, cdr);
}

Bytes DssDomainShmStore::upsert(const std::string& topic, const CDynamicInstance& inst)
{
    const auto* const types{inst.get_registry_ptr()};
    if ((types == nullptr) || (inst.schema == nullptr) || topic.empty()) {
        return {};
    }
    Schema schema{};
    if (!describe(*types, *inst.schema, schema)) {
        return {};
    }
    if ((impl_->registry != nullptr) && (impl_->registry != types) &&
        (impl_->registry->compute_type_hash(schema.type) != schema.hash)) {
        return {};
    }
    const Bytes key{inst.extract_composite_key_bytes()};
    Bytes payload{inst.to_cdr_buffer(impl_->profile)};
    Conditions conditions{};
    for (std::size_t i{0U}; i < schema.conditions; ++i) {
        conditions.at(i) = inst.extract_cond_slot_bytes(i);
    }
    const CShmRobustLockGuard guard{impl_->mutex};
    if (!impl_->bind(topic, schema)) {
        return {};
    }
    if (!impl_->table.upsert(topic, key, conditions, schema.conditions, payload)) {
        payload.clear();
    }
    return payload;
}

bool DssDomainShmStore::erase_raw_by_key(const std::string& topic, const Bytes& key)
{
    const CShmRobustLockGuard guard{impl_->mutex};
    return impl_->table.erase(topic, Table::primary, key) == 1U;
}

bool DssDomainShmStore::erase_by_key(const std::string& topic, const CDynamicInstance& key)
{
    const CShmRobustLockGuard guard{impl_->mutex};
    if (key.schema == nullptr) {
        return false;
    }
    if (!impl_->compatible(topic, key.get_registry_ptr(), key.schema->fq_name)) {
        return false;
    }
    return impl_->table.erase(topic, Table::primary, key.extract_composite_key_bytes()) == 1U;
}

std::size_t DssDomainShmStore::erase_by_cond_slot(const std::string& topic, const std::size_t slot,
                                                 const Bytes& bytes)
{
    const CShmRobustLockGuard guard{impl_->mutex};
    return (slot < MAX_COND_FIELDS) ? impl_->table.erase(topic, slot + 1U, bytes) : 0U;
}

std::size_t DssDomainShmStore::erase_checked(const std::string& topic, const std::string& type,
                                             const std::size_t slot, const Bytes& bytes)
{
    const CShmRobustLockGuard guard{impl_->mutex};
    if (slot >= MAX_COND_FIELDS) {
        return 0U;
    }
    if (!impl_->compatible(topic, impl_->registry, type)) {
        return 0U;
    }
    return impl_->table.erase(topic, slot + 1U, bytes);
}

bool DssDomainShmStore::get_raw_cdr_by_key(const std::string& topic, const Bytes& key, Bytes& out)
{
    const CShmRobustLockGuard guard{impl_->mutex};
    return impl_->table.select(topic, Table::primary, key, nullptr, &out) == 1U;
}

bool DssDomainShmStore::find_by_key(const std::string& topic, const CDynamicInstance& key,
                                    CDynamicInstance& out)
{
    Bytes bytes{};
    {
        const CShmRobustLockGuard guard{impl_->mutex};
        if ((key.schema == nullptr) || (out.schema == nullptr) ||
            (key.schema->fq_name != out.schema->fq_name)) {
            return false;
        }
        const auto* const inputTypes{key.get_registry_ptr()};
        const auto* const outputTypes{out.get_registry_ptr()};
        if (!impl_->compatible(topic, inputTypes, key.schema->fq_name)) {
            return false;
        }
        if ((inputTypes != outputTypes) && !impl_->compatible(topic, outputTypes, out.schema->fq_name)) {
            return false;
        }
        if (impl_->table.select(topic, Table::primary, key.extract_composite_key_bytes(), nullptr, &bytes) == 0U) {
            return false;
        }
    }
    return out.from_cdr_buffer(bytes, impl_->profile);
}

std::shared_ptr<CDynamicInstance> DssDomainShmStore::find_by_key(const std::string& topic,
                                                                 const CDynamicInstance& key)
{
    if ((impl_->registry == nullptr) || (key.schema == nullptr)) {
        return {};
    }
    auto result = CDynamicInstance::create(*impl_->registry, key.schema->fq_name);
    if (result != nullptr) {
        if (!find_by_key(topic, key, *result)) {
            result.reset();
        }
    }
    return result;
}

std::size_t DssDomainShmStore::find_raw_cdr_by_cond_slot(const std::string& topic, const std::size_t slot,
                                                         const Bytes& key, Results& out)
{
    out.clear();
    const CShmRobustLockGuard guard{impl_->mutex};
    return (slot < MAX_COND_FIELDS) ? impl_->table.select(topic, slot + 1U, key, &out, nullptr) : 0U;
}

std::size_t DssDomainShmStore::for_each_raw_cdr_by_cond_slot(
    const std::string& topic, const std::size_t slot, const Bytes& key,
    const std::function<void(const std::uint8_t*, std::size_t)>& cb)
{
    if (!cb) {
        return 0U;
    }
    Results rows{};
    static_cast<void>(find_raw_cdr_by_cond_slot(topic, slot, key, rows));
    // Snapshot before invoking application code. Callbacks may re-enter the store.
    for (const auto& row : rows) {
        cb(row.data(), row.size());
    }
    return rows.size();
}

bool DssDomainShmStore::find_first_raw_cdr_by_cond_slot(const std::string& topic, const std::size_t slot,
                                                        const Bytes& key, Bytes& out)
{
    const CShmRobustLockGuard guard{impl_->mutex};
    if (slot >= MAX_COND_FIELDS) {
        return false;
    }
    return impl_->table.select(topic, slot + 1U, key, nullptr, &out) == 1U;
}

bool DssDomainShmStore::find_first_by_cond_slot(const std::string& topic, const std::size_t slot,
                                                const Bytes& key, CDynamicInstance& out)
{
    Bytes bytes{};
    {
        const CShmRobustLockGuard guard{impl_->mutex};
        if ((slot >= MAX_COND_FIELDS) || (out.schema == nullptr)) {
            return false;
        }
        if (!impl_->compatible(topic, out.get_registry_ptr(), out.schema->fq_name)) {
            return false;
        }
        if (impl_->table.select(topic, slot + 1U, key, nullptr, &bytes) == 0U) {
            return false;
        }
    }
    return out.from_cdr_buffer(bytes, impl_->profile);
}

std::size_t DssDomainShmStore::for_each_by_cond_slot(
    const std::string& topic, const std::size_t slot, const Bytes& key,
    CDynamicInstance& cursor, const std::function<void(CDynamicInstance&)>& cb)
{
    if ((!cb) || (slot >= MAX_COND_FIELDS) || (cursor.schema == nullptr)) {
        return 0U;
    }
    Results rows{};
    {
        const CShmRobustLockGuard guard{impl_->mutex};
        if (!impl_->compatible(topic, cursor.get_registry_ptr(), cursor.schema->fq_name)) {
            return 0U;
        }
        static_cast<void>(impl_->table.select(topic, slot + 1U, key, &rows, nullptr));
    }
    std::size_t count{0U};
    for (const auto& bytes : rows) {
        if (cursor.from_cdr_buffer(bytes, impl_->profile)) {
            cb(cursor);
            ++count;
        }
    }
    return count;
}

Instances DssDomainShmStore::find_by_cond_slot(const std::string& topic, const std::string& type,
                                               const std::size_t slot, const Bytes& key)
{
    return (slot < MAX_COND_FIELDS) ? impl_->collect(topic, type, slot + 1U, key) : Instances{};
}

std::size_t DssDomainShmStore::get_all_raw_cdr(const std::string& topic, Results& out)
{
    out.clear();
    const CShmRobustLockGuard guard{impl_->mutex};
    return impl_->table.select(topic, Table::all, {}, &out, nullptr);
}

Instances DssDomainShmStore::get_all(const std::string& topic, const std::string& type)
{
    return impl_->collect(topic, type, Table::all, {});
}

std::size_t DssDomainShmStore::count(const std::string& topic)
{
    const CShmRobustLockGuard guard{impl_->mutex};
    return impl_->table.select(topic, Table::all, {}, nullptr, nullptr);
}

const std::string& DssDomainShmStore::domain_shm_name() const noexcept
{
    return impl_->name;
}

std::size_t DssDomainShmStore::free_shm_bytes() const noexcept
{
    std::size_t bytes{0U};
    try {
        const CShmRobustLockGuard guard{impl_->mutex};
        bytes = impl_->table.available();
    } catch (...) {
        bytes = 0U;
    }
    return bytes;
}

std::uint64_t DssDomainShmStore::mutex_recovery_count() const noexcept
{
    return impl_->mutex.recovery_count();
}

const CTypeRegistry* DssDomainShmStore::get_registry_ptr() const noexcept
{
    return impl_->registry;
}

const TypeDescriptor* DssDomainShmStore::resolve_cond_type_and_slot(
    const std::string& type, const std::string& name, int& slot) const
{
    const auto* const registry{impl_->registry};
    const auto* const descriptor{(registry != nullptr) ? registry->get_type(type) : nullptr};
    slot = (descriptor != nullptr) ? descriptor->get_cond_slot(name) : -1;
    return ((slot >= 0) && (slot < static_cast<int>(MAX_COND_FIELDS))) ? descriptor : nullptr;
}
} // namespace DSS
