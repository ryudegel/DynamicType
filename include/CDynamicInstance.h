#ifndef DSS_PUBLIC_CDYNAMICINSTANCE_H
#define DSS_PUBLIC_CDYNAMICINSTANCE_H

#include "DssExport.h"
#include "CTypeRegistry.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

DSS_PUSH_DLL_WARNINGS

namespace DSS {

namespace detail {
template <typename T, typename = void>
struct is_arithmetic_container : std::false_type {};

template <typename T>
struct is_arithmetic_container<T, std::void_t<
    typename T::value_type,
    decltype(std::declval<const T&>().begin()),
    decltype(std::declval<const T&>().end()),
    decltype(std::declval<const T&>().size())
>> : std::bool_constant<
    std::is_arithmetic_v<typename T::value_type> &&
    !std::is_convertible_v<T, std::string_view>
> {};

template <typename T>
inline constexpr bool is_arithmetic_container_v = is_arithmetic_container<T>::value;

// Iterate one extent at a time. Advancing a scalar pointer across the end
// of an inner C array would not be a valid traversal of its sibling rows.
template <typename Elem, std::size_t N, typename Visitor>
void visit_array_elements(const Elem (&array)[N], const Visitor& visit)
{
    for (const auto& element : array) {
        if constexpr (std::is_array_v<Elem>) {
            visit_array_elements(element, visit);
        } else {
            visit(element);
        }
    }
}

template <typename Out, typename Array>
std::vector<Out> convert_numeric_array(const Array& source)
{
    using Element = std::remove_cv_t<std::remove_all_extents_t<Array>>;
    static_assert(std::is_array_v<Array> && std::is_arithmetic_v<Element>);
    std::vector<Out> converted;
    converted.reserve(sizeof(Array) / sizeof(Element));
    visit_array_elements(source, [&converted](const Element value) {
        converted.push_back(static_cast<Out>(value));
    });
    return converted;
}
} // namespace detail

class CDynamicInstance;

// Both encodings use a four-byte CDR_LE encapsulation. The receiver must
// know how optional members are framed before decoding a sample.
enum class CdrProfile : std::uint8_t { DssLegacy, Xcdr1Final };

enum class MemberStatus : std::uint8_t {
    Ok, UnknownMember, NotPresent, TypeMismatch, OutOfRange, Unsupported
};

using FieldValue = std::variant<
    bool, uint8_t,
    int16_t, uint16_t, int32_t, uint32_t, int64_t, uint64_t,
    float, double, std::string,
    std::vector<uint8_t>,
    std::shared_ptr<CDynamicInstance>,
    std::vector<std::shared_ptr<CDynamicInstance>>
>;

struct DSS_API CdrStream {
    static constexpr size_t ENCAPSULATION_HEADER_SIZE = 4;

    static void write_header(std::vector<uint8_t>& buf);
    static bool verify_and_skip_header(const uint8_t* data, size_t size, size_t& offset);
    static void align_write(std::vector<uint8_t>& buf, size_t alignment, size_t base_offset);
    static void align_read(size_t& offset, size_t alignment, size_t base_offset);
};

class DSS_API CDynamicInstance {
public:
    const TypeDescriptor* schema = nullptr;

    CDynamicInstance();
    CDynamicInstance(const CDynamicInstance& other);
    CDynamicInstance& operator=(const CDynamicInstance& other);
    CDynamicInstance(CDynamicInstance&& other) noexcept;
    CDynamicInstance& operator=(CDynamicInstance&& other) noexcept;
    ~CDynamicInstance() noexcept;

    class ConstFieldProxy {
    public:
        ConstFieldProxy(const CDynamicInstance& inst, std::string path)
            : inst_(inst), path_(std::move(path)) {}

        template <typename IndexT>
        ConstFieldProxy operator[](IndexT&& idx) const {
            using DecayedIdx = std::decay_t<IndexT>;
            if constexpr (std::is_integral_v<DecayedIdx>) {
                return ConstFieldProxy(inst_, path_ + "[" + std::to_string(idx) + "]");
            } else {
                std::string sub(std::string_view(std::forward<IndexT>(idx)));
                if (!sub.empty() && sub[0] == '[') {
                    return ConstFieldProxy(inst_, path_ + sub);
                }
                return ConstFieldProxy(inst_, path_ + "." + sub);
            }
        }

