#include "DssShmDataStore.h"

#include "CShmRobustMutex.h"
#include "NativeTable.hpp"
#include "RegistryAccess.hpp"

#include <atomic>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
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

// One process-local scratch area per store. Its capacity is bounded after
// each read. No shared-memory pointer escapes the domain lock.
struct ReadBuffers final {
    static constexpr std::size_t maxRows{256U};
    Bytes key{};
    Bytes first{};
    Table::Prefix prefix{};
    Results rows{};
    Results headers{};
    void trim(const bool usedRows) noexcept
    {
        constexpr std::size_t maxBytes{4U * 1024U * 1024U};
        if (key.capacity() > 2048U) {
            Bytes{}.swap(key);
        }
        if (first.capacity() > (1024U * 1024U)) {
            Bytes{}.swap(first);
        }
        if (!usedRows) {
            return;
        }
        if (rows.capacity() > maxRows) {
            Results{}.swap(rows);
            Results{}.swap(headers);
        }
        std::size_t remaining{maxBytes};
        for (auto& row : rows) {
            if (row.capacity() > remaining) {
                Bytes{}.swap(row);
            } else {
                remaining -= row.capacity();
            }
        }
    }
};

struct ReadCache final {
    std::atomic_flag busy = ATOMIC_FLAG_INIT;
    ReadBuffers buffers{};
    std::size_t previousTail{0U};
};

// A concurrent reader or re-entrant callback gets private scratch immediately.
// A shared owner keeps the buffers alive through user callbacks and exceptions.
class ReadLease final {
public:
    explicit ReadLease(const std::shared_ptr<ReadCache>& cache) noexcept
        : cache_{cache->busy.test_and_set(std::memory_order_acquire) ? nullptr : cache},
          buffers_{(cache_ == nullptr) ? local_.emplace() : cache_->buffers}
    {
    }
    ReadLease(const ReadLease&) = delete;
    ReadLease& operator=(const ReadLease&) = delete;

    ~ReadLease() noexcept
    {
        if (cache_ != nullptr) {
            cache_->buffers.trim(usedRows_);
            cache_->busy.clear(std::memory_order_release);
        }
    }

    Bytes& key() noexcept
    {
        return buffers_.key;
    }

    Bytes& first() noexcept
    {
        return buffers_.first;
    }

    Table::Prefix& prefix() noexcept
    {
        return buffers_.prefix;
    }

    Results& headers() noexcept
    {
        return buffers_.headers;
    }

    Results& rows() noexcept
    {
        usedRows_ = true;
        return buffers_.rows;
    }

    // A fresh static result takes ownership of its large payloads. On
    // repeated sizes, replenish just the first empty slot outside the lock,
    // before the caller frees the batch. Never retain a second copy.
    void prepareNext(const std::size_t size) noexcept
    {
        if ((cache_ == nullptr) || (size < (16U * 1024U)) || (size > (1024U * 1024U))) {
            return;
        }
        auto& data{buffers_.rows};
        if (data.empty() || (data.capacity() > ReadBuffers::maxRows) || (data.front().capacity() != 0U)) {
            return;
        }
        const auto previous{std::exchange(cache_->previousTail, size)};
        if (previous == size) {
            try {
                data.front().reserve(size);
            } catch (const std::bad_alloc&) {
                // This read already succeeded. The next one can allocate on demand.
            }
        }
    }
private:
    bool usedRows_{false};
    const std::shared_ptr<ReadCache> cache_;
    std::optional<ReadBuffers> local_{};
    ReadBuffers& buffers_;
};
} // namespace

struct DssDomainShmStore::Impl final {
    const std::string name;
    const CTypeRegistry* const registry;
    const CdrProfile profile;
    CShmRobustMutex mutex;
    Table table{};
    const std::shared_ptr<ReadCache> cache{std::make_shared<ReadCache>()};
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

    const Schema* committedSchema(const std::string& topic) const
    {
        const auto known{registered.find(topic)};
        return (known == registered.end()) ? nullptr : &known->second;
    }

