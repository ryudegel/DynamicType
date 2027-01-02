#ifndef DSS_SHM_DATA_STORE_H
#define DSS_SHM_DATA_STORE_H

#include "DssExport.h"
#include "CDynamicInstance.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <type_traits>
#include <utility>
#include <memory>
#include <string>
#include <vector>

DSS_PUSH_DLL_WARNINGS

namespace DSS {

inline constexpr std::size_t MAX_COND_FIELDS{4U};

namespace detail {
// Generators preceding the optional profile flag use the DSS legacy format.
template<typename StaticT, typename = void>
struct StaticProfile {
    static constexpr CdrProfile value{CdrProfile::DssLegacy};
};

template<typename StaticT>
struct StaticProfile<StaticT, std::void_t<decltype(StaticT::XCDR1_OPTIONAL)>> {
    static constexpr CdrProfile value{StaticT::XCDR1_OPTIONAL
        ? CdrProfile::Xcdr1Final : CdrProfile::DssLegacy};
};

// Hand-written readers without generated metadata may read untyped raw slots.
template<typename T, typename = void>
struct NoConditions : std::false_type {};

template<typename T>
struct NoConditions<T, std::void_t<decltype(T::COND_COUNT)>>
    : std::bool_constant<T::COND_COUNT == 0U> {};

// Preserve the raw API without constructing four unused vectors on each write.
inline const std::array<std::vector<uint8_t>, MAX_COND_FIELDS>& empty_conditions()
{
    static const std::array<std::vector<uint8_t>, MAX_COND_FIELDS> empty{};
    return empty;
}

template<typename T, typename = void>
struct WordIndexes : std::false_type {};

template<typename T>
struct WordIndexes<T, std::void_t<typename T::DssIndexOwner, decltype(T::dss_condition_words()),
                                  decltype(T::KEY_COUNT)>> : std::is_same<T, typename T::DssIndexOwner> {};

template<typename T, typename = void>
struct IndexedFrame : std::false_type {};

template<typename T>
struct IndexedFrame<T, std::void_t<decltype(std::declval<const T&>().dss_indexed_frame()),
                                   decltype(std::declval<T&>().dss_read_indexed(nullptr, 0U))>>
    : WordIndexes<T> {};

template<typename T, typename = void>
struct SplitFrame : std::false_type {};

template<typename T>
struct SplitFrame<T, std::void_t<decltype(T::dss_prefix_size),
        decltype(std::declval<const T&>().dss_key_into(std::declval<std::vector<uint8_t>&>())),
        decltype(std::declval<T&>().dss_take_indexed(std::declval<const std::vector<uint8_t>&>(),
                                                   std::declval<std::vector<uint8_t>&>()))>>
    : IndexedFrame<T> {};

// Older generators still support split snapshots without exposing the tail.
template<typename T, typename = void>
struct ReusableOctets : std::false_type {};

template<typename T>
struct ReusableOctets<T, std::void_t<decltype(std::declval<T&>().dss_octets())>>
    : std::conjunction<SplitFrame<T>, std::is_same<decltype(std::declval<T&>().dss_octets()),
                                                  std::vector<uint8_t>&>> {};

template<typename T>
std::vector<uint8_t> encode_record(const T& value) {
    if constexpr (IndexedFrame<T>::value) {
        return value.dss_indexed_frame();
    } else {
        return value.to_cdr_buffer();
    }
}

template<typename T>
bool decode_record(T& value, const uint8_t* data, size_t length) {
    if constexpr (IndexedFrame<T>::value) {
        return value.dss_read_indexed(data, length);
    } else {
        return value.from_cdr_buffer(data, length);
    }
}
} // namespace detail

class DSS_API DssDomainShmStore {
public:
    DssDomainShmStore(int domain_id, size_t shm_size, const CTypeRegistry& registry);
    DssDomainShmStore(int domain_id, size_t shm_size);
    DssDomainShmStore(int domain_id, size_t shm_size, const CTypeRegistry& registry, CdrProfile profile);
    DssDomainShmStore(int domain_id, size_t shm_size, CdrProfile profile);
    CdrProfile profile() const noexcept;
    ~DssDomainShmStore() noexcept;