        size_t size() const { return inst_.get_element_count(path_); }
        bool empty() const { return size() == 0; }
        const std::string& path() const noexcept { return path_; }
        const CDynamicInstance& instance() const noexcept { return inst_; }

        template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T>>>
        operator T() const { return inst_.get_as<T>(path_); }

        operator std::string() const { return inst_.get_as_string(path_); }
        operator std::vector<uint8_t>() const { return inst_.get_as_bytes(path_); }

        std::string str() const { return inst_.get_as_string(path_); }
        int64_t to_int() const { return inst_.get_as_int64(path_); }
        double to_double() const { return inst_.get_as_double(path_); }
        std::vector<uint8_t> bytes() const { return inst_.get_as_bytes(path_); }

        FieldKind type_kind() const { return inst_.get_field_kind(path_); }
        std::string type_name() const { return inst_.get_field_type_name(path_); }

        friend std::ostream& operator<<(std::ostream& os, const ConstFieldProxy& proxy) {
            os << proxy.inst_.get_as_string(proxy.path_);
            return os;
        }

        bool operator==(const ConstFieldProxy& rhs) const {
            std::vector<uint8_t> b1 = inst_.get_as_bytes(path_);
            std::vector<uint8_t> b2 = rhs.inst_.get_as_bytes(rhs.path_);
            if (!b1.empty() || !b2.empty()) { return b1 == b2; }
            return inst_.get_as_string(path_) == rhs.inst_.get_as_string(rhs.path_);
        }
        bool operator!=(const ConstFieldProxy& rhs) const { return !(*this == rhs); }

        template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T>>>
        bool operator==(T rhs) const { return inst_.get_as<T>(path_) == rhs; }
        bool operator==(const std::string& rhs) const {
            std::string cur = inst_.get_as_string(path_);
            if (cur == rhs) { return true; }
            auto paren = cur.find('(');
            return (paren != std::string::npos && cur.substr(0, paren) == rhs);
        }
        bool operator==(const char* rhs) const { return *this == std::string(rhs ? rhs : ""); }
        bool operator==(const std::vector<uint8_t>& rhs) const { return inst_.get_as_bytes(path_) == rhs; }

        template <typename ArrT,
                  typename BaseElemT = std::remove_cv_t<std::remove_all_extents_t<ArrT>>,
                  typename = std::enable_if_t<std::is_array_v<ArrT> &&
                                              std::is_arithmetic_v<BaseElemT> &&
                                              !std::is_same_v<BaseElemT, char>>>
        bool operator==(const ArrT& rhs) const {
            if constexpr (std::is_same_v<BaseElemT, bool>) {
                const auto tmp = detail::convert_numeric_array<uint8_t>(rhs);
                return inst_.equals_bool_array(path_, tmp.data(), tmp.size());
            } else if constexpr (std::is_floating_point_v<BaseElemT>) {
                const auto tmp = detail::convert_numeric_array<double>(rhs);
                return inst_.equals_double_array(path_, tmp.data(), tmp.size());
            } else if constexpr (std::is_signed_v<BaseElemT>) {
                const auto tmp = detail::convert_numeric_array<int64_t>(rhs);
                return inst_.equals_int64_array(path_, tmp.data(), tmp.size());
            } else {
                const auto tmp = detail::convert_numeric_array<uint64_t>(rhs);
                return inst_.equals_uint64_array(path_, tmp.data(), tmp.size());
            }
        }

        template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T>>>
        bool operator!=(T rhs) const { return inst_.get_as<T>(path_) != rhs; }
        template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T>>>
        bool operator<(T rhs) const  { return inst_.get_as<T>(path_) < rhs; }
        template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T>>>
        bool operator>(T rhs) const  { return inst_.get_as<T>(path_) > rhs; }
        template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T>>>
        bool operator<=(T rhs) const { return inst_.get_as<T>(path_) <= rhs; }
        template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T>>>
        bool operator>=(T rhs) const { return inst_.get_as<T>(path_) >= rhs; }

        template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T>>>
        auto operator+(T rhs) const { return inst_.get_as<std::common_type_t<double, T>>(path_) + rhs; }
        template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T>>>
        auto operator-(T rhs) const { return inst_.get_as<std::common_type_t<double, T>>(path_) - rhs; }
        template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T>>>
        auto operator*(T rhs) const { return inst_.get_as<std::common_type_t<double, T>>(path_) * rhs; }
        template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T>>>
        auto operator/(T rhs) const { return inst_.get_as<std::common_type_t<double, T>>(path_) / rhs; }