    bool bind(const std::string& topic, const Schema& value)
    {
        const auto* const known{committedSchema(topic)};
        if (known != nullptr) {
            return matches(value, *known);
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
                    const std::string& type, const std::size_t column = Table::all)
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
        // Compare the immutable metadata directly without allocating a type
        // name. Query the caller's registry on every read, including after
        // a dependency reload or reuse of a registry address.
        const auto& stored{known->second};
        if (((column < Table::all) && (column > stored.conditions)) ||
            (descriptor->fq_name != stored.type) ||
            (descriptor->key_member_indices.size() != stored.keys) ||
            (descriptor->cond_member_indices.size() != stored.conditions) || (stored.hash == 0U)) {
            return false;
        }
        return detail::RegistryAccess::match_and_freeze(*types, descriptor->fq_name, stored.hash);
    }

    // The returned object may outlive its store or be used on another
    // thread. Wait for the last owner before returning a large byte buffer.
    // A busy or expired cache simply loses the opportunity for reuse.
    struct SnapshotResult final {
        CDynamicInstance item;
        const std::weak_ptr<ReadCache> cache;
        const std::size_t index;

        SnapshotResult(CDynamicInstance&& source, const std::shared_ptr<ReadCache>& pool,
                       const std::size_t position) noexcept
            : item{std::move(source)}, cache{pool}, index{position} {}
        SnapshotResult(const SnapshotResult&) = delete;
        SnapshotResult& operator=(const SnapshotResult&) = delete;

        ~SnapshotResult() noexcept
        {
            const auto pool{cache.lock()};
            if (pool != nullptr) {
                ReadLease lease{pool};
                auto& rows{lease.rows()};
                if ((index < rows.size()) && (rows[index].capacity() == 0U)) {
                    item.release_snapshot(rows[index]);
                }
            }
        }
    };