    DssDomainShmStore(const DssDomainShmStore&) = delete;
    DssDomainShmStore& operator=(const DssDomainShmStore&) = delete;

    bool ensure_topic(const std::string& topic_name);
    static bool remove_segment(int domain_id) noexcept;
    static bool remove_segment(int domain_id, CdrProfile profile) noexcept;

    // --- DDS-Style Topic Schema Registration, Auto-Freeze & Cross-Process Hash Verification ---
    // First process registers (topic_name -> fq_type_name, 64-bit schema_hash) in SHM and freezes the type.
    // Subsequent processes verify their local schema_hash against SHM; returns false on any mismatch.
    bool register_topic_type(const std::string& topic_name, const std::string& fq_type_name);
    bool register_topic_schema_raw(const std::string& topic_name,
                                   const std::string& fq_type_name,
                                   uint64_t schema_hash,
                                   uint32_t key_count = 0,
                                   uint32_t cond_count = 0);
    bool get_registered_topic_schema(const std::string& topic_name,
                                     std::string& out_fq_type_name,
                                     uint64_t& out_schema_hash) const;

    std::vector<uint8_t> upsert(const std::string& topic_name, const CDynamicInstance& inst);
    bool erase_by_key(const std::string& topic_name, const CDynamicInstance& key_probe);

    bool get_raw_cdr_by_key(const std::string& topic_name,
                            const std::vector<uint8_t>& pk_bytes,
                            std::vector<uint8_t>& out_cdr);

    bool find_by_key(const std::string& topic_name,
                     const CDynamicInstance& key_probe,
                     CDynamicInstance& out_reusable_inst);

    std::shared_ptr<CDynamicInstance> find_by_key(const std::string& topic_name,
                                                  const CDynamicInstance& key_probe);

    std::vector<std::shared_ptr<CDynamicInstance>> get_all(const std::string& topic_name,
                                                           const std::string& fq_type_name);

    size_t count(const std::string& topic_name);
    const std::string& domain_shm_name() const noexcept;
    size_t free_shm_bytes() const noexcept;
    uint64_t mutex_recovery_count() const noexcept;

    bool upsert_raw(const std::string& topic_name,
                    const std::vector<uint8_t>& pk_bytes,
                    const std::array<std::vector<uint8_t>, MAX_COND_FIELDS>& cond_bytes,
                    size_t num_conds,
                    const std::vector<uint8_t>& cdr_bytes);

    bool erase_raw_by_key(const std::string& topic_name, const std::vector<uint8_t>& pk_bytes);

    // Removes every match and all of its index entries under one domain lock.
    std::size_t erase_by_cond_slot(const std::string& topic_name,
                                   std::size_t cond_slot,
                                   const std::vector<std::uint8_t>& search_bytes);

    template <typename ValType>
    std::size_t erase_by_cond(const std::string& topic_name,
                              const std::string& fq_type_name,
                              const std::string& cond_field_name,
                              const ValType& target_value)
    {
        int slot{-1};
        const auto bytes = build_cond_key_for_type(fq_type_name, cond_field_name, target_value, slot);
        std::size_t erased{0U};
        if ((slot >= 0) && (!bytes.empty())) {
            erased = erase_checked(topic_name, fq_type_name, static_cast<std::size_t>(slot), bytes);
        }
        return erased;
    }

    size_t find_raw_cdr_by_cond_slot(const std::string& topic_name,
                                     size_t cond_slot,
                                     const std::vector<uint8_t>& search_bytes,
                                     std::vector<std::vector<uint8_t>>& out_cdr_list);

    size_t for_each_raw_cdr_by_cond_slot(
        const std::string& topic_name,
        size_t cond_slot,
        const std::vector<uint8_t>& search_bytes,
        const std::function<void(const uint8_t*, size_t)>& cb);

    bool find_first_raw_cdr_by_cond_slot(const std::string& topic_name,
                                         size_t cond_slot,
                                         const std::vector<uint8_t>& search_bytes,
                                         std::vector<uint8_t>& out_cdr);