    protected:
        const CDynamicInstance& inst_;
        std::string path_;
    };

    class FieldProxy : public ConstFieldProxy {
    public:
        FieldProxy(CDynamicInstance& inst, std::string path)
            : ConstFieldProxy(inst, std::move(path)), mutable_inst_(inst) {}

        FieldProxy(const FieldProxy&) = default;

        template <typename IndexT>
        FieldProxy operator[](IndexT&& idx) const {
            using DecayedIdx = std::decay_t<IndexT>;
            if constexpr (std::is_integral_v<DecayedIdx>) {
                return FieldProxy(mutable_inst_, path_ + "[" + std::to_string(idx) + "]");
            } else {
                std::string sub(std::string_view(std::forward<IndexT>(idx)));
                if (!sub.empty() && sub[0] == '[') {
                    return FieldProxy(mutable_inst_, path_ + sub);
                }
                return FieldProxy(mutable_inst_, path_ + "." + sub);
            }
        }

        FieldProxy& operator=(const FieldProxy& rhs) {
            if (this != &rhs) {
                mutable_inst_.copy_from_proxy(path_, rhs.instance(), rhs.path());
            }
            return *this;
        }

        FieldProxy& operator=(const ConstFieldProxy& rhs) {
            mutable_inst_.copy_from_proxy(path_, rhs.instance(), rhs.path());
            return *this;
        }

        template <typename T,
                  typename = std::enable_if_t<!std::is_base_of_v<ConstFieldProxy, std::decay_t<T>>>>
        FieldProxy& operator=(T&& val) {
            mutable_inst_.set(path_, std::forward<T>(val));
            return *this;
        }

        template <typename ElemT>
        FieldProxy& operator=(std::initializer_list<ElemT> list) {
            mutable_inst_.set(path_, list);
            return *this;
        }

        void clear() { mutable_inst_.clear_sequence(path_); }
        bool resize(size_t count) { return mutable_inst_.resize_sequence(path_, count); }
        bool set_raw_bytes(const std::vector<uint8_t>& bytes) { return mutable_inst_.set_raw_bytes(path_, bytes); }
        bool set_raw_bytes(const uint8_t* data, size_t len) { return mutable_inst_.set_raw_bytes(path_, data, len); }

    private:
        CDynamicInstance& mutable_inst_;
    };

    FieldProxy get(const std::string& path) { return FieldProxy(*this, path); }
    ConstFieldProxy get(const std::string& path) const { return ConstFieldProxy(*this, path); }
    FieldProxy operator[](const std::string& path) { return FieldProxy(*this, path); }
    ConstFieldProxy operator[](const std::string& path) const { return ConstFieldProxy(*this, path); }
    FieldProxy field(const std::string& path) { return FieldProxy(*this, path); }
    ConstFieldProxy field(const std::string& path) const { return ConstFieldProxy(*this, path); }

    static std::shared_ptr<CDynamicInstance> create(
        const CTypeRegistry& reg,
        const std::string& fq_type_name,
        int depth = 0);
    static size_t get_create_call_count() noexcept;
    static void reset_create_call_count() noexcept;
    static size_t primitive_byte_size(FieldKind k) noexcept;

    // Direct struct access by ID. The variant alternative is the exact
    // scalar representation. Path-based conversions remain available via set().
    std::uint32_t get_member_id_by_name(std::string_view name) const noexcept;
    MemberStatus set_value(std::uint32_t id, FieldValue value);
    template<typename T>
    MemberStatus get_value(std::uint32_t id, T& out) const {
        const FieldValue* stored{nullptr};
        const auto status = read_member(id, stored);
        if (status != MemberStatus::Ok) { return status; }
        const auto* value = std::get_if<T>(stored);
        if (value == nullptr) { return MemberStatus::TypeMismatch; }
        out = *value;
        return MemberStatus::Ok;
    }
    MemberStatus clear_optional(std::uint32_t id);

    bool is_optional_present(const std::string& field_name) const;
    void reset_optional(const std::string& field_name);
    void clear();
    void reset();