    Instances collect(const std::string& topic, const std::string& type,
                      const std::size_t column, const Bytes& target)
    {
        ReadLease lease{cache};
        auto& snapshot{lease.rows()};
        // For small payloads copying costs less than tracking final release.
        // Limit recycling to a few rows per query because every return must
        // recheck the shared scratch budget.
        constexpr std::size_t recycleLimit{16U};
        Table::Split split{0U, lease.headers(), 16U * 1024U};
        std::size_t count{0U};
        {
            const CShmRobustLockGuard guard{mutex};
            if (!compatible(topic, registry, type, column)) {
                return {};
            }
            // Only an indexed word condition can return a directly owned tail.
            if ((column < Table::all) && (target.size() == sizeof(std::uint32_t))) {
                split.length = CDynamicInstance::fixed_octet_prefix(registry->get_type(type));
            }
            count = table.select(topic, column, target, &snapshot, nullptr, nullptr,
                                 (split.length != 0U) ? &split : nullptr);
        }
        Instances values{};
        values.reserve(count);
        // A nonzero octet prefix guarantees plain scalar fields followed
        // by a byte sequence. Its default instance has no shared children.
        // Keep one pristine instance for the last row and copy it before
        // decoding earlier rows. Never copy a decoded or rejected payload.
        std::shared_ptr<CDynamicInstance> prototype{};
        for (std::size_t i{0U}; i < count; ++i) {
            auto& bytes{snapshot.at(i)};
            if (!prototype) {
                prototype = CDynamicInstance::create(*registry, type);
            }
            if (prototype != nullptr) {
                auto value = ((split.length != 0U) && ((i + 1U) < count))
                    ? std::make_shared<CDynamicInstance>(*prototype) : std::exchange(prototype, nullptr);
                const auto* const head{((split.length != 0U) && (i < split.headers.size()))
                                           ? &split.headers.at(i) : nullptr};
                const bool valid{(head != nullptr) && !head->empty()
                                     ? value->from_snapshot(head->data(), head->size(), bytes, profile)
                                     : value->from_cdr_buffer(bytes, profile)};
                if (valid) {
                    if ((head != nullptr) && !head->empty() && (i < recycleLimit)) {
                        auto owner = std::make_shared<SnapshotResult>(std::move(*value), cache, i);
                        value = std::shared_ptr<CDynamicInstance>{owner, &owner->item};
                    }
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
    return impl_->table.upsert(topic, key, conditions, count, cdr, impl_->committedSchema(topic));
}

bool DssDomainShmStore::upsert_words(const std::string& topic, const Bytes& frame,
                                      const std::size_t keys,
                                      const std::array<std::size_t, MAX_COND_FIELDS>& conditions,
                                      const std::size_t count)
{
    const CShmRobustLockGuard guard{impl_->mutex};
    return impl_->table.upsertWords(topic, frame, keys, conditions, count, impl_->committedSchema(topic));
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
    if ((impl_->registry != nullptr) && (impl_->registry != types)) {
        if (impl_->registry->compute_type_hash(schema.type) != schema.hash) {
            return {};
        }
    }
    Bytes payload{inst.to_cdr_buffer(impl_->profile)};
    std::array<std::size_t, MAX_COND_FIELDS> slots{};
    if (inst.index_words(slots)) {
        const CShmRobustLockGuard guard{impl_->mutex};
        if (!impl_->bind(topic, schema)) {
            return {};
        }
        if (!impl_->table.upsertWords(topic, payload, schema.keys, slots, schema.conditions, &schema)) {
            payload.clear();
        }
        return payload;
    }
    const Bytes key{inst.extract_composite_key_bytes()};
    const auto write = [this, &topic, &schema, &key, &payload](const Conditions& conditions) {
        const CShmRobustLockGuard guard{impl_->mutex};
        if (!impl_->bind(topic, schema)) {
            payload.clear();
            return;
        }
        if (!impl_->table.upsert(topic, key, conditions, schema.conditions, payload, &schema)) {
            payload.clear();
        }
    };
    if (schema.conditions == 0U) {
        write(detail::empty_conditions());
    } else {
        Conditions conditions{};
        for (std::size_t i{0U}; i < schema.conditions; ++i) {
            conditions.at(i) = inst.extract_cond_slot_bytes(i);
        }
        write(conditions);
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

bool DssDomainShmStore::read_indexed_key(const std::string& topic,
                                        const std::function<void(Bytes&)>& encode,
                                        const std::function<bool(const Bytes&)>& decode)
{
    // Extract before taking the domain lock. The probe may alias the output.
    ReadLease lease{impl_->cache};
    encode(lease.key());
    if (!get_raw_cdr_by_key(topic, lease.key(), lease.first())) {
        return false;
    }
    return decode(lease.first());
}

bool DssDomainShmStore::read_split_key(const std::string& topic, const std::size_t prefix,
                                     const std::function<void(Bytes&)>& encode,
                                     const std::function<bool(const Bytes&, Bytes&)>& decode)
{
    ReadLease lease{impl_->cache};
    auto& key{lease.key()};
    auto& bytes{lease.first()};
    auto& head{lease.prefix()};
    encode(key);
    head.length = prefix;
    {
        const CShmRobustLockGuard guard{impl_->mutex};
        if (impl_->table.select(topic, Table::primary, key, nullptr, &bytes, &head) == 0U) {
            return false;
        }
    }
    // Keep the key sized for reuse on whole-frame reads. Only a split
    // frame needs the key buffer again, to hold its fixed prefix.
    if (head.length == 0U) {
        return decode({}, bytes);
    }
    key.assign(head.bytes.data(), head.bytes.data() + head.length);
    return decode(key, bytes);
}

bool DssDomainShmStore::get_raw_cdr_by_key(const std::string& topic, const Bytes& key, Bytes& out)
{
    const CShmRobustLockGuard guard{impl_->mutex};
    return impl_->table.select(topic, Table::primary, key, nullptr, &out) == 1U;
}

bool DssDomainShmStore::find_by_key(const std::string& topic, const CDynamicInstance& key,
                                    CDynamicInstance& out)
{
    ReadLease lease{impl_->cache};
    auto& bytes{lease.first()};
    auto& header{lease.prefix()};
    header.length = out.octet_prefix_size();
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
        if (inputTypes != outputTypes) {
            if (!impl_->compatible(topic, outputTypes, out.schema->fq_name)) {
                return false;
            }
        }
        key.extract_key_into(lease.key());
        auto* const tail{out.reusable_word_tail()};
        Table::Frame frame{};
        if ((tail != nullptr) && !tail->empty() && (header.length >= 4U) &&
            (header.length <= header.bytes.size()) &&
            (tail->size() <= (std::numeric_limits<std::uint32_t>::max() - header.length))) {
            frame.size = header.length + tail->size();
        }
        if (impl_->table.select(topic, Table::primary, lease.key(), nullptr, &bytes, &header,
                                nullptr, (frame.size < Table::Prefix::minimum) ? nullptr : &frame) == 0U) {
            return false;
        }
        if ((frame.data != nullptr) && (tail != nullptr)) {
            // The current tail already has the exact length. Validate the
            // prefix and count before replacing any fields. The final copy
            // cannot allocate or fail. Never call stream diagnostics here.
            if ((frame.data[0U] == 0U) && (frame.data[1U] == 1U)) {
                if (!out.from_snapshot(frame.data, header.length, *tail, impl_->profile)) {
                    return false;
                }
                static_cast<void>(std::memcpy(tail->data(), frame.data + header.length, tail->size()));
                return true;
            }
            // Let the decoder report invalid encapsulation outside the lock.
            header.length = 0U;
            bytes.assign(frame.data, frame.data + frame.size);
        }
    }
    // The fallback trades its old sequence buffer for the owned snapshot.
    // Validation and publication both run after releasing the domain mutex.
    return out.from_snapshot(header.bytes.data(), header.length, bytes, impl_->profile);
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
    return visit_condition_rows(topic, slot, key, [&cb](const Results& rows, std::size_t count) {
        for (std::size_t i{0U}; i < count; ++i) {
            const auto& row{rows.at(i)};
            cb(row.data(), row.size());
        }
    });
}

void DssDomainShmStore::visit_static_rows(const std::string& topic, const std::size_t slot,
                                        const Bytes& key, const std::size_t prefix,
                                        const std::function<void(Results&, const Results&, std::size_t)>& visit)
{
    visit_reusable_rows(topic, slot, key, prefix, {}, visit);
}

void DssDomainShmStore::visit_reusable_rows(const std::string& topic, const std::size_t slot,
    const Bytes& key, const std::size_t prefix, const std::function<void(Results&)>& prepare,
    const std::function<void(Results&, const Results&, std::size_t)>& visit)
{
    if (slot >= MAX_COND_FIELDS) {
        return;
    }
    ReadLease lease{impl_->cache};
    auto& rows{lease.rows()};
    if (prepare) {
        prepare(rows);
    }
    Table::Split split{prefix, lease.headers()};
    std::size_t count{0U};
    {
        const CShmRobustLockGuard guard{impl_->mutex};
        count = impl_->table.select(topic, slot + 1U, key, &rows, nullptr, nullptr, &split);
    }
    if (count > 0U) {
        const auto firstSize{rows.front().size()};
        visit(rows, split.headers, count);
        if (!prepare) {
            lease.prepareNext(firstSize);
        }
    }
}

std::size_t DssDomainShmStore::visit_condition_rows(const std::string& topic, const std::size_t slot,
                                                    const Bytes& key, const RowVisitor& visit)
{
    if (slot >= MAX_COND_FIELDS) {
        return 0U;
    }
    ReadLease lease{impl_->cache};
    auto& rows{lease.rows()};
    std::size_t count{0U};
    {
        const CShmRobustLockGuard guard{impl_->mutex};
        count = impl_->table.select(topic, slot + 1U, key, &rows, nullptr);
    }
    // Snapshot before invoking application code. Callbacks may re-enter the store.
    // Earlier reads may have left spare entries beyond the active prefix.
    if (count > 0U) {
        visit(rows, count);
    }
    return count;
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
    ReadLease lease{impl_->cache};
    auto& bytes{lease.first()};
    {
        const CShmRobustLockGuard guard{impl_->mutex};
        if ((slot >= MAX_COND_FIELDS) || (out.schema == nullptr)) {
            return false;
        }
        if (!impl_->compatible(topic, out.get_registry_ptr(), out.schema->fq_name, slot + 1U)) {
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
    ReadLease lease{impl_->cache};
    auto& rows{lease.rows()};
    std::size_t matched{0U};
    {
        const CShmRobustLockGuard guard{impl_->mutex};
        if (!impl_->compatible(topic, cursor.get_registry_ptr(), cursor.schema->fq_name, slot + 1U)) {
            return 0U;
        }
        matched = impl_->table.select(topic, slot + 1U, key, &rows, nullptr);
    }
    std::size_t count{0U};
    for (std::size_t i{0U}; i < matched; ++i) {
        const auto& bytes{rows.at(i)};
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