    bool find_first_by_cond_slot(const std::string& topic_name,
                                 size_t cond_slot,
                                 const std::vector<uint8_t>& search_bytes,
                                 CDynamicInstance& out_reusable_inst);

    size_t for_each_by_cond_slot(const std::string& topic_name,
                                 size_t cond_slot,
                                 const std::vector<uint8_t>& search_bytes,
                                 CDynamicInstance& reusable_cursor,
                                 const std::function<void(CDynamicInstance&)>& cb);

    std::vector<std::shared_ptr<CDynamicInstance>> find_by_cond_slot(
        const std::string& topic_name,
        const std::string& fq_type_name,
        size_t cond_slot,
        const std::vector<uint8_t>& search_bytes);

    size_t get_all_raw_cdr(const std::string& topic_name, std::vector<std::vector<uint8_t>>& out_cdr_list);

    template <typename ValType>
    size_t find_raw_cdr_by_cond(
        const std::string& topic_name,
        const std::string& fq_type_name,
        const std::string& cond_field_name,
        const ValType& target_value,
        std::vector<std::vector<uint8_t>>& out_cdr_list)
    {
        out_cdr_list.clear();
        int slot{-1};
        std::vector<uint8_t> search_bytes = build_cond_key_for_type(fq_type_name, cond_field_name, target_value, slot);
        if ((slot < 0) || search_bytes.empty()) {
            return 0U;
        }
        return find_raw_cdr_by_cond_slot(topic_name, static_cast<size_t>(slot), search_bytes, out_cdr_list);
    }

    template <typename ValType>
    std::vector<std::vector<uint8_t>> find_raw_cdr_by_cond(
        const std::string& topic_name,
        const std::string& fq_type_name,
        const std::string& cond_field_name,
        const ValType& target_value)
    {
        std::vector<std::vector<uint8_t>> cdr_list;
        static_cast<void>(find_raw_cdr_by_cond(topic_name, fq_type_name, cond_field_name, target_value, cdr_list));
        return cdr_list;
    }

    template <typename ValType, typename Callback>
    size_t for_each_by_cond(
        const std::string& topic_name,
        const std::string& fq_type_name,
        const std::string& cond_field_name,
        const ValType& target_value,
        CDynamicInstance& reusable_cursor,
        Callback&& cb)
    {
        int slot{-1};
        std::vector<uint8_t> search_bytes = build_cond_key_for_type(fq_type_name, cond_field_name, target_value, slot);
        if ((slot < 0) || search_bytes.empty()) {
            return 0U;
        }
        return for_each_by_cond_slot(
            topic_name,
            static_cast<size_t>(slot),
            search_bytes,
            reusable_cursor,
            [&cb](CDynamicInstance& cur) { cb(cur); });
    }

    template <typename ValType, typename Callback>
    size_t for_each_by_cond(
        const std::string& topic_name,
        const std::string& fq_type_name,
        const std::string& cond_field_name,
        const ValType& target_value,
        Callback&& cb)
    {
        const CTypeRegistry* reg = get_registry_ptr();
        if (reg == nullptr) {
            return 0U;
        }
        int slot{-1};
        const auto bytes = build_cond_key_for_type(fq_type_name, cond_field_name, target_value, slot);
        if ((slot < 0) || bytes.empty()) {
            return 0U;
        }
        auto cursor = CDynamicInstance::create(*reg, fq_type_name);
        if (cursor == nullptr) {
            return 0U;
        }
        return for_each_by_cond_slot(topic_name, static_cast<std::size_t>(slot), bytes, *cursor,
            [&cb](CDynamicInstance& cur) { cb(cur); });
    }

    template <typename ValType>
    bool find_first_by_cond(
        const std::string& topic_name,
        const std::string& fq_type_name,
        const std::string& cond_field_name,
        const ValType& target_value,
        CDynamicInstance& out_reusable_inst)
    {
        int slot{-1};
        std::vector<uint8_t> search_bytes = build_cond_key_for_type(fq_type_name, cond_field_name, target_value, slot);
        if ((slot < 0) || search_bytes.empty()) {
            return false;
        }
        return find_first_by_cond_slot(topic_name, static_cast<size_t>(slot), search_bytes, out_reusable_inst);
    }