    bool get_field_info(const std::string& path, MemberDescriptor& out_resolved, MemberDescriptor* out_raw = nullptr) const;
    FieldKind get_field_kind(const std::string& path) const;
    std::string get_field_type_name(const std::string& path) const;
    MemberDescriptor get_field_type(const std::string& path) const;
    bool print_field_type_info(const std::string& path, std::ostream& os = std::cout) const;
    std::vector<std::string> get_field_names(bool recursive = true, const std::string& prefix = "") const;
    void print_field_names(std::ostream& os = std::cout, bool recursive = true) const;
    void print_all_values(std::ostream& os = std::cout) const;

    bool set_from_string(const std::string& path, const std::string& str_val);
    bool set_raw_bytes(const std::string& path, const uint8_t* data, size_t len);
    bool set_raw_bytes(const std::string& path, const std::vector<uint8_t>& bytes);

    bool set_bool(const std::string& path, bool val);
    bool set_int64(const std::string& path, int64_t val);
    bool set_uint64(const std::string& path, uint64_t val);
    bool set_double(const std::string& path, double val);
    bool set_uint8_vector(const std::string& path, const std::vector<uint8_t>& bytes);
    bool set_bool_array(const std::string& path, const uint8_t* data, size_t count);
    bool set_int64_array(const std::string& path, const int64_t* data, size_t count);
    bool set_uint64_array(const std::string& path, const uint64_t* data, size_t count);
    bool set_double_array(const std::string& path, const double* data, size_t count);
    bool set_uint8_ptr(const std::string& path, const uint8_t* ptr);
    bool set_nested_instance(const std::string& path, const std::shared_ptr<CDynamicInstance>& val);
    bool set_instance_sequence(const std::string& path, const std::vector<std::shared_ptr<CDynamicInstance>>& val);

    template <typename T>
    bool set(const std::string& path, T&& val) {
        using DecayedT = std::decay_t<T>;
        if constexpr (std::is_convertible_v<DecayedT, std::string_view>) {
            return set_from_string(path, std::string(std::string_view(val)));
        } else if constexpr (std::is_same_v<DecayedT, bool>) {
            return set_bool(path, val);
        } else if constexpr (std::is_enum_v<DecayedT>) {
            using UnderT = std::underlying_type_t<DecayedT>;
            if constexpr (std::is_signed_v<UnderT>) { return set_int64(path, static_cast<int64_t>(val)); }
            else { return set_uint64(path, static_cast<uint64_t>(val)); }
        } else if constexpr (std::is_floating_point_v<DecayedT>) {
            return set_double(path, static_cast<double>(val));
        } else if constexpr (std::is_integral_v<DecayedT>) {
            if constexpr (std::is_signed_v<DecayedT>) { return set_int64(path, static_cast<int64_t>(val)); }
            else { return set_uint64(path, static_cast<uint64_t>(val)); }
        } else if constexpr (std::is_same_v<DecayedT, std::vector<uint8_t>>) {
            return set_uint8_vector(path, val);
        } else if constexpr (detail::is_arithmetic_container_v<DecayedT>) {
            using ElemT = std::decay_t<typename DecayedT::value_type>;
            if constexpr (std::is_same_v<ElemT, bool>) {
                std::vector<uint8_t> tmp; tmp.reserve(val.size());
                for (const auto& item : val) { tmp.push_back(item ? 1 : 0); }
                return set_bool_array(path, tmp.data(), tmp.size());
            } else if constexpr (std::is_floating_point_v<ElemT>) {
                std::vector<double> tmp; tmp.reserve(val.size());
                for (const auto& item : val) { tmp.push_back(static_cast<double>(item)); }
                return set_double_array(path, tmp.data(), tmp.size());
            } else if constexpr (std::is_signed_v<ElemT>) {
                std::vector<int64_t> tmp; tmp.reserve(val.size());
                for (const auto& item : val) { tmp.push_back(static_cast<int64_t>(item)); }
                return set_int64_array(path, tmp.data(), tmp.size());
            } else {
                std::vector<uint64_t> tmp; tmp.reserve(val.size());
                for (const auto& item : val) { tmp.push_back(static_cast<uint64_t>(item)); }
                return set_uint64_array(path, tmp.data(), tmp.size());
            }
        } else if constexpr (std::is_array_v<std::remove_cv_t<std::remove_reference_t<T>>>) {
            using RawArrayT = std::remove_cv_t<std::remove_reference_t<T>>;
            using BaseElemT = std::remove_cv_t<std::remove_all_extents_t<RawArrayT>>;
            if constexpr (std::is_arithmetic_v<BaseElemT>) {
                if constexpr (std::is_same_v<BaseElemT, bool>) {
                    const auto tmp = detail::convert_numeric_array<uint8_t>(val);
                    return set_bool_array(path, tmp.data(), tmp.size());
                } else if constexpr (std::is_floating_point_v<BaseElemT>) {
                    const auto tmp = detail::convert_numeric_array<double>(val);
                    return set_double_array(path, tmp.data(), tmp.size());
                } else if constexpr (std::is_signed_v<BaseElemT>) {
                    const auto tmp = detail::convert_numeric_array<int64_t>(val);
                    return set_int64_array(path, tmp.data(), tmp.size());
                } else {
                    const auto tmp = detail::convert_numeric_array<uint64_t>(val);
                    return set_uint64_array(path, tmp.data(), tmp.size());
                }
            }
            return false;
        } else if constexpr (std::is_pointer_v<DecayedT> &&
                             std::is_same_v<std::remove_cv_t<std::remove_pointer_t<DecayedT>>, uint8_t>) {
            return set_uint8_ptr(path, val);
        } else if constexpr (std::is_same_v<DecayedT, std::shared_ptr<CDynamicInstance>>) {
            return set_nested_instance(path, val);
        } else if constexpr (std::is_same_v<DecayedT, std::vector<std::shared_ptr<CDynamicInstance>>>) {
            return set_instance_sequence(path, val);
        } else {
            std::ostringstream oss;
            oss << val;
            return set_from_string(path, oss.str());
        }
    }

    template <typename ElemT, typename = std::enable_if_t<std::is_arithmetic_v<ElemT>>>
    bool set(const std::string& path, std::initializer_list<ElemT> list) {
        if constexpr (std::is_same_v<ElemT, bool>) {
            std::vector<uint8_t> tmp; tmp.reserve(list.size());
            for (bool b : list) { tmp.push_back(b ? 1 : 0); }
            return set_bool_array(path, tmp.data(), tmp.size());
        } else if constexpr (std::is_floating_point_v<ElemT>) {
            std::vector<double> tmp; tmp.reserve(list.size());
            for (ElemT x : list) { tmp.push_back(static_cast<double>(x)); }
            return set_double_array(path, tmp.data(), tmp.size());
        } else if constexpr (std::is_signed_v<ElemT>) {
            std::vector<int64_t> tmp; tmp.reserve(list.size());
            for (ElemT x : list) { tmp.push_back(static_cast<int64_t>(x)); }
            return set_int64_array(path, tmp.data(), tmp.size());
        } else {
            std::vector<uint64_t> tmp; tmp.reserve(list.size());
            for (ElemT x : list) { tmp.push_back(static_cast<uint64_t>(x)); }
            return set_uint64_array(path, tmp.data(), tmp.size());
        }
    }

    size_t get_element_count(const std::string& path) const;
    void clear_sequence(const std::string& path);
    bool resize_sequence(const std::string& path, size_t count);
    bool copy_from_proxy(const std::string& dst_path, const CDynamicInstance& src_inst, const std::string& src_path);

    bool try_get_raw_value(const std::string& path,
                           const FieldValue*& out_fv,
                           int* out_byte_index = nullptr,
                           int* out_slice_len = nullptr) const;

    bool get_as_bool(const std::string& path) const;
    int64_t get_as_int64(const std::string& path) const;
    uint64_t get_as_uint64(const std::string& path) const;
    double get_as_double(const std::string& path) const;
    std::string get_as_string(const std::string& path) const;
    std::vector<uint8_t> get_as_bytes(const std::string& path) const;

    bool equals_bool_array(const std::string& path, const uint8_t* data, size_t count) const;
    bool equals_int64_array(const std::string& path, const int64_t* data, size_t count) const;
    bool equals_uint64_array(const std::string& path, const uint64_t* data, size_t count) const;
    bool equals_double_array(const std::string& path, const double* data, size_t count) const;

    template <typename T>
    T get_as(const std::string& path) const {
        if constexpr (std::is_same_v<T, bool>) { return get_as_bool(path); }
        else if constexpr (std::is_floating_point_v<T>) { return static_cast<T>(get_as_double(path)); }
        else if constexpr (std::is_signed_v<T>) { return static_cast<T>(get_as_int64(path)); }
        else { return static_cast<T>(get_as_uint64(path)); }
    }