    template <typename ValType>
    std::vector<std::shared_ptr<CDynamicInstance>> find_by_cond(
        const std::string& topic_name,
        const std::string& fq_type_name,
        const std::string& cond_field_name,
        const ValType& target_value)
    {
        int slot{-1};
        std::vector<uint8_t> search_bytes = build_cond_key_for_type(fq_type_name, cond_field_name, target_value, slot);
        if ((slot < 0) || search_bytes.empty()) {
            return {};
        }
        return find_by_cond_slot(topic_name, fq_type_name, static_cast<size_t>(slot), search_bytes);
    }

    template <typename StaticT>
    std::vector<uint8_t> upsert_static(const std::string& topic_name, const StaticT& obj) {
        if (detail::StaticProfile<StaticT>::value != profile()) { return {}; }
        constexpr std::size_t num_conds{static_cast<std::size_t>(StaticT::COND_COUNT)};
        if constexpr (num_conds > MAX_COND_FIELDS) {
            return {};
        }
        if constexpr (detail::WordIndexes<StaticT>::value) {
            auto frame = detail::encode_record(obj);
            if (!upsert_words(topic_name, frame, StaticT::KEY_COUNT,
                              StaticT::dss_condition_words(), num_conds)) {
                frame.clear();
            }
            return frame;
        }
        const auto pk_bytes = obj.extract_composite_key_bytes();
        auto cdr_bytes = obj.to_cdr_buffer();
        if constexpr (num_conds == 0U) {
            if (!upsert_raw(topic_name, pk_bytes, detail::empty_conditions(), 0U, cdr_bytes)) {
                cdr_bytes.clear();
            }
        } else {
            std::array<std::vector<uint8_t>, MAX_COND_FIELDS> conds{};
            for (std::size_t s{0U}; s < num_conds; ++s) {
                conds.at(s) = obj.extract_cond_slot_bytes(s);
            }
            if (!upsert_raw(topic_name, pk_bytes, conds, num_conds, cdr_bytes)) {
                cdr_bytes.clear();
            }
        }
        return cdr_bytes;
    }

    template <typename StaticT>
    bool find_by_key_static(const std::string& topic_name, const StaticT& key_probe, StaticT& out_obj) {
        if (detail::StaticProfile<StaticT>::value != profile()) { return false; }
        if constexpr (detail::SplitFrame<StaticT>::value) {
            return read_split_key(topic_name, StaticT::dss_prefix_size,
                [&key_probe](std::vector<uint8_t>& key) { key_probe.dss_key_into(key); },
                [&out_obj](const std::vector<uint8_t>& header, std::vector<uint8_t>& bytes) {
                    if (!header.empty()) {
                        return out_obj.dss_take_indexed(header, bytes);
                    }
                    return out_obj.dss_read_indexed(bytes.data(), bytes.size());
                });
        }
        std::vector<uint8_t> raw_cdr;
        if (!get_raw_cdr_by_key(topic_name, key_probe.extract_composite_key_bytes(), raw_cdr)) {
            return false;
        }
        return detail::decode_record(out_obj, raw_cdr.data(), raw_cdr.size());
    }

    template <typename StaticT>
    bool erase_by_key_static(const std::string& topic_name, const StaticT& key_probe) {
        if (detail::StaticProfile<StaticT>::value != profile()) { return false; }
        return erase_raw_by_key(topic_name, key_probe.extract_composite_key_bytes());
    }

    template <typename StaticT>
    size_t find_by_cond_static(
        const std::string& topic_name,
        size_t cond_slot,
        const std::vector<uint8_t>& cond_key_bytes,
        std::vector<StaticT>& out_list)
    {
        if constexpr (detail::NoConditions<StaticT>::value) {
            out_list.clear();
            return 0U;
        } else {
            if (detail::StaticProfile<StaticT>::value != profile()) {
                out_list.clear();
                return 0U;
            }
            size_t prefix{0U};
            if constexpr (detail::SplitFrame<StaticT>::value) {
                prefix = StaticT::dss_prefix_size;
                if (!out_list.empty()) {
                    return reuse_static_rows(topic_name, cond_slot, cond_key_bytes, out_list);
                }
            } else {
                out_list.clear();
            }
            visit_static_rows(topic_name, cond_slot, cond_key_bytes, prefix,
                [&out_list](RawRows& rows, const RawRows& headers, size_t count) {
                    out_list.reserve(count);
                    for (size_t i{0U}; i < count; ++i) {
                        auto& bytes{rows.at(i)};
                        if constexpr (detail::SplitFrame<StaticT>::value) {
                            if ((i < headers.size()) && !headers.at(i).empty()) {
                                auto& item{out_list.emplace_back()};
                                if (!item.dss_take_indexed(headers.at(i), bytes)) {
                                    out_list.pop_back();
                                }
                                continue;
                            }
                        }
                        StaticT item{};
                        if (detail::decode_record(item, bytes.data(), bytes.size())) {
                            out_list.push_back(std::move(item));
                        }
                    }
                });
            return out_list.size();
        }
    }

    template <typename StaticT, typename Callback>
    size_t for_each_by_cond_static(
        const std::string& topic_name,
        size_t cond_slot,
        const std::vector<uint8_t>& cond_key_bytes,
        Callback&& cb)
    {
        if constexpr (detail::NoConditions<StaticT>::value) {
            return 0U;
        } else {
            if (detail::StaticProfile<StaticT>::value != profile()) { return 0U; }
            size_t matched = 0;
            StaticT reusable{};
            // Both visitors finish synchronously, including nested calls. A
            // reference wrapper avoids allocating storage for the closure.
            if constexpr (detail::ReusableOctets<StaticT>::value) {
                const auto visit = [&reusable, &matched, &cb](RawRows& rows, const RawRows& headers, size_t count) {
                    for (size_t i{0U}; i < count; ++i) {
                        auto& bytes{rows.at(i)};
                        const bool split{(i < headers.size()) && !headers.at(i).empty()};
                        if (split ? reusable.dss_take_indexed(headers.at(i), bytes)
                                  : reusable.dss_read_indexed(bytes.data(), bytes.size())) {
                            ++matched;
                            cb(reusable);
                            if (split) {
                                // Return only the buffer still owned by the cursor.
                                reusable.dss_octets().swap(bytes);
                            }
                        }
                    }
                };
                visit_static_rows(topic_name, cond_slot, cond_key_bytes, StaticT::dss_prefix_size, std::cref(visit));
            } else {
                const auto visit = [&reusable, &cb, &matched](const uint8_t* data, size_t len) {
                    if (reusable.from_cdr_buffer(data, len)) {
                        ++matched;
                        cb(reusable);
                    }
                };
                static_cast<void>(for_each_raw_cdr_by_cond_slot(
                    topic_name, cond_slot, cond_key_bytes, std::cref(visit)));
            }
            return matched;
        }
    }

    template <typename StaticT>
    size_t get_all_static(const std::string& topic_name, std::vector<StaticT>& out_list) {
        out_list.clear();
        if (detail::StaticProfile<StaticT>::value != profile()) { return 0U; }
        std::vector<std::vector<uint8_t>> raw_list;
        const auto row_count{get_all_raw_cdr(topic_name, raw_list)};
        out_list.reserve(row_count);
        for (const auto& cdr : raw_list) {
            StaticT item{};
            if (item.from_cdr_buffer(cdr.data(), cdr.size())) {
                out_list.push_back(std::move(item));
            }
        }
        return out_list.size();
    }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    bool upsert_words(const std::string& topic, const std::vector<uint8_t>& frame,
                      std::size_t keys, const std::array<std::size_t, MAX_COND_FIELDS>& conditions,
                      std::size_t count);