    template <typename T>
    T get(const std::string& path) const {
        if constexpr (std::is_same_v<T, std::string>) { return get_as_string(path); }
        else if constexpr (std::is_same_v<T, std::vector<uint8_t>>) { return get_as_bytes(path); }
        else if constexpr (std::is_arithmetic_v<T>) { return get_as<T>(path); }
        else {
            const FieldValue* fv = nullptr;
            if (try_get_raw_value(path, fv) && fv) {
                if (auto* p = std::get_if<T>(fv)) { return *p; }
            }
            return T{};
        }
    }

    std::vector<uint8_t> extract_composite_key_bytes() const;
    std::vector<uint8_t> extract_cond_slot_bytes(size_t cond_slot) const;
    std::vector<uint8_t> to_cdr_buffer(CdrProfile profile) const;
    size_t calculate_cdr_size(CdrProfile profile) const;
    bool from_cdr_buffer(const uint8_t* data, size_t size, CdrProfile profile);
    bool from_cdr_buffer(const std::vector<uint8_t>& buf, CdrProfile profile);
    std::vector<uint8_t> to_cdr_buffer() const;
    std::vector<uint8_t> to_cdr_buffer(size_t& out_byte_size) const;
    size_t to_cdr_buffer(std::vector<uint8_t>& out_buf) const;
    size_t calculate_cdr_size() const;
    bool from_cdr_buffer(const uint8_t* data, size_t size);
    bool from_cdr_buffer(const std::vector<uint8_t>& buf);

    static std::vector<uint8_t> make_cond_search_key_string(
        const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, const std::string& val);
    static std::vector<uint8_t> make_cond_search_key_bool(
        const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, bool val);
    static std::vector<uint8_t> make_cond_search_key_int64(
        const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, int64_t val);
    static std::vector<uint8_t> make_cond_search_key_uint64(
        const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, uint64_t val);
    static std::vector<uint8_t> make_cond_search_key_double(
        const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, double val);
    static std::vector<uint8_t> make_cond_search_key_uint8_vector(
        const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, const std::vector<uint8_t>& val);
    static std::vector<uint8_t> make_cond_search_key_bool_array(
        const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, const uint8_t* data, size_t count);
    static std::vector<uint8_t> make_cond_search_key_int64_array(
        const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, const int64_t* data, size_t count);
    static std::vector<uint8_t> make_cond_search_key_uint64_array(
        const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, const uint64_t* data, size_t count);
    static std::vector<uint8_t> make_cond_search_key_double_array(
        const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, const double* data, size_t count);

    template <typename ValType>
    static std::vector<uint8_t> make_cond_search_key_static(
        const CTypeRegistry& reg,
        const TypeDescriptor& td,
        int cond_slot,
        const ValType& val)
    {
        using DecayedT = std::decay_t<ValType>;
        if constexpr (std::is_convertible_v<DecayedT, std::string_view>) {
            return make_cond_search_key_string(reg, td, cond_slot, std::string(std::string_view(val)));
        } else if constexpr (std::is_same_v<DecayedT, bool>) {
            return make_cond_search_key_bool(reg, td, cond_slot, val);
        } else if constexpr (std::is_enum_v<DecayedT>) {
            using UnderT = std::underlying_type_t<DecayedT>;
            if constexpr (std::is_signed_v<UnderT>) { return make_cond_search_key_int64(reg, td, cond_slot, static_cast<int64_t>(val)); }
            else { return make_cond_search_key_uint64(reg, td, cond_slot, static_cast<uint64_t>(val)); }
        } else if constexpr (std::is_floating_point_v<DecayedT>) {
            return make_cond_search_key_double(reg, td, cond_slot, static_cast<double>(val));
        } else if constexpr (std::is_integral_v<DecayedT>) {
            if constexpr (std::is_signed_v<DecayedT>) { return make_cond_search_key_int64(reg, td, cond_slot, static_cast<int64_t>(val)); }
            else { return make_cond_search_key_uint64(reg, td, cond_slot, static_cast<uint64_t>(val)); }
        } else if constexpr (std::is_same_v<DecayedT, std::vector<uint8_t>>) {
            return make_cond_search_key_uint8_vector(reg, td, cond_slot, val);
        } else if constexpr (detail::is_arithmetic_container_v<DecayedT>) {
            using ElemT = std::decay_t<typename DecayedT::value_type>;
            if constexpr (std::is_same_v<ElemT, bool>) {
                std::vector<uint8_t> tmp; tmp.reserve(val.size());
                for (const auto& e : val) { tmp.push_back(e ? 1 : 0); }
                return make_cond_search_key_bool_array(reg, td, cond_slot, tmp.data(), tmp.size());
            } else if constexpr (std::is_floating_point_v<ElemT>) {
                std::vector<double> tmp; tmp.reserve(val.size());
                for (const auto& e : val) { tmp.push_back(static_cast<double>(e)); }
                return make_cond_search_key_double_array(reg, td, cond_slot, tmp.data(), tmp.size());
            } else if constexpr (std::is_signed_v<ElemT>) {
                std::vector<int64_t> tmp; tmp.reserve(val.size());
                for (const auto& e : val) { tmp.push_back(static_cast<int64_t>(e)); }
                return make_cond_search_key_int64_array(reg, td, cond_slot, tmp.data(), tmp.size());
            } else {
                std::vector<uint64_t> tmp; tmp.reserve(val.size());
                for (const auto& e : val) { tmp.push_back(static_cast<uint64_t>(e)); }
                return make_cond_search_key_uint64_array(reg, td, cond_slot, tmp.data(), tmp.size());
            }
        } else if constexpr (std::is_array_v<std::remove_cv_t<std::remove_reference_t<ValType>>>) {
            using RawArrayT = std::remove_cv_t<std::remove_reference_t<ValType>>;
            using BaseElemT = std::remove_cv_t<std::remove_all_extents_t<RawArrayT>>;
            if constexpr (std::is_arithmetic_v<BaseElemT>) {
                if constexpr (std::is_same_v<BaseElemT, bool>) {
                    const auto tmp = detail::convert_numeric_array<uint8_t>(val);
                    return make_cond_search_key_bool_array(reg, td, cond_slot, tmp.data(), tmp.size());
                } else if constexpr (std::is_floating_point_v<BaseElemT>) {
                    const auto tmp = detail::convert_numeric_array<double>(val);
                    return make_cond_search_key_double_array(reg, td, cond_slot, tmp.data(), tmp.size());
                } else if constexpr (std::is_signed_v<BaseElemT>) {
                    const auto tmp = detail::convert_numeric_array<int64_t>(val);
                    return make_cond_search_key_int64_array(reg, td, cond_slot, tmp.data(), tmp.size());
                } else {
                    const auto tmp = detail::convert_numeric_array<uint64_t>(val);
                    return make_cond_search_key_uint64_array(reg, td, cond_slot, tmp.data(), tmp.size());
                }
            }
            return {};
        } else {
            std::ostringstream oss;
            oss << val;
            return make_cond_search_key_string(reg, td, cond_slot, oss.str());
        }
    }

    template <typename ValType>
    std::vector<uint8_t> make_field_search_key(const std::string& field_path, const ValType& val) {
        if (schema && get_registry_ptr()) {
            int slot = schema->get_cond_slot(field_path);
            if (slot >= 0) {
                return make_cond_search_key_static(*get_registry_ptr(), *schema, slot, val);
            }
        }
        if (!set(field_path, val)) { return {}; }
        return serialize_field_for_search_key(field_path);
    }

private:
    MemberStatus read_member(std::uint32_t id, const FieldValue*& out) const noexcept;
    friend class DssDomainShmStore;
    bool index_words(std::array<std::size_t, 4U>& conditions) const noexcept;
    void extract_key_into(std::vector<std::uint8_t>& out) const;
    // Only the store can offer an owned octet sequence for transfer.
    static std::size_t fixed_octet_prefix(const TypeDescriptor* descriptor);
    void release_snapshot(std::vector<std::uint8_t>& bytes) noexcept;
    std::vector<std::uint8_t>* reusable_word_tail() noexcept;
    std::size_t octet_prefix_size();
    bool from_snapshot(const std::uint8_t* prefix, std::size_t size,
                       std::vector<std::uint8_t>& bytes, CdrProfile profile);
    struct Impl;
    std::unique_ptr<Impl> impl_;

    const CTypeRegistry* get_registry_ptr() const noexcept;
    std::vector<uint8_t> serialize_field_for_search_key(const std::string& field_path) const;
};

} // namespace DSS

DSS_POP_DLL_WARNINGS

#endif // DSS_PUBLIC_CDYNAMICINSTANCE_H