    using RawRows = std::vector<std::vector<uint8_t>>;
    // Keep the original entry point for clients compiled with older headers.
    bool read_indexed_key(const std::string& topic,
                          const std::function<void(std::vector<uint8_t>&)>& encode,
                          const std::function<bool(const std::vector<uint8_t>&)>& decode);
    bool read_split_key(const std::string& topic, std::size_t prefix,
                        const std::function<void(std::vector<uint8_t>&)>& encode,
                        const std::function<bool(const std::vector<uint8_t>&, std::vector<uint8_t>&)>& decode);
    void visit_static_rows(const std::string& topic, std::size_t slot, const std::vector<uint8_t>& key,
                           std::size_t prefix, const std::function<void(RawRows&, const RawRows&, std::size_t)>& visit);

    void visit_reusable_rows(const std::string& topic, std::size_t slot, const std::vector<uint8_t>& key,
                             std::size_t prefix, const std::function<void(RawRows&)>& prepare,
                             const std::function<void(RawRows&, const RawRows&, std::size_t)>& visit);

    // Only generated split frames overwrite all fields on success. Reuse
    // contiguous payload buffers and return replaced tails to the bounded cache.
    template<typename T>
    size_t reuse_static_rows(const std::string& topic, size_t slot,
                             const std::vector<uint8_t>& key, std::vector<T>& out) {
        std::vector<T> staged{};
        staged.swap(out); // Leave the destination empty on a miss or exception.
        size_t written{0U};
        const auto decode = [&staged, &written](RawRows& data, const RawRows& headers, size_t count) {
            staged.resize(count);
            for (size_t i{0U}; i < count; ++i) {
                auto& target{staged.at(written)};
                auto& bytes{data.at(i)};
                const bool valid{(i < headers.size()) && (!headers.at(i).empty())
                    ? target.dss_take_indexed(headers.at(i), bytes)
                    : target.dss_read_indexed(bytes.data(), bytes.size())};
                if (valid) {
                    ++written;
                }
            }
        };
        if constexpr (detail::ReusableOctets<T>::value) {
            // Offer large buffers before the lock. The query key itself may
            // belong to a previous result, so never lend the aliased vector.
            if ((key.size() == sizeof(std::uint32_t)) &&
                (staged.front().dss_octets().size() >= 16U * 1024U)) {
                visit_reusable_rows(topic, slot, key, T::dss_prefix_size,
                    [&staged, &key](RawRows& data) {
                        for (size_t i{0U}; (i < staged.size()) && (i < data.size()); ++i) {
                            auto& tail{staged.at(i).dss_octets()};
                            if ((&tail != &key) && (tail.capacity() >= data.at(i).capacity())) {
                                tail.swap(data.at(i));
                            }
                        }
                    }, decode);
            } else {
                visit_static_rows(topic, slot, key, T::dss_prefix_size, decode);
            }
        } else {
            visit_static_rows(topic, slot, key, T::dss_prefix_size, decode);
        }
        staged.resize(written);
        staged.swap(out);
        return written;
    }

    using RowVisitor = std::function<void(const std::vector<std::vector<uint8_t>>&, std::size_t)>;
    std::size_t visit_condition_rows(const std::string& topic, std::size_t slot,
                                     const std::vector<uint8_t>& key, const RowVisitor& visit);
    std::size_t erase_checked(const std::string& topic, const std::string& type,
                              std::size_t slot, const std::vector<std::uint8_t>& bytes);
    const CTypeRegistry* get_registry_ptr() const noexcept;
    const TypeDescriptor* resolve_cond_type_and_slot(const std::string& fq_type_name,
                                                     const std::string& cond_field_name,
                                                     int& out_slot) const;

    template <typename ValType>
    std::vector<uint8_t> build_cond_key_for_type(
        const std::string& fq_type_name,
        const std::string& cond_field_name,
        const ValType& target_value,
        int& out_slot) const
    {
        const CTypeRegistry* reg = get_registry_ptr();
        const TypeDescriptor* td = resolve_cond_type_and_slot(fq_type_name, cond_field_name, out_slot);
        if ((reg == nullptr) || (td == nullptr) || (out_slot < 0)) {
            return {};
        }
        return CDynamicInstance::make_cond_search_key_static(*reg, *td, out_slot, target_value);
    }
};

} // namespace DSS

DSS_POP_DLL_WARNINGS

#endif // DSS_SHM_DATA_STORE_H
