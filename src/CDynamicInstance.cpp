#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include "CDynamicInstance.h"
#include "DssText.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <unordered_set>

namespace DSS {

namespace {
// Copy the legacy native scalar representation into owned octets. The source
// is passed by value so vector reallocation cannot invalidate its address.
template <typename T>
void append_cdr_scalar(std::vector<uint8_t>& out, const T value)
{
    static_assert(std::is_arithmetic_v<T> && std::is_trivially_copyable_v<T>);
    const auto offset = out.size();
    if (sizeof(T) > (out.max_size() - offset)) {
        throw std::length_error{"DSS CDR output exceeds buffer limit"};
    }
    out.resize(offset + sizeof(T));
    static_cast<void>(std::memcpy(&out.at(offset), &value, sizeof(T)));
}

uint32_t cdr_count(const size_t count)
{
    if (count > std::numeric_limits<uint32_t>::max()) {
        throw std::length_error{"DSS CDR length exceeds 32 bits"};
    }
    return static_cast<uint32_t>(count);
}

std::string read_char_array(const std::vector<uint8_t>& bytes, const size_t start, const size_t count)
{
    if ((start > bytes.size()) || (count > (bytes.size() - start))) {
        return {};
    }
    size_t length{0U};
    while ((length < count) && (bytes.at(start + length) != 0U)) {
        ++length;
    }
    std::string text(length, '\0');
    if (length > 0U) {
        static_cast<void>(std::memcpy(text.data(), &bytes.at(start), length));
    }
    return text;
}
} // namespace

void CdrStream::write_header(std::vector<uint8_t>& buf) {
    constexpr std::array<uint8_t, ENCAPSULATION_HEADER_SIZE> header{0U, 1U, 0U, 0U}; // CDR_LE
    buf.insert(buf.end(), header.begin(), header.end());
}

bool CdrStream::verify_and_skip_header(const uint8_t* data, size_t size, size_t& offset) {
    if (!data || size < ENCAPSULATION_HEADER_SIZE) {
        std::cerr << "  [DSS ERROR] Invalid CDR buffer: smaller than 4-byte encapsulation header\n";
        return false;
    }
    if (data[0] != 0x00 || data[1] != 0x01) {
        std::cerr << "  [DSS ERROR] Unsupported CDR encapsulation id: 0x"
                  << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(data[0])
                  << std::setw(2) << std::setfill('0') << static_cast<int>(data[1])
                  << std::setfill(' ') << std::dec << "\n";
        return false;
    }
    offset = ENCAPSULATION_HEADER_SIZE;
    return true;
}

void CdrStream::align_write(std::vector<uint8_t>& buf, size_t alignment, size_t base_offset) {
    if (alignment <= 1) { return; }
    size_t current_data_offset = buf.size() - base_offset;
    size_t rem = current_data_offset % alignment;
    if (rem != 0) {
        buf.insert(buf.end(), alignment - rem, 0x00);
    }
}

void CdrStream::align_read(size_t& offset, size_t alignment, size_t base_offset) {
    if (alignment <= 1) { return; }
    size_t current_data_offset = offset - base_offset;
    size_t rem = current_data_offset % alignment;
    if (rem != 0) {
        offset += (alignment - rem);
    }
}

struct CDynamicInstance::Impl {
    const CTypeRegistry* registry = nullptr;
    const TypeDescriptor* schema = nullptr;
    // The frozen schema owns the name -> index mapping. Values stay in schema
    // order for the instance lifetime, with one extra slot for a union's _d.
    std::vector<FieldValue> fields_;
    std::unordered_set<std::string> present_optional_fields; // Tracks @optional fields that have been explicitly set
    int32_t union_discriminator_value = 0;                   // Currently active discriminator (_d) value when type is UNION

    // Reuse a private decode target. Only a complete sample replaces the
    // active values. Nested shared_ptrs must never alias the active sample.
    std::unique_ptr<Impl> pending_;
    // Computed only on a store read. The registry freezes the effective schema.
    std::optional<std::size_t> octet_prefix_{};

    // A frozen STRUCT can have a run of required 32-bit scalars, optionally
    // followed by one octet sequence. No alignment gaps or optional headers
    // occur in this layout under either profile. Zero selects the general codec.
    std::size_t words_{0U};
    std::vector<std::uint8_t> pending_bytes_;

    Impl() = default;
    Impl(const Impl& other)
        : registry(other.registry),
          schema(other.schema),
          fields_(other.fields_),
          present_optional_fields(other.present_optional_fields),
          union_discriminator_value(other.union_discriminator_value),
          words_(other.words_) {}
    Impl& operator=(const Impl& other) {
        if (this != &other) {
            pending_.reset();
            octet_prefix_.reset();
            words_ = other.words_;
            pending_bytes_.clear();
            registry = other.registry;
            schema = other.schema;
            fields_ = other.fields_;
            present_optional_fields = other.present_optional_fields;
            union_discriminator_value = other.union_discriminator_value;
        }
        return *this;
    }
    Impl(Impl&&) noexcept = default;
    Impl& operator=(Impl&&) noexcept = default;

    std::size_t field_index(const std::string& name) const {
        if (schema == nullptr) { return fields_.size(); }
        if ((schema->category == TypeDescriptor::Category::UNION) && (name == "_d")) {
            return schema->members.size();
        }
        const auto found = schema->member_index_map.find(name);
        return (found == schema->member_index_map.end()) ? fields_.size() : found->second;
    }

    FieldValue* field_at(const std::size_t slot) noexcept {
        return (slot < fields_.size()) ? &fields_[slot] : nullptr;
    }

    const FieldValue* field_at(const std::size_t slot) const noexcept {
        return (slot < fields_.size()) ? &fields_[slot] : nullptr;
    }

    inline const MemberDescriptor& get_resolved_member(size_t idx) const {
        if (idx < schema->resolved_members.size()) { return schema->resolved_members[idx]; }
        return schema->members[idx];
    }


    // @optional field presence check and reset API
    bool is_optional_present(const std::string& field_name) const {
        return present_optional_fields.count(field_name) > 0U;
    }

    void reset_optional(const std::string& field_name) {
        if (schema == nullptr) { return; }
        const auto idx = schema->find_member_index(field_name);
        if (idx < 0) { return; }
        const auto slot = static_cast<std::size_t>(idx);
        if (!schema->members.at(slot).is_optional) { return; }
        static_cast<void>(present_optional_fields.erase(field_name));
        auto* const value = field_at(slot);
        if (value != nullptr) {
            clear_field(*value, get_resolved_member(slot));
        }
    }

    // Reset all field values in-place for zero-allocation instance reuse (0 create() calls)
    void clear() {
        if (!schema) { return; }
        present_optional_fields.clear();

        if (schema->category == TypeDescriptor::Category::UNION) {
            union_discriminator_value = 0;
            if (!schema->members.empty() && !schema->members[0].case_discriminators.empty()) {
                union_discriminator_value = schema->members[0].case_discriminators[0];
            }
            fields_.back() = union_discriminator_value;
        }

        for (size_t i = 0; i < schema->members.size(); ++i) {
            const MemberDescriptor& resolved = get_resolved_member(i);
            FieldValue* fv = field_at(i);
            if (!fv) { continue; }

            clear_field(*fv, resolved);
        }
    }

    static void clear_field(FieldValue& value, const MemberDescriptor& resolved) {
        std::visit([&](auto& arg) {
            using T = std::decay_t<decltype(arg)>;
            if constexpr (std::is_same_v<T, bool>) {
                arg = false;
            } else if constexpr (std::is_arithmetic_v<T>) {
                arg = T(0);
            } else if constexpr (std::is_same_v<T, std::string>) {
                arg.clear();
            } else if constexpr (std::is_same_v<T, std::vector<uint8_t>>) {
                if (resolved.is_sequence()) {
                    arg.clear();
                } else {
                    std::fill(arg.begin(), arg.end(), uint8_t(0));
                }
            } else if constexpr (std::is_same_v<T, std::shared_ptr<CDynamicInstance>>) {
                if (arg) { arg->clear(); }
            } else if constexpr (std::is_same_v<T, std::vector<std::shared_ptr<CDynamicInstance>>>) {
                if (resolved.is_sequence()) {
                    arg.clear();
                } else {
                    for (auto& elem : arg) {
                        if (elem) { elem->clear(); }
                    }
                }
            }
        }, value);
    }

    void reset() { clear(); }

    static size_t primitive_byte_size(FieldKind k) {
        switch (k) {
            case FieldKind::BOOLEAN:
            case FieldKind::BYTE:
            case FieldKind::CHAR8:   return 1;
            case FieldKind::INT16:
            case FieldKind::UINT16:  return 2;
            case FieldKind::INT32:
            case FieldKind::UINT32:
            case FieldKind::FLOAT32:
            case FieldKind::ENUM:    return 4;
            case FieldKind::INT64:
            case FieldKind::UINT64:
            case FieldKind::FLOAT64: return 8;
            default:                 return 1;
        }
    }

    // ------------------------------------------------------------------------
    // Range-checked numeric assignment helpers (reject silent truncation/overflow)
    // ------------------------------------------------------------------------
    template <typename Target, typename V>
    static bool fits_in(V v) noexcept {
        if constexpr (std::is_enum_v<V>) {
            return fits_in<Target>(static_cast<std::underlying_type_t<V>>(v));
        } else if constexpr (std::is_same_v<Target, bool> || std::is_same_v<V, bool>) {
            return true;
        } else if constexpr (std::is_floating_point_v<Target>) {
            return true;
        } else if constexpr (std::is_floating_point_v<V>) {
            if (!std::isfinite(v)) { return false; } // NaN / Inf
            // Exact IEEE-754 power-of-two bounds (identical on x86 long double, MSVC and ARM64):
            //   signed   : [-2^digits, 2^digits)   unsigned : [0, 2^digits)
            // Fractions are truncated toward zero first, so -0.5 is accepted for unsigned targets.
            const double x = std::trunc(static_cast<double>(v));
            const double hi_excl = std::ldexp(1.0, std::numeric_limits<Target>::digits);
            const double lo_incl = std::is_signed_v<Target> ? -hi_excl : 0.0;
            return x >= lo_incl && x < hi_excl;
        } else {
            if constexpr (std::is_signed_v<V>) {
                const int64_t sv = static_cast<int64_t>(v);
                if (sv < 0) {
                    if constexpr (std::is_signed_v<Target>) {
                        return sv >= static_cast<int64_t>(std::numeric_limits<Target>::lowest());
                    } else {
                        return false;
                    }
                }
                return static_cast<uint64_t>(sv) <= static_cast<uint64_t>(std::numeric_limits<Target>::max());
            } else {
                return static_cast<uint64_t>(v) <= static_cast<uint64_t>(std::numeric_limits<Target>::max());
            }
        }
    }

    template <typename V>
    static bool value_fits_kind(FieldKind kind, const V& v) noexcept {
        switch (kind) {
            case FieldKind::BYTE:    return fits_in<uint8_t>(v);
            case FieldKind::CHAR8:   return fits_in<uint8_t>(v) || fits_in<int8_t>(v);
            case FieldKind::INT16:   return fits_in<int16_t>(v);
            case FieldKind::UINT16:  return fits_in<uint16_t>(v);
            case FieldKind::INT32:
            case FieldKind::ENUM:    return fits_in<int32_t>(v);
            case FieldKind::UINT32:  return fits_in<uint32_t>(v);
            case FieldKind::INT64:   return fits_in<int64_t>(v);
            case FieldKind::UINT64:  return fits_in<uint64_t>(v);
            case FieldKind::BOOLEAN:
            case FieldKind::FLOAT32:
            case FieldKind::FLOAT64: return true;
            default:                 return false;
        }
    }

    // Validate all values before modifying a live slice. Each instantiation
    // visits scalar leaves in row-major order and never crosses a subarray.
    template <typename Array>
    static bool array_fits_kind(const FieldKind kind, const Array& source) {
        bool valid{true};
        detail::visit_array_elements(source, [kind, &valid](const auto value) {
            valid = valid && value_fits_kind(kind, value);
        });
        return valid;
    }

    template <typename Array>
    static void encode_array(const FieldKind kind, const Array& source, uint8_t* const output,
                             const size_t width) {
        size_t offset{0U};
        detail::visit_array_elements(source, [kind, output, width, &offset](const auto value) {
            encode_primitive_element(kind, &output[offset], value);
            offset += width;
        });
    }

    // std::stoull("-1") wraps to UINT64_MAX instead of throwing: reject a leading '-' for unsigned parsing.
    static bool has_leading_minus(const std::string& token) noexcept {
        const size_t first = token.find_first_not_of(" \t\r\n");
        return first != std::string::npos && token[first] == '-';
    }

    static void log_range_error(const std::string& path, FieldKind kind) {
        std::cerr << "  [DSS ERROR] Value out of range for " << to_string(kind)
                  << " field '" << path << "'\n";
    }

    // CHAR8 accepts signed character codes as well as unsigned bytes. Convert
    // a validated floating input via a type spanning both ranges before wrapping.
    template <typename Target, typename V>
    static Target encode_number(const V value) noexcept {
        if constexpr (std::is_same_v<Target, uint8_t> && std::is_floating_point_v<V>) {
            return static_cast<uint8_t>(static_cast<int16_t>(value));
        } else {
            return static_cast<Target>(value);
        }
    }

    template <typename ValT>
    static void encode_primitive_element(FieldKind kind, uint8_t* dst, const ValT& val) {
        switch (kind) {
            case FieldKind::BOOLEAN: {
                uint8_t v = 0;
                if constexpr (std::is_enum_v<ValT>) {
                    v = (static_cast<std::underlying_type_t<ValT>>(val) != 0) ? 1 : 0;
                } else {
                    v = (val != ValT(0)) ? 1 : 0;
                }
                static_cast<void>(std::memcpy(dst, &v, 1));
                break;
            }
            case FieldKind::BYTE:
            case FieldKind::CHAR8: {
                const uint8_t v = encode_number<uint8_t>(val);
                static_cast<void>(std::memcpy(dst, &v, 1));
                break;
            }
            case FieldKind::INT16: {
                int16_t v = static_cast<int16_t>(val);
                static_cast<void>(std::memcpy(dst, &v, sizeof(v)));
                break;
            }
            case FieldKind::UINT16: {
                uint16_t v = static_cast<uint16_t>(val);
                static_cast<void>(std::memcpy(dst, &v, sizeof(v)));
                break;
            }
            case FieldKind::INT32:
            case FieldKind::ENUM: {
                int32_t v = static_cast<int32_t>(val);
                static_cast<void>(std::memcpy(dst, &v, sizeof(v)));
                break;
            }
            case FieldKind::UINT32: {
                uint32_t v = static_cast<uint32_t>(val);
                static_cast<void>(std::memcpy(dst, &v, sizeof(v)));
                break;
            }
            case FieldKind::INT64: {
                int64_t v = static_cast<int64_t>(val);
                static_cast<void>(std::memcpy(dst, &v, sizeof(v)));
                break;
            }
            case FieldKind::UINT64: {
                uint64_t v = static_cast<uint64_t>(val);
                static_cast<void>(std::memcpy(dst, &v, sizeof(v)));
                break;
            }
            case FieldKind::FLOAT32: {
                float v = static_cast<float>(val);
                static_cast<void>(std::memcpy(dst, &v, sizeof(v)));
                break;
            }
            case FieldKind::FLOAT64: {
                double v = static_cast<double>(val);
                static_cast<void>(std::memcpy(dst, &v, sizeof(v)));
                break;
            }
            default: break; // Non-numeric kinds are rejected by value_fits_kind.
        }
    }

    template <typename Target, typename V>
    static Target decode_number(const V value) noexcept {
        if constexpr (std::is_floating_point_v<V> && std::is_integral_v<Target> &&
                      !std::is_same_v<Target, bool>) {
            // Failed reads use the same fallback as missing or unparseable fields.
            if (!fits_in<Target>(value)) { return Target{}; }
        }
        return static_cast<Target>(value);
    }

    template <typename V>
    static V read_primitive(const uint8_t* const src) noexcept {
        V value{};
        static_cast<void>(std::memcpy(&value, src, sizeof(value)));
        return value;
    }

    template <typename OutT>
    static OutT decode_primitive_element(FieldKind kind, const uint8_t* src) {
        switch (kind) {
            case FieldKind::BOOLEAN: return static_cast<OutT>(read_primitive<uint8_t>(src) != 0U);
            case FieldKind::BYTE:
            case FieldKind::CHAR8:   return static_cast<OutT>(read_primitive<uint8_t>(src));
            case FieldKind::INT16:   return static_cast<OutT>(read_primitive<int16_t>(src));
            case FieldKind::UINT16:  return static_cast<OutT>(read_primitive<uint16_t>(src));
            case FieldKind::INT32:
            case FieldKind::ENUM:    return static_cast<OutT>(read_primitive<int32_t>(src));
            case FieldKind::UINT32:  return static_cast<OutT>(read_primitive<uint32_t>(src));
            case FieldKind::INT64:   return static_cast<OutT>(read_primitive<int64_t>(src));
            case FieldKind::UINT64:  return static_cast<OutT>(read_primitive<uint64_t>(src));
            case FieldKind::FLOAT32: return decode_number<OutT>(read_primitive<float>(src));
            case FieldKind::FLOAT64: return decode_number<OutT>(read_primitive<double>(src));
            default:                 return static_cast<OutT>(read_primitive<uint8_t>(src));
        }
    }

    static FieldValue decode_primitive_element_to_variant(FieldKind kind, const uint8_t* src) {
        switch (kind) {
            case FieldKind::BOOLEAN: return decode_primitive_element<bool>(kind, src);
            case FieldKind::BYTE:
            case FieldKind::CHAR8:   return decode_primitive_element<uint8_t>(kind, src);
            case FieldKind::INT16:   return decode_primitive_element<int16_t>(kind, src);
            case FieldKind::UINT16:  return decode_primitive_element<uint16_t>(kind, src);
            case FieldKind::INT32:
            case FieldKind::ENUM:    return decode_primitive_element<int32_t>(kind, src);
            case FieldKind::UINT32:  return decode_primitive_element<uint32_t>(kind, src);
            case FieldKind::INT64:   return decode_primitive_element<int64_t>(kind, src);
            case FieldKind::UINT64:  return decode_primitive_element<uint64_t>(kind, src);
            case FieldKind::FLOAT32: return decode_primitive_element<float>(kind, src);
            case FieldKind::FLOAT64: return decode_primitive_element<double>(kind, src);
            default:                 return decode_primitive_element<uint8_t>(kind, src);
        }
    }

    static bool parse_primitive_element_from_string(const CTypeRegistry* reg,
                                                    const MemberDescriptor& resolved,
                                                    const std::string& token,
                                                    uint8_t* dst)
    {
        try {
            switch (resolved.kind) {
                case FieldKind::BOOLEAN: {
                    uint8_t v = (token == "true" || token == "TRUE" || token == "1" || token == "yes") ? 1 : 0;
                    static_cast<void>(std::memcpy(dst, &v, 1));
                    return true;
                }
                case FieldKind::BYTE:
                case FieldKind::CHAR8: {
                    uint8_t v = 0;
                    if (!token.empty()) {
                        if (resolved.kind == FieldKind::CHAR8 && token.size() == 1 &&
                            !::DSS::text::digit(token[0])) {
                            // Single non-digit character literal for CHAR8 (e.g. "A", "-", "+")
                            v = static_cast<uint8_t>(token[0]);
                        } else {
                            if (has_leading_minus(token)) { return false; }
                            try {
                                const unsigned long ul = std::stoul(token, nullptr, 0);
                                if (ul > 0xFFUL) { return false; }
                                v = static_cast<uint8_t>(ul);
                            } catch (const std::out_of_range&) {
                                return false;                   // huge numeric literal: never reinterpret as a character
                            } catch (const std::invalid_argument&) {
                                return false;
                            }
                        }
                    }
                    static_cast<void>(std::memcpy(dst, &v, 1));
                    return true;
                }
                case FieldKind::INT16:   { const long long raw = std::stoll(token, nullptr, 0); if (!fits_in<int16_t>(raw)) { return false; } int16_t v = static_cast<int16_t>(raw); std::memcpy(dst, &v, sizeof(v)); return true; }
                case FieldKind::UINT16:  { if (has_leading_minus(token)) { return false; } const unsigned long long raw = std::stoull(token, nullptr, 0); if (!fits_in<uint16_t>(raw)) { return false; } uint16_t v = static_cast<uint16_t>(raw); std::memcpy(dst, &v, sizeof(v)); return true; }
                case FieldKind::INT32:
                case FieldKind::ENUM: {
                    int32_t v = 0;
                    bool matched_enum = false;
                    if (resolved.kind == FieldKind::ENUM && reg) {
                        const TypeDescriptor* enum_td = reg->get_type(resolved.non_basic_type_name);
                        std::string short_in = token;
                        if (auto colon = short_in.rfind("::"); colon != std::string::npos) { short_in = short_in.substr(colon + 2); }
                        if (enum_td) {
                            for (const auto& e : enum_td->enumerators) {
                                if (e.name == token || e.name == short_in) { v = e.value; matched_enum = true; break; }
                            }
                        }
                    }
                    if (!matched_enum) { const long long raw = std::stoll(token, nullptr, 0); if (!fits_in<int32_t>(raw)) { return false; } v = static_cast<int32_t>(raw); }
                    static_cast<void>(std::memcpy(dst, &v, sizeof(v)));
                    return true;
                }
                case FieldKind::UINT32:  { if (has_leading_minus(token)) { return false; } const unsigned long long raw = std::stoull(token, nullptr, 0); if (!fits_in<uint32_t>(raw)) { return false; } uint32_t v = static_cast<uint32_t>(raw); std::memcpy(dst, &v, sizeof(v)); return true; }
                case FieldKind::INT64:   { int64_t v = static_cast<int64_t>(std::stoll(token, nullptr, 0)); std::memcpy(dst, &v, sizeof(v)); return true; }
                case FieldKind::UINT64:  { if (has_leading_minus(token)) { return false; } uint64_t v = static_cast<uint64_t>(std::stoull(token, nullptr, 0)); std::memcpy(dst, &v, sizeof(v)); return true; }
                case FieldKind::FLOAT32: { float v = std::stof(token); std::memcpy(dst, &v, sizeof(v)); return true; }
                case FieldKind::FLOAT64: { double v = std::stod(token); std::memcpy(dst, &v, sizeof(v)); return true; }
                default: {
                    if (has_leading_minus(token)) { return false; }
                    unsigned long dul = token.empty() ? 0UL : std::stoul(token, nullptr, 0);
                    if (dul > 0xFFUL) { return false; }
                    uint8_t v = static_cast<uint8_t>(dul);
                    static_cast<void>(std::memcpy(dst, &v, 1));
                    return true;
                }
            }
        } catch (...) {
            return false;
        }
    }

    static inline std::atomic<size_t>& create_counter_ref() noexcept {
        static std::atomic<size_t> counter{0};
        return counter;
    }
    static size_t get_create_call_count() noexcept {
        return create_counter_ref().load(std::memory_order_relaxed);
    }
    static void reset_create_call_count() noexcept {
        create_counter_ref().store(0, std::memory_order_relaxed);
    }

    static std::shared_ptr<CDynamicInstance> create(
        const CTypeRegistry& reg,
        const std::string& fq_type_name,
        int depth = 0)
    {
        create_counter_ref().fetch_add(1, std::memory_order_relaxed);
        if (depth > 32) {
            std::cerr << "  [DSS ERROR] Max struct/union nesting depth exceeded for: " << fq_type_name << "\n";
            return nullptr;
        }
        const TypeDescriptor* td = reg.get_type(fq_type_name);
        if (!td || (td->category != TypeDescriptor::Category::STRUCT &&
                    td->category != TypeDescriptor::Category::UNION)) {
            std::cerr << "  [DSS ERROR] Struct/Union type not found in registry: " << fq_type_name << "\n";
            return nullptr;
        }

        if (td->resolved_members.size() != td->members.size()) { return nullptr; }
        bool flat{td->category == TypeDescriptor::Category::STRUCT};
        std::size_t words{0U};
        for (std::size_t i{0U}; i < td->resolved_members.size(); ++i) {
            const auto& member = td->resolved_members.at(i);
            if (!member.valid_array_size()) { return nullptr; }
            if (!flat || td->members.at(i).is_optional || member.is_array()) {
                flat = false;
            } else if (member.is_sequence()) {
                flat = (member.kind == FieldKind::BYTE) && ((i + 1U) == td->members.size());
            } else {
                flat = (member.kind == FieldKind::INT32) || (member.kind == FieldKind::UINT32) ||
                       (member.kind == FieldKind::ENUM) ||
                       ((member.kind == FieldKind::FLOAT32) && (sizeof(float) == sizeof(uint32_t)));
                ++words;
            }
        }
        if (depth == 0) {
            if (!reg.freeze_type(td->fq_name)) { return nullptr; }
        }

        auto inst = std::make_shared<CDynamicInstance>();
        inst->schema = td;
        Impl& dst = *inst->impl_;
        dst.registry = &reg;
        dst.schema = td;
        dst.words_ = flat ? words : 0U;
        const bool is_union = (td->category == TypeDescriptor::Category::UNION);
        dst.fields_.resize(td->members.size() + (is_union ? 1U : 0U));

        if (is_union) {
            if (!td->members.empty() && !td->members[0].case_discriminators.empty()) {
                dst.union_discriminator_value = td->members[0].case_discriminators[0];
            }
            dst.fields_.back() = dst.union_discriminator_value;
        }

        for (std::size_t slot = 0U; slot < td->members.size(); ++slot) {
            const auto& resolved = td->resolved_members.at(slot);
            auto& field = dst.fields_.at(slot);

            if (resolved.is_sequence()) {
                if ((resolved.kind == FieldKind::STRUCT || resolved.kind == FieldKind::UNION) &&
                    reg.get_type(resolved.non_basic_type_name)) {
                    field = std::vector<std::shared_ptr<CDynamicInstance>>{};
                } else {
                    field = std::vector<uint8_t>{};
                }
                continue;
            }

            if (resolved.is_array()) {
                if ((resolved.kind == FieldKind::STRUCT || resolved.kind == FieldKind::UNION) &&
                    reg.get_type(resolved.non_basic_type_name)) {
                    std::vector<std::shared_ptr<CDynamicInstance>> arr_structs;
                    uint32_t cnt = resolved.total_array_elements();
                    for (uint32_t i = 0; i < cnt; ++i) {
                        arr_structs.push_back(create(reg, resolved.non_basic_type_name, depth + 1));
                    }
                    field = std::move(arr_structs);
                } else {
                    size_t total_bytes = resolved.total_array_elements() * primitive_byte_size(resolved.kind);
                    field = std::vector<uint8_t>(total_bytes, 0);
                }
                continue;
            }

            switch (resolved.kind) {
                case FieldKind::BOOLEAN: field = false; break;
                case FieldKind::BYTE:
                case FieldKind::CHAR8:   field = uint8_t(0); break;
                case FieldKind::INT16:   field = int16_t(0); break;
                case FieldKind::UINT16:  field = uint16_t(0); break;
                case FieldKind::INT32:
                case FieldKind::ENUM:    field = int32_t(0); break;
                case FieldKind::UINT32:  field = uint32_t(0); break;
                case FieldKind::INT64:   field = int64_t(0); break;
                case FieldKind::UINT64:  field = uint64_t(0); break;
                case FieldKind::FLOAT32: field = 0.0f; break;
                case FieldKind::FLOAT64: field = 0.0; break;
                case FieldKind::STRING:  field = std::string{}; break;
                case FieldKind::STRUCT:
                case FieldKind::UNION:
                    if (reg.get_type(resolved.non_basic_type_name)) {
                        field = create(reg, resolved.non_basic_type_name, depth + 1);
                    } else {
                        std::cerr << "  [DSS WARN] Missing struct/union definition for '" << resolved.non_basic_type_name
                                  << "' (field '" << td->members.at(slot).name << "')\n";
                        field = std::shared_ptr<CDynamicInstance>(nullptr);
                    }
                    break;
                default:
                    field = int32_t(0);
                    break;
            }
        }
        return inst;
    }

    struct ParsedPathSegment {
        std::string field_name;      // Field name before '[' or '.'
        std::string tail;            // Remaining path after first '.' (empty if none)
        std::vector<size_t> indices; // All [i][j][k]... indices in row-major order

        bool has_index() const noexcept { return !indices.empty(); }
    };

    struct ResolvedIndexSlice {
        size_t flat_elem_idx = 0;      // Starting element offset in flattened storage (units of base elements)
        size_t slice_elem_count = 1;   // Number of base elements covered by this slice
        size_t required_seq_elems = 0; // Minimum total base elements required if sequence auto-grows (0 for fixed arrays)
        size_t outer_dim_size = 1;     // Next unindexed dimension size if !is_single_element, else 1
        size_t consumed_arr_dims = 0;  // Number of array_dimensions consumed by indices
        bool   is_single_element = false;
        bool   is_sequence_dim = false;

        bool fits_byte_storage(const size_t width, const size_t max_bytes) const noexcept {
            const auto limit = (width == 0U) ? 0U : (max_bytes / width);
            return (width > 0U) && (flat_elem_idx <= limit) &&
                   (slice_elem_count <= (limit - flat_elem_idx)) &&
                   (required_seq_elems <= limit);
        }
    };

    static bool parse_strict_index(std::string_view token, size_t& out_idx) noexcept {
        if (token.empty()) { return false; }
        size_t val = 0;
        constexpr size_t max_v = std::numeric_limits<size_t>::max();
        for (char c : token) {
            if (c < '0' || c > '9') { return false; }
            const size_t d = static_cast<size_t>(c - '0');
            if (val > (max_v - d) / 10) { return false; }
            val = val * 10 + d;
        }
        out_idx = val;
        return true;
    }

    static bool parse_path_segment(const std::string& path, ParsedPathSegment& out, bool log_error = true) {
        out = ParsedPathSegment{};
        if (path.empty()) {
            if (log_error) { std::cerr << "  [DSS ERROR] Empty field path.\n"; }
            return false;
        }

        const size_t dot_pos = path.find('.');
        std::string_view head = (dot_pos == std::string::npos)
                                    ? std::string_view(path)
                                    : std::string_view(path).substr(0, dot_pos);
        if (dot_pos != std::string::npos) {
            if (dot_pos + 1 >= path.size()) {
                if (log_error) { std::cerr << "  [DSS ERROR] Trailing dot in path: '" << path << "'\n"; }
                return false;
            }
            out.tail = path.substr(dot_pos + 1);
        }

        const size_t b_start = head.find('[');
        if (b_start == std::string_view::npos) {
            if (head.empty() || head.find(']') != std::string_view::npos) {
                if (log_error) { std::cerr << "  [DSS ERROR] Invalid field segment in path: '" << path << "'\n"; }
                return false;
            }
            out.field_name = std::string(head);
            return true;
        }

        if (b_start == 0) {
            if (log_error) { std::cerr << "  [DSS ERROR] Missing field name before '[' in path: '" << path << "'\n"; }
            return false;
        }
        out.field_name = std::string(head.substr(0, b_start));

        size_t pos = b_start;
        while (pos < head.size()) {
            if (head[pos] != '[') {
                if (log_error) { std::cerr << "  [DSS ERROR] Unexpected characters after ']' in path: '" << path << "'\n"; }
                return false;
            }
            const size_t b_end = head.find(']', pos + 1);
            if (b_end == std::string_view::npos || b_end <= pos + 1) {
                if (log_error) { std::cerr << "  [DSS ERROR] Invalid array/sequence index syntax in path: '" << path << "'\n"; }
                return false;
            }
            size_t idx = 0;
            if (!parse_strict_index(head.substr(pos + 1, b_end - pos - 1), idx)) {
                if (log_error) { std::cerr << "  [DSS ERROR] Invalid non-negative integer index in path: '" << path << "'\n"; }
                return false;
            }
            if (out.indices.size() >= 16) {
                if (log_error) { std::cerr << "  [DSS ERROR] Exceeded max index nesting depth (16) in path: '" << path << "'\n"; }
                return false;
            }
            out.indices.push_back(idx);
            pos = b_end + 1;
        }
        return true;
    }

    static bool resolve_nd_slice(const MemberDescriptor& resolved,
                                 const std::vector<size_t>& indices,
                                 const std::string& path_for_err,
                                 ResolvedIndexSlice& out,
                                 bool log_error = true)
    {
        out = ResolvedIndexSlice{};
        if (indices.empty()) { return false; }

        const bool is_seq = resolved.is_sequence();
        const auto& dims = resolved.array_dimensions;
        const size_t total_dims = (is_seq ? 1 : 0) + dims.size();

        if (total_dims == 0) {
            if (log_error) {
                std::cerr << "  [DSS ERROR] Field in path '" << path_for_err << "' is neither an array nor a sequence.\n";
            }
            return false;
        }
        if (indices.size() > total_dims) {
            if (log_error) {
                std::cerr << "  [DSS ERROR] Too many index dimensions (" << indices.size()
                          << " > " << total_dims << ") in path: '" << path_for_err << "'\n";
            }
            return false;
        }

        out.is_sequence_dim = is_seq;

        size_t seq_idx = 0;
        size_t arr_idx_offset = 0;
        if (is_seq) {
            seq_idx = indices[0];
            arr_idx_offset = 1;
            if (resolved.sequence_max_length > 0 &&
                seq_idx >= static_cast<size_t>(resolved.sequence_max_length)) {
                if (log_error) {
                    std::cerr << "  [DSS ERROR] Sequence index out of range in '" << path_for_err
                              << "' (idx=" << seq_idx << ", max=" << resolved.sequence_max_length << ")\n";
                }
                return false;
            }
        }

        const size_t k_arr = indices.size() - arr_idx_offset;
        const size_t d_arr = dims.size();

        size_t arr_total = 1;
        for (uint32_t d : dims) {
            if (d == 0) { return false; }
            if (arr_total > std::numeric_limits<size_t>::max() / static_cast<size_t>(d)) { return false; }
            arr_total *= static_cast<size_t>(d);
        }

        size_t sub_prefix = 0;
        for (size_t d = 0; d < k_arr; ++d) {
            const size_t dim_len = static_cast<size_t>(dims[d]);
            const size_t idx_val = indices[arr_idx_offset + d];
            if (idx_val >= dim_len) {
                if (log_error) {
                    std::cerr << "  [DSS ERROR] Array index out of range in '" << path_for_err
                              << "' (dim " << d << ": idx=" << idx_val << ", size=" << dim_len << ")\n";
                }
                return false;
            }
            sub_prefix = sub_prefix * dim_len + idx_val;
        }

        size_t sub_stride = 1;
        for (size_t d = k_arr; d < d_arr; ++d) {
            sub_stride *= static_cast<size_t>(dims[d]);
        }

        if (is_seq) {
            if (seq_idx == std::numeric_limits<size_t>::max() ||
                (seq_idx + 1) > std::numeric_limits<size_t>::max() / arr_total) {
                if (log_error) {
                    std::cerr << "  [DSS ERROR] Sequence index overflow in path: '" << path_for_err << "'\n";
                }
                return false;
            }
            out.required_seq_elems = (seq_idx + 1) * arr_total;
            out.flat_elem_idx = seq_idx * arr_total + sub_prefix * sub_stride;
        } else {
            out.required_seq_elems = 0;
            out.flat_elem_idx = sub_prefix * sub_stride;
        }

        out.slice_elem_count = sub_stride;
        out.consumed_arr_dims = k_arr;
        out.is_single_element = (k_arr == d_arr);
        out.outer_dim_size = (k_arr < d_arr) ? static_cast<size_t>(dims[k_arr]) : 1;
        return true;
    }

    bool get_field_info(const std::string& path, MemberDescriptor& out_resolved, MemberDescriptor* out_raw = nullptr) const {
        if (!schema || !registry) { return false; }

        ParsedPathSegment seg;
        if (!parse_path_segment(path, seg, false)) { return false; }

        if (schema->category == TypeDescriptor::Category::UNION &&
            seg.field_name == "_d" && !seg.has_index() && seg.tail.empty()) {
            out_resolved = registry->resolve_typedef(schema->union_discriminator);
            if (out_raw) { *out_raw = schema->union_discriminator; }
            return true;
        }

        for (const auto& raw_mem : schema->members) {
            if (raw_mem.name == seg.field_name) {
                MemberDescriptor resolved = registry->resolve_typedef(raw_mem);
                if (resolved.kind == FieldKind::UNKNOWN &&
                    (resolved.non_basic_type_name.find("NumericGUID") != std::string::npos)) {
                    resolved.kind = FieldKind::BYTE;
                    if (resolved.array_dimensions.empty()) { resolved.array_dimensions.push_back(16); }
                }

                ResolvedIndexSlice slice;
                if (seg.has_index()) {
                    if (!resolve_nd_slice(resolved, seg.indices, path, slice, false)) { return false; }
                }

                if (seg.tail.empty()) {
                    if (seg.has_index()) {
                        resolved.sequence_max_length = 0;
                        if (slice.consumed_arr_dims >= resolved.array_dimensions.size()) {
                            resolved.array_dimensions.clear();
                        } else if (slice.consumed_arr_dims > 0) {
                            resolved.array_dimensions.erase(
                                resolved.array_dimensions.begin(),
                                resolved.array_dimensions.begin() + static_cast<std::ptrdiff_t>(slice.consumed_arr_dims));
                        }
                    }
                    out_resolved = resolved;
                    if (out_raw) { *out_raw = raw_mem; }
                    return true;
                }
                if (resolved.kind == FieldKind::STRUCT || resolved.kind == FieldKind::UNION) {
                    if (seg.has_index()) {
                        if (!slice.is_single_element) { return false; }
                    } else if (resolved.is_sequence() || resolved.is_array()) {
                        return false;
                    }

                    auto propagate_flags = [&](bool ok) {
                        if (ok && out_raw) {
                            if (raw_mem.is_key) { out_raw->is_key = true; }
                            if (raw_mem.is_cond) { out_raw->is_cond = true; }
                            if (raw_mem.is_optional) { out_raw->is_optional = true; }
                        }
                        return ok;
                    };

                    auto* const slot_value = field_at(field_index(seg.field_name));
                    if (slot_value != nullptr) {
                        if (!seg.has_index()) {
                            if (auto* sub_ptr = std::get_if<std::shared_ptr<CDynamicInstance>>(slot_value)) {
                                if (*sub_ptr) {
                                    return propagate_flags((*sub_ptr)->get_field_info(seg.tail, out_resolved, out_raw));
                                }
                            }
                        } else {
                            if (auto* seq_vec = std::get_if<std::vector<std::shared_ptr<CDynamicInstance>>>(slot_value)) {
                                if (slice.flat_elem_idx < seq_vec->size() && (*seq_vec)[slice.flat_elem_idx]) {
                                    return propagate_flags((*seq_vec)[slice.flat_elem_idx]->get_field_info(seg.tail, out_resolved, out_raw));
                                }
                            }
                        }
                    }
                    auto temp_sub = CDynamicInstance::create(*registry, resolved.non_basic_type_name);
                    if (!temp_sub) { return false; }
                    return propagate_flags(temp_sub->get_field_info(seg.tail, out_resolved, out_raw));
                }
                return false;
            }
        }
        return false;
    }

    FieldKind get_field_kind(const std::string& path) const {
        MemberDescriptor resolved;
        if (!get_field_info(path, resolved)) { return FieldKind::UNKNOWN; }
        return resolved.kind;
    }

    std::string get_field_type_name(const std::string& path) const {
        MemberDescriptor resolved;
        if (!get_field_info(path, resolved)) { return "unknown"; }

        std::string desc = to_string(resolved.kind);
        if (resolved.is_sequence()) {
            std::string inner = resolved.non_basic_type_name.empty() ? desc : resolved.non_basic_type_name;
            if (resolved.is_array()) {
                for (uint32_t d : resolved.array_dimensions) { inner.push_back('['); inner += std::to_string(d); inner.push_back(']'); }
            }
            desc = "sequence<" + inner + ">";
        } else if (resolved.is_array()) {
            for (uint32_t d : resolved.array_dimensions) {
                desc.push_back('['); desc += std::to_string(d); desc.push_back(']');
            }
        } else if (resolved.kind == FieldKind::STRUCT || resolved.kind == FieldKind::UNION || resolved.kind == FieldKind::ENUM) {
            desc += " (" + resolved.non_basic_type_name + ")";
        }
        return desc;
    }

    MemberDescriptor get_field_type(const std::string& path) const {
        MemberDescriptor resolved, raw;
        if (!get_field_info(path, resolved, &raw)) {
            std::cerr << "  [DSS ERROR] Field '" << path << "' not found in type '"
                      << (schema ? schema->fq_name : "unknown") << "'\n";
            return resolved;
        }
        resolved.is_key = raw.is_key;
        resolved.is_cond = raw.is_cond;
        resolved.is_optional = raw.is_optional;
        return resolved;
    }

    bool print_field_type_info(const std::string& path, std::ostream& os = std::cout) const {
        MemberDescriptor resolved, raw;
        if (!get_field_info(path, resolved, &raw)) {
            os << "  [DSS ERROR] Field '" << path << "' not found in type '"
               << (schema ? schema->fq_name : "unknown") << "'.\n";
            return false;
        }

        os << "  +---------------------------------------------------------------------\n";
        os << "  | [Field Type Info] Path: " << path << "\n";
        os << "  +---------------------------------------------------------------------\n";
        os << "  | * Base Kind            : " << to_string(resolved.kind) << "\n";
        if (!resolved.non_basic_type_name.empty()) {
            os << "  | * Referenced FQN       : " << resolved.non_basic_type_name << "\n";
        }
        os << "  | * Attributes           : "
           << (raw.is_key ? "[@key] " : "")
           << (raw.is_cond ? "[@cond] " : "")
           << (raw.is_optional ? "[@optional] " : "")
           << (!raw.is_key && !raw.is_cond && !raw.is_optional ? "Normal Field" : "") << "\n";

        if (resolved.is_array()) {
            os << "  | * Fixed Array Size     : " << resolved.total_array_elements() << " elements\n";
        }
        if (resolved.is_sequence()) {
            os << "  | * Sequence Max Length  : " << (resolved.sequence_max_length < 0 ? "Unbounded" : std::to_string(resolved.sequence_max_length)) << "\n";
        }
        if (resolved.kind == FieldKind::STRING && resolved.string_max_length > 0) {
            os << "  | * String Max Length    : " << resolved.string_max_length << "\n";
        }
        if (resolved.kind == FieldKind::ENUM && registry) {
            const TypeDescriptor* enum_td = registry->get_type(resolved.non_basic_type_name);
            if (enum_td) {
                os << "  | * Enum Values          : ";
                for (size_t i = 0; i < enum_td->enumerators.size(); ++i) {
                    os << enum_td->enumerators[i].name << "(" << enum_td->enumerators[i].value << ")"
                       << (i + 1 < enum_td->enumerators.size() ? ", " : "");
                }
                os << "\n";
            }
        }
        os << "  +---------------------------------------------------------------------\n";
        return true;
    }

    // Activate @optional flag and auto-switch UNION discriminator on field assignment
    void mark_field_active(const std::string& member_name) {
        if ((schema != nullptr) && (schema->category == TypeDescriptor::Category::STRUCT)) {
            const auto index = schema->find_member_index(member_name);
            if ((index >= 0) && schema->members.at(static_cast<size_t>(index)).is_optional) {
                static_cast<void>(present_optional_fields.insert(member_name));
            }
        }
        if (schema && schema->category == TypeDescriptor::Category::UNION) {
            if (member_name == "_d") {
                if (auto* p = std::get_if<int32_t>(&fields_.back())) {
                    union_discriminator_value = *p;
                }
            } else {
                for (const auto& m : schema->members) {
                    if (m.name == member_name && !m.case_discriminators.empty()) {
                        union_discriminator_value = m.case_discriminators[0];
                        fields_.back() = union_discriminator_value;
                        break;
                    }
                }
            }
        }
    }

    bool set_from_string(const std::string& path, const std::string& str_val) {
        if (!schema || !registry) {
            std::cerr << "  [DSS ERROR] Instance schema is not initialized.\n";
            return false;
        }

        ParsedPathSegment seg;
        if (!parse_path_segment(path, seg, true)) { return false; }

        // Support direct assignment to UNION discriminator ("_d")
        if (schema->category == TypeDescriptor::Category::UNION &&
            seg.field_name == "_d" && !seg.has_index() && seg.tail.empty()) {
            {
                const size_t first = str_val.find_first_not_of(" \t\r\n");
                if (first != std::string::npos &&
                    (::DSS::text::digit(str_val[first]) ||
                     str_val[first] == '-' || str_val[first] == '+')) {
                    long long raw = 0;
                    try {
                        raw = std::stoll(str_val, nullptr, 0);
                    } catch (...) {
                        std::cerr << "  [DSS ERROR] Invalid union discriminator value '" << str_val << "'\n";
                        return false;
                    }
                    if (!fits_in<int32_t>(raw)) {
                        std::cerr << "  [DSS ERROR] Union discriminator out of int32 range: '" << str_val << "'\n";
                        return false;
                    }
                    union_discriminator_value = static_cast<int32_t>(raw);
                } else {
                    union_discriminator_value = registry->resolve_enum_or_int(str_val, schema->fq_name);
                }
            }
            fields_.back() = union_discriminator_value;
            return true;
        }

        if (seg.has_index()) {
            const std::string& arr_name = seg.field_name;
            auto* const slot_value = field_at(field_index(arr_name));
            if (slot_value == nullptr) {
                std::cerr << "  [DSS ERROR] Field '" << arr_name << "' not found in '" << schema->fq_name << "'\n";
                return false;
            }

            MemberDescriptor resolved;
            if (!get_field_info(arr_name, resolved)) { return false; }

            ResolvedIndexSlice slice;
            if (!resolve_nd_slice(resolved, seg.indices, path, slice, true)) { return false; }

            if (auto* byte_vec = std::get_if<std::vector<uint8_t>>(slot_value)) {
                if (!seg.tail.empty()) {
                    std::cerr << "  [DSS ERROR] Primitive array '" << arr_name << "' cannot have sub-field '" << seg.tail << "'\n";
                    return false;
                }
                size_t prim_size = primitive_byte_size(resolved.kind);
                if (prim_size == 0) { prim_size = 1; }
                if (!slice.fits_byte_storage(prim_size, byte_vec->max_size())) {
                    return false;
                }
                const size_t byte_off = slice.flat_elem_idx * prim_size;
                const size_t slice_bytes = slice.slice_elem_count * prim_size;

                if (slice.is_single_element) {
                    if (!slice.is_sequence_dim && byte_off + prim_size > byte_vec->size()) {
                        std::cerr << "  [DSS ERROR] Array index out of range in path: '" << path << "'\n";
                        return false;
                    }
                    uint8_t encoded[8]{};
                    if (!parse_primitive_element_from_string(registry, resolved, str_val, encoded)) {
                        std::cerr << "  [DSS ERROR] Failed to convert value '" << str_val << "' for field '" << path << "'\n";
                        return false;
                    }
                    if (slice.is_sequence_dim && byte_vec->size() < slice.required_seq_elems * prim_size) {
                        byte_vec->resize(slice.required_seq_elems * prim_size, 0);
                    }
                    static_cast<void>(std::memcpy(byte_vec->data() + byte_off, encoded, prim_size));
                    mark_field_active(arr_name);
                    return true;
                }

                // Partial-dimension slice (e.g. row m[1] of short[2][3] or childObjectiveIDs[i]):
                if (!slice.is_sequence_dim && byte_off + slice_bytes > byte_vec->size()) {
                    std::cerr << "  [DSS ERROR] Array slice out of range in path: '" << path << "'\n";
                    return false;
                }
                FieldValue temp_elem = std::vector<uint8_t>(slice_bytes, 0);
                MemberDescriptor elem_desc = resolved;
                elem_desc.sequence_max_length = 0;
                elem_desc.array_dimensions.assign(
                    resolved.array_dimensions.begin() + static_cast<std::ptrdiff_t>(slice.consumed_arr_dims),
                    resolved.array_dimensions.end());
                if (!assign_string_to_existing_variant(temp_elem, elem_desc, str_val, path)) {
                    return false;
                }
                if (slice.is_sequence_dim && byte_vec->size() < slice.required_seq_elems * prim_size) {
                    byte_vec->resize(slice.required_seq_elems * prim_size, 0);
                }
                const auto& elem_bytes = std::get<std::vector<uint8_t>>(temp_elem);
                static_cast<void>(std::memcpy(byte_vec->data() + byte_off, elem_bytes.data(), slice_bytes));
                mark_field_active(arr_name);
                return true;
            }

            if (auto* seq_vec = std::get_if<std::vector<std::shared_ptr<CDynamicInstance>>>(slot_value)) {
                if (!slice.is_single_element) {
                    std::cerr << "  [DSS ERROR] Full index required to access struct array/sequence element: '" << path << "'\n";
                    return false;
                }
                if (seg.tail.empty()) {
                    std::cerr << "  [DSS ERROR] Sub-field path required for struct array/sequence element: '" << path << "'\n";
                    return false;
                }
                if (!slice.is_sequence_dim) {
                    if (slice.flat_elem_idx >= seq_vec->size() || !(*seq_vec)[slice.flat_elem_idx]) {
                        std::cerr << "  [DSS ERROR] Struct array index out of range in path: '" << path << "'\n";
                        return false;
                    }
                } else {
                    while (seq_vec->size() < slice.required_seq_elems) {
                        auto elem = CDynamicInstance::create(*registry, resolved.non_basic_type_name);
                        if (!elem) { return false; }
                        seq_vec->push_back(std::move(elem));
                    }
                }
                bool ok = (*seq_vec)[slice.flat_elem_idx]->set_from_string(seg.tail, str_val);
                if (ok) { mark_field_active(arr_name); }
                return ok;
            }

            std::cerr << "  [DSS ERROR] Field '" << arr_name << "' is neither an array nor a sequence.\n";
            return false;
        }

        if (!seg.tail.empty()) {
            auto* const slot_value = field_at(field_index(seg.field_name));
            if (slot_value == nullptr) {
                std::cerr << "  [DSS ERROR] Field '" << seg.field_name << "' not found in '" << schema->fq_name << "' (path: " << path << ")\n";
                return false;
            }
            if (auto* nested = std::get_if<std::shared_ptr<CDynamicInstance>>(slot_value)) {
                if (*nested) {
                    bool ok = (*nested)->set_from_string(seg.tail, str_val);
                    if (ok) { mark_field_active(seg.field_name); }
                    return ok;
                }
            }
            std::cerr << "  [DSS ERROR] Field '" << seg.field_name << "' is not a nested struct/union (path: " << path << ")\n";
            return false;
        }

        auto* const slot_value = field_at(field_index(seg.field_name));
        MemberDescriptor resolved;
        if (slot_value == nullptr || !get_field_info(seg.field_name, resolved)) {
            std::cerr << "  [DSS ERROR] Field '" << seg.field_name << "' not found in '" << schema->fq_name << "'\n";
            return false;
        }

        bool ok = assign_string_to_existing_variant(*slot_value, resolved, str_val, path);
        if (ok) { mark_field_active(seg.field_name); }
        return ok;
    }

    static bool validate_and_apply_byte_buffer(std::vector<uint8_t>& target_val,
                                               const MemberDescriptor& resolved,
                                               std::vector<uint8_t>&& new_bytes,
                                               const std::string& path_for_err)
    {
        size_t prim_size = primitive_byte_size(resolved.kind);
        if (prim_size == 0) { prim_size = 1; }

        if (resolved.is_sequence()) {
            size_t elem_size = resolved.is_array()
                                   ? (resolved.total_array_elements() * prim_size)
                                   : prim_size;
            if (elem_size == 0) { elem_size = 1; }
            if (elem_size > 1 && (new_bytes.size() % elem_size) != 0) {
                std::cerr << "  [DSS ERROR] Raw byte length (" << new_bytes.size()
                          << ") is not a multiple of element size (" << elem_size
                          << " bytes) for sequence field '" << path_for_err << "'\n";
                return false;
            }
            size_t elem_count = new_bytes.size() / elem_size;
            if (resolved.sequence_max_length > 0 &&
                elem_count > static_cast<size_t>(resolved.sequence_max_length)) {
                std::cerr << "  [DSS ERROR] Sequence length (" << elem_count
                          << ") exceeds max length (" << resolved.sequence_max_length
                          << ") for field '" << path_for_err << "'\n";
                return false;
            }
            target_val = std::move(new_bytes);
            return true;
        }

        size_t fixed_len = target_val.size();
        if (fixed_len == 0 && resolved.is_array()) {
            fixed_len = resolved.total_array_elements() * prim_size;
        }
        if (prim_size > 1 && (new_bytes.size() % prim_size) != 0) {
            std::cerr << "  [DSS ERROR] Raw byte length (" << new_bytes.size()
                      << ") is not a multiple of element size (" << prim_size
                      << " bytes) for array field '" << path_for_err << "'\n";
            return false;
        }
        if (fixed_len > 0 && new_bytes.size() > fixed_len) {
            std::cerr << "  [DSS ERROR] Array input size (" << new_bytes.size()
                      << " bytes) exceeds fixed array size (" << fixed_len
                      << " bytes) for field '" << path_for_err << "'\n";
            return false;
        }
        if (fixed_len > 0) {
            new_bytes.resize(fixed_len, 0);
        }
        target_val = std::move(new_bytes);
        return true;
    }

    // Explicit raw-byte assignment API for array/sequence fields (supports nested & indexed paths).
    // For multi-byte primitive types (int16/int32/int64/float/double/enum), byte length must be
    // an exact multiple of the element byte size; unaligned lengths are rejected without zero-padding.
    bool set_raw_bytes(const std::string& path, const uint8_t* data, size_t len) {
        if (!schema || !registry) {
            std::cerr << "  [DSS ERROR] Instance schema is not initialized.\n";
            return false;
        }
        if (len > 0 && !data) {
            std::cerr << "  [DSS ERROR] Null data pointer with non-zero length for field '" << path << "'\n";
            return false;
        }

        ParsedPathSegment seg;
        if (!parse_path_segment(path, seg, true)) { return false; }

        if (seg.has_index()) {
            const std::string& arr_name = seg.field_name;
            auto* const slot_value = field_at(field_index(arr_name));
            if (slot_value == nullptr) {
                std::cerr << "  [DSS ERROR] Field '" << arr_name << "' not found in '" << schema->fq_name << "'\n";
                return false;
            }

            MemberDescriptor resolved;
            if (!get_field_info(arr_name, resolved)) { return false; }

            ResolvedIndexSlice slice;
            if (!resolve_nd_slice(resolved, seg.indices, path, slice, true)) { return false; }

            if (auto* seq_vec = std::get_if<std::vector<std::shared_ptr<CDynamicInstance>>>(slot_value)) {
                if (!slice.is_single_element) {
                    std::cerr << "  [DSS ERROR] Full index required to access struct array/sequence element: '" << path << "'\n";
                    return false;
                }
                if (seg.tail.empty()) {
                    std::cerr << "  [DSS ERROR] Sub-field path required for struct array/sequence element: '" << path << "'\n";
                    return false;
                }
                if (!slice.is_sequence_dim) {
                    if (slice.flat_elem_idx >= seq_vec->size() || !(*seq_vec)[slice.flat_elem_idx]) {
                        std::cerr << "  [DSS ERROR] Struct array index out of range in path: '" << path << "'\n";
                        return false;
                    }
                } else {
                    while (seq_vec->size() < slice.required_seq_elems) {
                        auto elem = CDynamicInstance::create(*registry, resolved.non_basic_type_name);
                        if (!elem) { return false; }
                        seq_vec->push_back(std::move(elem));
                    }
                }
                bool ok = (*seq_vec)[slice.flat_elem_idx]->set_raw_bytes(seg.tail, data, len);
                if (ok) { mark_field_active(arr_name); }
                return ok;
            }

            if (auto* byte_vec = std::get_if<std::vector<uint8_t>>(slot_value)) {
                if (!seg.tail.empty()) {
                    std::cerr << "  [DSS ERROR] Primitive array '" << arr_name << "' cannot have sub-field '" << seg.tail << "'\n";
                    return false;
                }
                size_t prim_size = primitive_byte_size(resolved.kind);
                if (prim_size == 0) { prim_size = 1; }
                if (!slice.fits_byte_storage(prim_size, byte_vec->max_size())) {
                    return false;
                }
                const size_t byte_off = slice.flat_elem_idx * prim_size;
                const size_t slice_bytes = slice.slice_elem_count * prim_size;

                if (slice.is_single_element) {
                    if (!slice.is_sequence_dim && byte_off + prim_size > byte_vec->size()) {
                        std::cerr << "  [DSS ERROR] Array index out of range in path: '" << path << "'\n";
                        return false;
                    }
                    if (len != prim_size) {
                        std::cerr << "  [DSS ERROR] Raw byte length (" << len
                                  << ") does not match element size (" << prim_size
                                  << " bytes) for field '" << path << "'\n";
                        return false;
                    }
                    if (slice.is_sequence_dim && byte_vec->size() < slice.required_seq_elems * prim_size) {
                        byte_vec->resize(slice.required_seq_elems * prim_size, 0);
                    }
                    static_cast<void>(std::memcpy(byte_vec->data() + byte_off, data, prim_size));
                    mark_field_active(arr_name);
                    return true;
                }

                // Partial-dimension slice (e.g., m[1], childObjectiveIDs[i], mats[1][0])
                if (!slice.is_sequence_dim && byte_off + slice_bytes > byte_vec->size()) {
                    std::cerr << "  [DSS ERROR] Array slice out of range in path: '" << path << "'\n";
                    return false;
                }
                if (prim_size > 1 && (len % prim_size) != 0) {
                    std::cerr << "  [DSS ERROR] Raw byte length (" << len
                              << ") is not a multiple of element size (" << prim_size
                              << " bytes) for field '" << path << "'\n";
                    return false;
                }
                if (len > slice_bytes) {
                    std::cerr << "  [DSS ERROR] Array input size (" << len
                              << " bytes) exceeds slice size (" << slice_bytes
                              << " bytes) for field '" << path << "'\n";
                    return false;
                }
                if (slice.is_sequence_dim && byte_vec->size() < slice.required_seq_elems * prim_size) {
                    byte_vec->resize(slice.required_seq_elems * prim_size, 0);
                }
                uint8_t* slice_ptr = byte_vec->data() + byte_off;
                static_cast<void>(std::memset(slice_ptr, 0, slice_bytes));
                if (len > 0) { std::memcpy(slice_ptr, data, len); }
                mark_field_active(arr_name);
                return true;
            }
            return false;
        }

        if (!seg.tail.empty()) {
            auto* const slot_value = field_at(field_index(seg.field_name));
            if (slot_value == nullptr) {
                std::cerr << "  [DSS ERROR] Field '" << seg.field_name << "' not found in '" << schema->fq_name << "' (path: " << path << ")\n";
                return false;
            }
            if (auto* nested = std::get_if<std::shared_ptr<CDynamicInstance>>(slot_value)) {
                if (*nested) {
                    bool ok = (*nested)->set_raw_bytes(seg.tail, data, len);
                    if (ok) { mark_field_active(seg.field_name); }
                    return ok;
                }
            }
            std::cerr << "  [DSS ERROR] Field '" << seg.field_name << "' is not a struct/union (path: " << path << ")\n";
            return false;
        }

        auto* const slot_value = field_at(field_index(seg.field_name));
        if (slot_value == nullptr) {
            std::cerr << "  [DSS ERROR] Field '" << seg.field_name << "' not found in '" << schema->fq_name << "'\n";
            return false;
        }
        if (auto* target_vec = std::get_if<std::vector<uint8_t>>(slot_value)) {
            MemberDescriptor resolved;
            if (!get_field_info(seg.field_name, resolved)) { return false; }
            std::vector<uint8_t> copy_bytes;
            if (len > 0) { copy_bytes.assign(data, data + len); }
            if (!validate_and_apply_byte_buffer(*target_vec, resolved, std::move(copy_bytes), path)) {
                return false;
            }
            mark_field_active(seg.field_name);
            return true;
        }
        std::cerr << "  [DSS ERROR] Field '" << path << "' is not a primitive array/sequence.\n";
        return false;
    }

    bool set_raw_bytes(const std::string& path, const std::vector<uint8_t>& bytes) {
        return set_raw_bytes(path, bytes.data(), bytes.size());
    }

    static bool assign_string_to_variant_static(const CTypeRegistry* reg,
                                                FieldValue& target_var,
                                                const MemberDescriptor& resolved,
                                                const std::string& str_val,
                                                const std::string& path_for_err)
    {
        bool ok = true;
        bool already_logged = false;
        std::visit([&](auto& target_val) {
            using TargetT = std::decay_t<decltype(target_val)>;
            try {
                if constexpr (std::is_same_v<TargetT, std::vector<uint8_t>>) {
                    // Fixed/sequence char buffers (char[N], char[M][N], sequence<char>):
                    // treat string assignment as literal bytes up to N (0-padded), while binary APIs
                    // (set_raw_bytes / std::vector<uint8_t> / bytes()) remain intact.
                    if (resolved.kind == FieldKind::CHAR8) {
                        std::vector<uint8_t> bytes(str_val.begin(), str_val.end());
                        if (!validate_and_apply_byte_buffer(target_val, resolved, std::move(bytes), path_for_err)) {
                            ok = false;
                            already_logged = true;
                        }
                        return;
                    }
                    size_t prim_size = primitive_byte_size(resolved.kind);
                    if (prim_size == 0) { prim_size = 1; }
                    size_t fixed_len = resolved.is_sequence() ? 0 : target_val.size();
                    if (fixed_len == 0 && !resolved.is_sequence() && resolved.is_array()) {
                        fixed_len = resolved.total_array_elements() * prim_size;
                    }
                    bool had_braces = (str_val.find('{') != std::string::npos || str_val.find('[') != std::string::npos);
                    std::string clean_str = str_val;
                    for (char& ch : clean_str) {
                        if (ch == '{' || ch == '}' || ch == '[' || ch == ']') { ch = ' '; }
                    }
                    if (clean_str.find(',') != std::string::npos || had_braces) {
                        std::vector<uint8_t> bytes;
                        std::stringstream ss(clean_str);
                        std::string token;
                        uint8_t elem_buf[8]{};
                        while (std::getline(ss, token, ',')) {
                            size_t first = token.find_first_not_of(" \t\r\n");
                            if (first == std::string::npos) { continue; }
                            size_t last = token.find_last_not_of(" \t\r\n");
                            std::string trimmed = token.substr(first, last - first + 1);
                            if (!parse_primitive_element_from_string(reg, resolved, trimmed, elem_buf)) {
                                ok = false;
                                return;
                            }
                            bytes.insert(bytes.end(), elem_buf, elem_buf + prim_size);
                        }
                        if (!validate_and_apply_byte_buffer(target_val, resolved, std::move(bytes), path_for_err)) {
                            ok = false;
                            already_logged = true;
                        }
                    } else {
                        size_t first = clean_str.find_first_not_of(" \t\r\n");
                        uint8_t elem_buf[8]{};
                        if (first != std::string::npos) {
                            size_t last = clean_str.find_last_not_of(" \t\r\n");
                            std::string trimmed = clean_str.substr(first, last - first + 1);
                            if (!parse_primitive_element_from_string(reg, resolved, trimmed, elem_buf)) {
                                ok = false;
                                return;
                            }
                        }
                        size_t elem_count = (fixed_len > 0) ? (fixed_len / prim_size) : 1;
                        if (elem_count == 0) { elem_count = 1; }
                        target_val.resize(elem_count * prim_size);
                        for (size_t k = 0; k < elem_count; ++k) {
                            static_cast<void>(std::memcpy(target_val.data() + k * prim_size, elem_buf, prim_size));
                        }
                    }
                } else if constexpr (std::is_same_v<TargetT, bool>) {
                    target_val = (str_val == "true" || str_val == "TRUE" || str_val == "1" || str_val == "yes");
                } else if constexpr (std::is_same_v<TargetT, int32_t>) {
                    if (resolved.kind == FieldKind::ENUM && reg) {
                        const TypeDescriptor* enum_td = reg->get_type(resolved.non_basic_type_name);
                        std::string short_input = str_val;
                        if (auto colon = short_input.rfind("::"); colon != std::string::npos) {
                            short_input = short_input.substr(colon + 2);
                        }
                        if (enum_td) {
                            for (const auto& e : enum_td->enumerators) {
                                if (e.name == str_val || e.name == short_input) {
                                    target_val = e.value;
                                    return;
                                }
                            }
                        }
                    }
                    {
                        const long long raw = std::stoll(str_val, nullptr, 0);
                        if (!fits_in<int32_t>(raw)) { ok = false; return; }
                        target_val = static_cast<int32_t>(raw);
                    }
                } else if constexpr (std::is_integral_v<TargetT> && std::is_signed_v<TargetT>) {
                    {
                        const long long raw = std::stoll(str_val, nullptr, 0);
                        if (!fits_in<TargetT>(raw)) { ok = false; return; }
                        target_val = static_cast<TargetT>(raw);
                    }
                } else if constexpr (std::is_integral_v<TargetT> && std::is_unsigned_v<TargetT>) {
                    {
                        unsigned long long raw = 0;
                        bool parsed = false;
                        if constexpr (std::is_same_v<TargetT, uint8_t>) {
                            if (resolved.kind == FieldKind::CHAR8 && str_val.size() == 1 &&
                                !::DSS::text::digit(str_val[0])) {
                                raw = static_cast<unsigned char>(str_val[0]);
                                parsed = true;
                            }
                        }
                        if (!parsed) {
                            if (has_leading_minus(str_val)) { ok = false; return; }
                            try {
                                raw = std::stoull(str_val, nullptr, 0);
                                parsed = true;
                            } catch (const std::invalid_argument&) {
                                parsed = false;
                            } catch (const std::out_of_range&) {
                                parsed = false;
                            }
                        }
                        if (!parsed || !fits_in<TargetT>(raw)) { ok = false; return; }
                        target_val = static_cast<TargetT>(raw);
                    }
                } else if constexpr (std::is_floating_point_v<TargetT>) {
                    target_val = static_cast<TargetT>(std::stod(str_val));
                } else if constexpr (std::is_same_v<TargetT, std::string>) {
                    if (resolved.string_max_length > 0 &&
                        str_val.size() > static_cast<size_t>(resolved.string_max_length)) {
                        std::cerr << "  [DSS ERROR] String length (" << str_val.size()
                                  << ") exceeds max length (" << resolved.string_max_length
                                  << ") for field '" << path_for_err << "'\n";
                        ok = false;
                        already_logged = true;
                        return;
                    }
                    target_val = str_val;
                } else {
                    ok = false;
                }
            } catch (...) {
                ok = false;
            }
        }, target_var);

        if (!ok && !already_logged) {
            std::cerr << "  [DSS ERROR] Failed to convert value '" << str_val << "' for field '" << path_for_err << "'\n";
        }
        return ok;
    }

    bool assign_string_to_existing_variant(FieldValue& target_var,
                                           const MemberDescriptor& resolved,
                                           const std::string& str_val,
                                           const std::string& path_for_err) const
    {
        return assign_string_to_variant_static(registry, target_var, resolved, str_val, path_for_err);
    }

    template <typename T>
    bool set(const std::string& path, T&& val) {
        if (!schema || !registry) {
            std::cerr << "  [DSS ERROR] Instance schema is not initialized.\n";
            return false;
        }

        using DecayedT = std::decay_t<T>;

        if constexpr (std::is_convertible_v<DecayedT, std::string_view>) {
            return set_from_string(path, std::string(std::string_view(val)));
        }

        ParsedPathSegment seg;
        if (!parse_path_segment(path, seg, true)) { return false; }

        const std::string& head = seg.field_name;
        const std::string& tail = seg.tail;

        if (schema->category == TypeDescriptor::Category::UNION &&
            head == "_d" && !seg.has_index() && tail.empty()) {
            if constexpr (std::is_arithmetic_v<DecayedT>) {
                if (!fits_in<int32_t>(val)) {
                    std::cerr << "  [DSS ERROR] Union discriminator out of int32 range for '" << path << "'\n";
                    return false;
                }
                union_discriminator_value = static_cast<int32_t>(val);
                fields_.back() = union_discriminator_value;
                return true;
            }
            return false;
        }

        if (seg.has_index()) {
            const std::string& arr_name = seg.field_name;
            auto* const slot_value = field_at(field_index(arr_name));
            if (slot_value == nullptr) {
                std::cerr << "  [DSS ERROR] Field '" << arr_name << "' not found in '" << schema->fq_name << "'\n";
                return false;
            }

            MemberDescriptor resolved;
            if (!get_field_info(arr_name, resolved)) { return false; }

            ResolvedIndexSlice slice;
            if (!resolve_nd_slice(resolved, seg.indices, path, slice, true)) { return false; }

            if (auto* byte_vec = std::get_if<std::vector<uint8_t>>(slot_value)) {
                if (!tail.empty()) {
                    std::cerr << "  [DSS ERROR] Primitive array '" << arr_name << "' cannot have sub-field '" << tail << "'\n";
                    return false;
                }

                size_t prim_size = primitive_byte_size(resolved.kind);
                if (prim_size == 0) { prim_size = 1; }
                if (!slice.fits_byte_storage(prim_size, byte_vec->max_size())) {
                    return false;
                }
                const size_t byte_off = slice.flat_elem_idx * prim_size;
                const size_t slice_bytes = slice.slice_elem_count * prim_size;

                if (slice.is_single_element) {
                    if (!slice.is_sequence_dim && byte_off + prim_size > byte_vec->size()) {
                        std::cerr << "  [DSS ERROR] Array index out of range in path: '" << path << "'\n";
                        return false;
                    }
                    if constexpr (std::is_arithmetic_v<DecayedT> || std::is_enum_v<DecayedT>) {
                        if (!value_fits_kind(resolved.kind, val)) {
                            log_range_error(path, resolved.kind);
                            return false;
                        }
                        if (slice.is_sequence_dim && byte_vec->size() < slice.required_seq_elems * prim_size) {
                            byte_vec->resize(slice.required_seq_elems * prim_size, 0);
                        }
                        encode_primitive_element(resolved.kind, byte_vec->data() + byte_off, val);
                        mark_field_active(arr_name);
                        return true;
                    } else {
                        std::cerr << "  [DSS ERROR] Cannot assign non-numeric value to array/sequence element '" << path << "'\n";
                        return false;
                    }
                }

                // Partial-dimension slice (e.g., row m[1] of short[2][3], cube[1], childObjectiveIDs[i], mats[i])
                if (!slice.is_sequence_dim && byte_off + slice_bytes > byte_vec->size()) {
                    std::cerr << "  [DSS ERROR] Array slice out of range in path: '" << path << "'\n";
                    return false;
                }
                const size_t prev_vec_size = byte_vec->size();
                if (slice.is_sequence_dim && byte_vec->size() < slice.required_seq_elems * prim_size) {
                    byte_vec->resize(slice.required_seq_elems * prim_size, 0);
                }
                uint8_t* slice_ptr = byte_vec->data() + byte_off;

                if constexpr (std::is_arithmetic_v<DecayedT> || std::is_enum_v<DecayedT>) {
                    if (!value_fits_kind(resolved.kind, val)) {
                        byte_vec->resize(prev_vec_size);
                        log_range_error(path, resolved.kind);
                        return false;
                    }
                    for (size_t k = 0; k < slice.slice_elem_count; ++k) {
                        encode_primitive_element(resolved.kind, slice_ptr + k * prim_size, val);
                    }
                    mark_field_active(arr_name);
                    return true;
                } else if constexpr (std::is_same_v<DecayedT, std::vector<uint8_t>>) {
                    if (prim_size > 1) {
                        byte_vec->resize(prev_vec_size);
                        std::cerr << "  [DSS ERROR] Ambiguous std::vector<uint8_t> for multi-byte field '" << path
                                  << "' (kind=" << to_string(resolved.kind)
                                  << "): use set_raw_bytes() for raw bytes or a typed container (e.g. std::vector<int32_t>)\n";
                        return false;
                    }
                    if (val.size() > slice_bytes) {
                        byte_vec->resize(prev_vec_size);
                        std::cerr << "  [DSS ERROR] Array input size (" << val.size()
                                  << " bytes) exceeds slice size (" << slice_bytes
                                  << " bytes) for field '" << path << "'\n";
                        return false;
                    }
                    static_cast<void>(std::memset(slice_ptr, 0, slice_bytes));
                    if (!val.empty()) { std::memcpy(slice_ptr, val.data(), val.size()); }
                    mark_field_active(arr_name);
                    return true;
                } else if constexpr (detail::is_arithmetic_container_v<DecayedT>) {
                    if (val.size() > slice.slice_elem_count) {
                        byte_vec->resize(prev_vec_size);
                        std::cerr << "  [DSS ERROR] Array input count (" << val.size()
                                  << ") exceeds slice element count (" << slice.slice_elem_count
                                  << ") for field '" << path << "'\n";
                        return false;
                    }
                    for (const auto& item : val) {
                        if (!value_fits_kind(resolved.kind, item)) {
                            byte_vec->resize(prev_vec_size);
                            log_range_error(path, resolved.kind);
                            return false;
                        }
                    }
                    static_cast<void>(std::memset(slice_ptr, 0, slice_bytes));
                    size_t k = 0;
                    for (const auto& item : val) {
                        encode_primitive_element(resolved.kind, slice_ptr + k * prim_size, item);
                        ++k;
                    }
                    mark_field_active(arr_name);
                    return true;
                } else if constexpr (std::is_array_v<std::remove_cv_t<std::remove_reference_t<T>>>) {
                    using RawArrayT = std::remove_cv_t<std::remove_reference_t<T>>;
                    using BaseElemT = std::remove_cv_t<std::remove_all_extents_t<RawArrayT>>;
                    if constexpr (std::is_arithmetic_v<BaseElemT>) {
                        constexpr size_t total_elems = sizeof(RawArrayT) / sizeof(BaseElemT);
                        if (total_elems > slice.slice_elem_count) {
                            byte_vec->resize(prev_vec_size);
                            std::cerr << "  [DSS ERROR] Array input count (" << total_elems
                                      << ") exceeds slice element count (" << slice.slice_elem_count
                                      << ") for field '" << path << "'\n";
                            return false;
                        }
                        if (!array_fits_kind(resolved.kind, val)) {
                            byte_vec->resize(prev_vec_size);
                            log_range_error(path, resolved.kind);
                            return false;
                        }
                        static_cast<void>(std::memset(slice_ptr, 0, slice_bytes));
                        encode_array(resolved.kind, val, slice_ptr, prim_size);
                        mark_field_active(arr_name);
                        return true;
                    }
                } else if constexpr (std::is_pointer_v<DecayedT> &&
                                     std::is_same_v<std::remove_cv_t<std::remove_pointer_t<DecayedT>>, uint8_t>) {
                    if (!val || prim_size > 1) {
                        byte_vec->resize(prev_vec_size);
                        return false;
                    }
                    static_cast<void>(std::memcpy(slice_ptr, val, slice_bytes));
                    mark_field_active(arr_name);
                    return true;
                }
                byte_vec->resize(prev_vec_size);
                std::cerr << "  [DSS ERROR] Unsupported value type for array/sequence slice '" << path << "'\n";
                return false;
            }

            if (auto* seq_vec = std::get_if<std::vector<std::shared_ptr<CDynamicInstance>>>(slot_value)) {
                if (!slice.is_single_element) {
                    std::cerr << "  [DSS ERROR] Full index required to access struct array/sequence element: '" << path << "'\n";
                    return false;
                }
                if (tail.empty()) {
                    std::cerr << "  [DSS ERROR] Sub-field path required for struct array/sequence element: '" << path << "'\n";
                    return false;
                }
                if (!slice.is_sequence_dim) {
                    if (slice.flat_elem_idx >= seq_vec->size() || !(*seq_vec)[slice.flat_elem_idx]) {
                        std::cerr << "  [DSS ERROR] Struct array index out of range in path: '" << path << "'\n";
                        return false;
                    }
                } else {
                    while (seq_vec->size() < slice.required_seq_elems) {
                        auto elem = CDynamicInstance::create(*registry, resolved.non_basic_type_name);
                        if (!elem) { return false; }
                        seq_vec->push_back(std::move(elem));
                    }
                }
                bool ok = (*seq_vec)[slice.flat_elem_idx]->impl_->set(tail, std::forward<T>(val));
                if (ok) { mark_field_active(arr_name); }
                return ok;
            }

            std::cerr << "  [DSS ERROR] Field '" << arr_name << "' is not indexable.\n";
            return false;
        }

        if (!tail.empty()) {
            auto* const slot_value = field_at(field_index(head));
            if (slot_value == nullptr) {
                std::cerr << "  [DSS ERROR] Field '" << head << "' not found in '" << schema->fq_name << "' (path: " << path << ")\n";
                return false;
            }
            if (auto* nested = std::get_if<std::shared_ptr<CDynamicInstance>>(slot_value)) {
                if (*nested) {
                    bool ok = (*nested)->impl_->set(tail, std::forward<T>(val));
                    if (ok) { mark_field_active(head); }
                    return ok;
                }
            }
            std::cerr << "  [DSS ERROR] Field '" << head << "' is not a struct/union (path: " << path << ")\n";
            return false;
        }

        auto* const slot_value = field_at(field_index(head));
        if (slot_value == nullptr) {
            std::cerr << "  [DSS ERROR] Field '" << head << "' not found in '" << schema->fq_name << "'\n";
            return false;
        }

        if constexpr (std::is_arithmetic_v<DecayedT> || std::is_enum_v<DecayedT>) {
            bool arith_ok = true;
            std::visit([&](auto& target_val) {
                using TargetT = std::decay_t<decltype(target_val)>;
                if constexpr (std::is_arithmetic_v<TargetT>) {
                    bool fits = fits_in<TargetT>(val);
                    if constexpr (std::is_same_v<TargetT, uint8_t>) {
                        MemberDescriptor kind_probe;
                        if (get_field_info(head, kind_probe) && kind_probe.kind == FieldKind::CHAR8) {
                            fits = value_fits_kind(FieldKind::CHAR8, val);   // same rule as char arrays
                        }
                    }
                    if (!fits) {
                        std::cerr << "  [DSS ERROR] Value out of range for field '" << path << "'\n";
                        arith_ok = false;
                        return;
                    }
                    target_val = encode_number<TargetT>(val);
                } else if constexpr (std::is_same_v<TargetT, std::vector<uint8_t>>) {
                    MemberDescriptor resolved;
                    if (!get_field_info(head, resolved)) { arith_ok = false; return; }
                    if (!value_fits_kind(resolved.kind, val)) {
                        log_range_error(path, resolved.kind);
                        arith_ok = false;
                        return;
                    }
                    size_t prim_size = primitive_byte_size(resolved.kind);
                    if (prim_size == 0) { prim_size = 1; }
                    size_t elem_count = target_val.size() / prim_size;
                    for (size_t k = 0; k < elem_count; ++k) {
                        encode_primitive_element(resolved.kind, target_val.data() + k * prim_size, val);
                    }
                } else if constexpr (std::is_same_v<TargetT, std::string>) {
                    if constexpr (std::is_arithmetic_v<DecayedT>) {
                        std::string s = std::to_string(val);
                        MemberDescriptor resolved;
                        if (!get_field_info(head, resolved)) { arith_ok = false; return; }
                        if (resolved.string_max_length > 0 &&
                            s.size() > static_cast<size_t>(resolved.string_max_length)) {
                            std::cerr << "  [DSS ERROR] String length (" << s.size()
                                      << ") exceeds max length (" << resolved.string_max_length
                                      << ") for field '" << path << "'\n";
                            arith_ok = false;
                            return;
                        }
                        target_val = std::move(s);
                    }
                }
            }, *slot_value);
            if (arith_ok) { mark_field_active(head); }
            return arith_ok;
        } else if constexpr (std::is_same_v<DecayedT, std::vector<uint8_t>>) {
            // std::vector<uint8_t> is accepted in set() only for 1-byte primitive arrays/sequences
            // (octet/byte/char8/bool/NumericGUID). For multi-byte types, call set_raw_bytes() or pass a typed vector.
            if (auto* target_vec = std::get_if<std::vector<uint8_t>>(slot_value)) {
                MemberDescriptor resolved;
                if (!get_field_info(head, resolved)) { return false; }
                if (primitive_byte_size(resolved.kind) > 1) {
                    std::cerr << "  [DSS ERROR] Ambiguous std::vector<uint8_t> for multi-byte field '" << path
                              << "' (kind=" << to_string(resolved.kind)
                              << "): use set_raw_bytes() for raw bytes or a typed container (e.g. std::vector<int32_t>)\n";
                    return false;
                }
                std::vector<uint8_t> copy_bytes(val.begin(), val.end());
                if (!validate_and_apply_byte_buffer(*target_vec, resolved, std::move(copy_bytes), path)) {
                    return false;
                }
                mark_field_active(head);
                return true;
            }
            return false;
        } else if constexpr (detail::is_arithmetic_container_v<DecayedT>) {
            if (auto* target_vec = std::get_if<std::vector<uint8_t>>(slot_value)) {
                MemberDescriptor resolved;
                if (!get_field_info(head, resolved)) { return false; }
                size_t prim_size = primitive_byte_size(resolved.kind);
                if (prim_size == 0) { prim_size = 1; }
                for (const auto& elem : val) {
                    if (!value_fits_kind(resolved.kind, elem)) {
                        log_range_error(path, resolved.kind);
                        return false;
                    }
                }
                if (val.size() > (target_vec->max_size() / prim_size)) { return false; }
                std::vector<uint8_t> new_bytes(val.size() * prim_size);
                size_t idx_k = 0;
                for (const auto& elem : val) {
                    encode_primitive_element(resolved.kind, new_bytes.data() + idx_k * prim_size, elem);
                    ++idx_k;
                }
                if (!validate_and_apply_byte_buffer(*target_vec, resolved, std::move(new_bytes), path)) {
                    return false;
                }
                mark_field_active(head);
                return true;
            }
            return false;
        } else if constexpr (std::is_array_v<std::remove_cv_t<std::remove_reference_t<T>>>) {
            using RawArrayT = std::remove_cv_t<std::remove_reference_t<T>>;
            using BaseElemT = std::remove_cv_t<std::remove_all_extents_t<RawArrayT>>;
            constexpr size_t N = sizeof(RawArrayT) / sizeof(BaseElemT);

            if constexpr (std::is_arithmetic_v<BaseElemT>) {
                if (auto* target_vec = std::get_if<std::vector<uint8_t>>(slot_value)) {
                    MemberDescriptor resolved;
                    if (!get_field_info(head, resolved)) { return false; }
                    size_t prim_size = primitive_byte_size(resolved.kind);
                    if (prim_size == 0) { prim_size = 1; }
                    if ((N > (target_vec->max_size() / prim_size)) ||
                        !array_fits_kind(resolved.kind, val)) {
                        log_range_error(path, resolved.kind);
                        return false;
                    }
                    std::vector<uint8_t> new_bytes(N * prim_size);
                    encode_array(resolved.kind, val, new_bytes.data(), prim_size);
                    if (!validate_and_apply_byte_buffer(*target_vec, resolved, std::move(new_bytes), path)) {
                        return false;
                    }
                    mark_field_active(head);
                    return true;
                }
            }
            return false;
        } else if constexpr (std::is_pointer_v<DecayedT> &&
                             std::is_same_v<std::remove_cv_t<std::remove_pointer_t<DecayedT>>, uint8_t>) {
            if (!val) { return false; }
            if (auto* target_vec = std::get_if<std::vector<uint8_t>>(slot_value)) {
                MemberDescriptor resolved;
                if (!get_field_info(head, resolved)) { return false; }
                size_t fixed_len = (!resolved.is_sequence() && !target_vec->empty()) ? target_vec->size() : 0;
                if (fixed_len == 0 && !resolved.is_sequence() && resolved.is_array()) {
                    fixed_len = resolved.total_array_elements();
                }
                if (fixed_len > 0) {
                    target_vec->resize(fixed_len);
                    static_cast<void>(std::memcpy(target_vec->data(), val, fixed_len));
                    mark_field_active(head);
                    return true;
                }
            }
            return false;
        } else if constexpr (std::is_same_v<DecayedT, std::shared_ptr<CDynamicInstance>>) {
            if (auto* target_struct = std::get_if<std::shared_ptr<CDynamicInstance>>(slot_value)) {
                *target_struct = val;
                mark_field_active(head);
                return true;
            }
            return false;
        } else if constexpr (std::is_same_v<DecayedT, std::vector<std::shared_ptr<CDynamicInstance>>>) {
            if (auto* target_seq = std::get_if<std::vector<std::shared_ptr<CDynamicInstance>>>(slot_value)) {
                MemberDescriptor resolved;
                if (!get_field_info(head, resolved)) { return false; }
                if (resolved.sequence_max_length > 0 &&
                    val.size() > static_cast<size_t>(resolved.sequence_max_length)) {
                    std::cerr << "  [DSS ERROR] Sequence length (" << val.size()
                              << ") exceeds max length (" << resolved.sequence_max_length
                              << ") for field '" << path << "'\n";
                    return false;
                }
                *target_seq = val;
                mark_field_active(head);
                return true;
            }
            return false;
        } else {
            std::ostringstream oss;
            oss << val;
            return set_from_string(path, oss.str());
        }
    }

    template <typename ElemT, typename = std::enable_if_t<std::is_arithmetic_v<ElemT>>>
    bool set(const std::string& path, std::initializer_list<ElemT> list) {
        // Preserve full element type so multi-byte arrays/sequences (e.g. sequence<long>, double[3])
        // encode each element at its native FieldKind width instead of truncating to uint8_t
        if constexpr (std::is_same_v<ElemT, uint8_t>) {
            std::vector<int> promoted(list.begin(), list.end());
            return set(path, promoted);
        } else {
            std::vector<ElemT> vec(list.begin(), list.end());
            return set(path, vec);
        }
    }

    size_t get_element_count(const std::string& path) const {
        if (!schema || !registry) { return 0; }

        ParsedPathSegment seg;
        if (!parse_path_segment(path, seg, false)) { return 0; }

        auto* const slot_value = field_at(field_index(seg.field_name));
        if (slot_value == nullptr) { return 0; }

        MemberDescriptor resolved;
        if (!get_field_info(seg.field_name, resolved)) { return 0; }

        if (!seg.tail.empty()) {
            if (seg.has_index()) {
                ResolvedIndexSlice slice;
                if (!resolve_nd_slice(resolved, seg.indices, path, slice, false) || !slice.is_single_element) {
                    return 0;
                }
                if (auto* seq_vec = std::get_if<std::vector<std::shared_ptr<CDynamicInstance>>>(slot_value)) {
                    if (slice.flat_elem_idx < seq_vec->size() && (*seq_vec)[slice.flat_elem_idx]) {
                        return (*seq_vec)[slice.flat_elem_idx]->get_element_count(seg.tail);
                    }
                }
                return 0;
            }
            if (auto* nested = std::get_if<std::shared_ptr<CDynamicInstance>>(slot_value)) {
                return (*nested) ? (*nested)->get_element_count(seg.tail) : 0;
            }
            return 0;
        }

        if (seg.has_index()) {
            ResolvedIndexSlice slice;
            if (!resolve_nd_slice(resolved, seg.indices, path, slice, false)) { return 0; }
            if (auto* byte_vec = std::get_if<std::vector<uint8_t>>(slot_value)) {
                size_t prim_size = primitive_byte_size(resolved.kind);
                if (prim_size == 0) { prim_size = 1; }
                if ((slice.flat_elem_idx + slice.slice_elem_count) * prim_size > byte_vec->size()) { return 0; }
                return slice.outer_dim_size;
            }
            if (auto* seq_vec = std::get_if<std::vector<std::shared_ptr<CDynamicInstance>>>(slot_value)) {
                if (slice.flat_elem_idx + slice.slice_elem_count > seq_vec->size()) { return 0; }
                return slice.outer_dim_size;
            }
            return 0;
        }

        if (resolved.is_sequence()) {
            size_t sub_count = resolved.is_array() ? resolved.total_array_elements() : 1;
            if (sub_count == 0) { sub_count = 1; }
            if (auto* seq_vec = std::get_if<std::vector<std::shared_ptr<CDynamicInstance>>>(slot_value)) {
                return seq_vec->size() / sub_count;
            }
            if (auto* byte_vec = std::get_if<std::vector<uint8_t>>(slot_value)) {
                size_t prim_size = primitive_byte_size(resolved.kind);
                if (prim_size == 0) { prim_size = 1; }
                size_t elem_size = sub_count * prim_size;
                return (elem_size > 0) ? (byte_vec->size() / elem_size) : byte_vec->size();
            }
            return 0;
        }
        if (resolved.is_array()) {
            return static_cast<size_t>(resolved.array_dimensions.front());
        }
        return 1;
    }

    void clear_sequence(const std::string& path) {
        resize_sequence(path, 0);
    }

    bool resize_sequence(const std::string& path, size_t count) {
        if (!schema || !registry) { return false; }

        ParsedPathSegment seg;
        if (!parse_path_segment(path, seg, true)) { return false; }

        if (!seg.tail.empty()) {
            auto* const slot_value = field_at(field_index(seg.field_name));
            if (slot_value == nullptr) { return false; }
            if (seg.has_index()) {
                MemberDescriptor resolved;
                if (!get_field_info(seg.field_name, resolved)) { return false; }
                ResolvedIndexSlice slice;
                if (!resolve_nd_slice(resolved, seg.indices, path, slice, true) || !slice.is_single_element) {
                    return false;
                }
                if (auto* seq_vec = std::get_if<std::vector<std::shared_ptr<CDynamicInstance>>>(slot_value)) {
                    if (!slice.is_sequence_dim) {
                        if (slice.flat_elem_idx >= seq_vec->size() || !(*seq_vec)[slice.flat_elem_idx]) { return false; }
                    } else {
                        if (count == 0 && slice.flat_elem_idx >= seq_vec->size()) { return false; }
                        while (seq_vec->size() < slice.required_seq_elems) {
                            auto elem = CDynamicInstance::create(*registry, resolved.non_basic_type_name);
                            if (!elem) { return false; }
                            seq_vec->push_back(std::move(elem));
                        }
                    }
                    if (!(*seq_vec)[slice.flat_elem_idx]) { return false; }
                    bool ok = (*seq_vec)[slice.flat_elem_idx]->resize_sequence(seg.tail, count);
                    if (ok) { mark_field_active(seg.field_name); }
                    return ok;
                }
                return false;
            }
            if (auto* nested = std::get_if<std::shared_ptr<CDynamicInstance>>(slot_value)) {
                if (*nested) {
                    bool ok = (*nested)->resize_sequence(seg.tail, count);
                    if (ok) { mark_field_active(seg.field_name); }
                    return ok;
                }
            }
            return false;
        }

        if (seg.has_index()) {
            std::cerr << "  [DSS ERROR] Cannot resize indexed element: '" << path << "'\n";
            return false;
        }

        auto* const slot_value = field_at(field_index(seg.field_name));
        if (slot_value == nullptr) { return false; }
        MemberDescriptor resolved;
        if (!get_field_info(seg.field_name, resolved) || !resolved.is_sequence()) { return false; }
        if (resolved.sequence_max_length > 0 && count > static_cast<size_t>(resolved.sequence_max_length)) {
            std::cerr << "  [DSS ERROR] resize_sequence count (" << count << ") exceeds max ("
                      << resolved.sequence_max_length << ") for '" << path << "'\n";
            return false;
        }

        size_t sub_count = resolved.is_array() ? resolved.total_array_elements() : 1;
        if (sub_count == 0) { sub_count = 1; }

        if (auto* seq_vec = std::get_if<std::vector<std::shared_ptr<CDynamicInstance>>>(slot_value)) {
            size_t total_structs = count * sub_count;
            if (total_structs < seq_vec->size()) {
                seq_vec->resize(total_structs);
            } else {
                while (seq_vec->size() < total_structs) {
                    auto elem = CDynamicInstance::create(*registry, resolved.non_basic_type_name);
                    if (!elem) { return false; }
                    seq_vec->push_back(std::move(elem));
                }
            }
            mark_field_active(seg.field_name);
            return true;
        }

        if (auto* byte_vec = std::get_if<std::vector<uint8_t>>(slot_value)) {
            size_t prim_size = primitive_byte_size(resolved.kind);
            if (prim_size == 0) { prim_size = 1; }
            byte_vec->resize(count * sub_count * prim_size, 0);
            mark_field_active(seg.field_name);
            return true;
        }
        return false;
    }

    bool copy_from_proxy(const std::string& dst_path, const CDynamicInstance& src_inst, const std::string& src_path) {
        const FieldValue* fv = nullptr;
        int byte_idx = -1;
        int slice_len = -1;
        if (!src_inst.try_get_raw_value(src_path, fv, &byte_idx, &slice_len) || !fv) { return false; }
        if (byte_idx >= 0 && slice_len > 0) {
            if (auto* b = std::get_if<std::vector<uint8_t>>(fv)) {
                MemberDescriptor src_res;
                size_t prim_size = src_inst.get_field_info(src_path, src_res)
                                       ? primitive_byte_size(src_res.kind)
                                       : 1;
                if (prim_size == 0) { prim_size = 1; }
                if (!src_res.is_array() &&
                    static_cast<size_t>(slice_len) == prim_size &&
                    static_cast<size_t>(byte_idx) + prim_size <= b->size()) {
                    const uint8_t* ptr = b->data() + byte_idx;
                    switch (src_res.kind) {
                        case FieldKind::BOOLEAN: return set(dst_path, decode_primitive_element<bool>(src_res.kind, ptr));
                        case FieldKind::BYTE:
                        case FieldKind::CHAR8:   return set(dst_path, decode_primitive_element<uint8_t>(src_res.kind, ptr));
                        case FieldKind::INT16:   return set(dst_path, decode_primitive_element<int16_t>(src_res.kind, ptr));
                        case FieldKind::UINT16:  return set(dst_path, decode_primitive_element<uint16_t>(src_res.kind, ptr));
                        case FieldKind::INT32:
                        case FieldKind::ENUM:    return set(dst_path, decode_primitive_element<int32_t>(src_res.kind, ptr));
                        case FieldKind::UINT32:  return set(dst_path, decode_primitive_element<uint32_t>(src_res.kind, ptr));
                        case FieldKind::INT64:   return set(dst_path, decode_primitive_element<int64_t>(src_res.kind, ptr));
                        case FieldKind::UINT64:  return set(dst_path, decode_primitive_element<uint64_t>(src_res.kind, ptr));
                        case FieldKind::FLOAT32: return set(dst_path, decode_primitive_element<float>(src_res.kind, ptr));
                        case FieldKind::FLOAT64: return set(dst_path, decode_primitive_element<double>(src_res.kind, ptr));
                        default:                 return set(dst_path, (*b)[static_cast<size_t>(byte_idx)]);
                    }
                }
            }
        }
        if (std::holds_alternative<std::vector<uint8_t>>(*fv)) {
            return set_raw_bytes(dst_path, src_inst.get_as_bytes(src_path));
        }
        return set_from_string(dst_path, src_inst.get_as_string(src_path));
    }

    bool try_get_raw_value(const std::string& path,
                           const FieldValue*& out_fv,
                           int* out_byte_index = nullptr,
                           int* out_slice_len = nullptr) const
    {
        if (out_byte_index) { *out_byte_index = -1; }
        if (out_slice_len) { *out_slice_len = -1; }
        if (!schema || !registry) { return false; }

        ParsedPathSegment seg;
        if (!parse_path_segment(path, seg, true)) { return false; }

        if (seg.has_index()) {
            const std::string& arr_name = seg.field_name;
            auto* const slot_value = field_at(field_index(arr_name));
            if (slot_value == nullptr) {
                std::cerr << "  [DSS ERROR] Field '" << arr_name << "' not found in '" << schema->fq_name << "'\n";
                return false;
            }

            MemberDescriptor resolved;
            if (!get_field_info(arr_name, resolved)) { return false; }

            ResolvedIndexSlice slice;
            if (!resolve_nd_slice(resolved, seg.indices, path, slice, true)) { return false; }

            if (auto* byte_vec = std::get_if<std::vector<uint8_t>>(slot_value)) {
                if (!seg.tail.empty()) {
                    std::cerr << "  [DSS ERROR] Array/sequence '" << arr_name << "' cannot have sub-field '" << seg.tail << "'\n";
                    return false;
                }
                size_t prim_size = primitive_byte_size(resolved.kind);
                if (prim_size == 0) { prim_size = 1; }
                if (!slice.fits_byte_storage(prim_size, byte_vec->max_size())) {
                    return false;
                }
                const size_t byte_off = slice.flat_elem_idx * prim_size;
                const size_t slice_bytes = slice.slice_elem_count * prim_size;
                if (byte_off + slice_bytes > byte_vec->size()) {
                    std::cerr << "  [DSS ERROR] Array/sequence index out of range: '" << path << "'\n";
                    return false;
                }
                constexpr auto max_index = static_cast<size_t>(std::numeric_limits<int>::max());
                if (((out_byte_index != nullptr) && (byte_off > max_index)) ||
                    ((out_slice_len != nullptr) && (slice_bytes > max_index))) {
                    return false;
                }
                out_fv = slot_value;
                if (out_byte_index != nullptr) {
                    *out_byte_index = static_cast<int>(byte_off);
                }
                if (out_slice_len != nullptr) {
                    *out_slice_len = static_cast<int>(slice_bytes);
                }
                return true;
            }

            if (auto* seq_vec = std::get_if<std::vector<std::shared_ptr<CDynamicInstance>>>(slot_value)) {
                if (!slice.is_single_element) {
                    std::cerr << "  [DSS ERROR] Full index required to access struct array/sequence element: '" << path << "'\n";
                    return false;
                }
                if (slice.flat_elem_idx >= seq_vec->size() || !(*seq_vec)[slice.flat_elem_idx]) {
                    std::cerr << "  [DSS ERROR] Struct array/sequence index out of range: '" << path
                              << "' (size=" << seq_vec->size() << ")\n";
                    return false;
                }
                if (seg.tail.empty()) {
                    return false;
                }
                return (*seq_vec)[slice.flat_elem_idx]->try_get_raw_value(seg.tail, out_fv, out_byte_index, out_slice_len);
            }
            return false;
        }

        if (!seg.tail.empty()) {
            auto* const slot_value = field_at(field_index(seg.field_name));
            if (slot_value == nullptr) {
                std::cerr << "  [DSS ERROR] Field '" << seg.field_name << "' not found in '" << schema->fq_name << "'\n";
                return false;
            }
            if (auto* nested = std::get_if<std::shared_ptr<CDynamicInstance>>(slot_value)) {
                if (*nested) { return (*nested)->try_get_raw_value(seg.tail, out_fv, out_byte_index, out_slice_len); }
            }
            std::cerr << "  [DSS ERROR] Field '" << seg.field_name << "' is not a struct/union.\n";
            return false;
        }

        auto* const slot_value = field_at(field_index(seg.field_name));
        if (slot_value == nullptr) {
            std::cerr << "  [DSS ERROR] Field '" << seg.field_name << "' not found in '" << schema->fq_name << "'\n";
            return false;
        }
        out_fv = slot_value;
        return true;
    }

    template <typename T>
    T get_as(const std::string& path) const {
        if (schema && schema->category == TypeDescriptor::Category::UNION && path == "_d") {
            return static_cast<T>(union_discriminator_value);
        }
        const FieldValue* fv = nullptr;
        int byte_idx = -1;
        if (!try_get_raw_value(path, fv, &byte_idx) || !fv) { return T{}; }

        T result{};
        std::visit([&](const auto& arg) {
            using ArgT = std::decay_t<decltype(arg)>;
            if constexpr (std::is_arithmetic_v<ArgT>) {
                result = decode_number<T>(arg);
            } else if constexpr (std::is_same_v<ArgT, std::string>) {
                try {
                    if constexpr (std::is_floating_point_v<T>) { result = static_cast<T>(std::stod(arg)); }
                    else { result = static_cast<T>(std::stoll(arg, nullptr, 0)); }
                } catch (...) {}
            } else if constexpr (std::is_same_v<ArgT, std::vector<uint8_t>>) {
                MemberDescriptor resolved;
                bool has_info = get_field_info(path, resolved);
                size_t prim_size = has_info ? primitive_byte_size(resolved.kind) : 1;
                if (prim_size == 0) { prim_size = 1; }
                size_t off = (byte_idx >= 0) ? static_cast<size_t>(byte_idx) : 0;
                if (off + prim_size <= arg.size()) {
                    result = has_info
                                 ? decode_primitive_element<T>(resolved.kind, arg.data() + off)
                                 : static_cast<T>(arg[off]);
                } else {
                    result = T(0);
                }
            }
        }, *fv);
        return result;
    }

    std::string get_as_string(const std::string& path) const {
        if (schema && schema->category == TypeDescriptor::Category::UNION && path == "_d") {
            return std::to_string(union_discriminator_value);
        }
        const FieldValue* fv = nullptr;
        int byte_idx = -1;
        int slice_len = -1;
        if (!try_get_raw_value(path, fv, &byte_idx, &slice_len) || !fv) { return ""; }
        if (byte_idx >= 0) {
            if (auto* b = std::get_if<std::vector<uint8_t>>(fv)) {
                MemberDescriptor resolved;
                bool has_info = get_field_info(path, resolved);
                size_t prim_size = has_info ? primitive_byte_size(resolved.kind) : 1;
                if (prim_size == 0) { prim_size = 1; }

                if (!resolved.is_array() &&
                    slice_len > 0 && static_cast<size_t>(slice_len) == prim_size &&
                    static_cast<size_t>(byte_idx) + prim_size <= b->size()) {
                    if (prim_size == 1 &&
                        (resolved.kind == FieldKind::BYTE || resolved.kind == FieldKind::CHAR8 || !has_info)) {
                        std::ostringstream ss;
                        ss << "0x" << std::hex << std::uppercase << std::setw(2)
                           << std::setfill('0') << static_cast<int>((*b)[static_cast<size_t>(byte_idx)]);
                        return ss.str();
                    }
                    FieldValue elem_fv = decode_primitive_element_to_variant(resolved.kind, b->data() + byte_idx);
                    return format_scalar_value(elem_fv, resolved);
                }
                if (slice_len > 0 && (static_cast<size_t>(byte_idx) + static_cast<size_t>(slice_len)) <= b->size()) {
                    if (has_info && resolved.kind == FieldKind::CHAR8) {
                        return read_char_array(*b, static_cast<size_t>(byte_idx),
                                               static_cast<size_t>(slice_len));
                    }
                    std::vector<uint8_t> slice(b->begin() + byte_idx, b->begin() + byte_idx + slice_len);
                    FieldValue slice_fv = std::move(slice);
                    return format_scalar_value(slice_fv, resolved);
                }
            }
        }
        MemberDescriptor resolved;
        if (!get_field_info(path, resolved)) { return {}; }
        if (auto* s = std::get_if<std::string>(fv)) { return *s; }
        if (resolved.kind == FieldKind::CHAR8) {
            if (auto* b = std::get_if<std::vector<uint8_t>>(fv)) {
                return read_char_array(*b, 0U, b->size());
            }
        }
        return format_scalar_value(*fv, resolved);
    }

    std::vector<uint8_t> get_as_bytes(const std::string& path) const {
        const FieldValue* fv = nullptr;
        int byte_idx = -1;
        int slice_len = -1;
        if (!try_get_raw_value(path, fv, &byte_idx, &slice_len) || !fv) { return {}; }
        if (auto* b = std::get_if<std::vector<uint8_t>>(fv)) {
            if (byte_idx >= 0 && slice_len > 0 &&
                (static_cast<size_t>(byte_idx) + static_cast<size_t>(slice_len)) <= b->size()) {
                return std::vector<uint8_t>(b->begin() + byte_idx, b->begin() + byte_idx + slice_len);
            }
            return *b;
        }
        return {};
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

    std::vector<std::string> get_field_names(bool recursive = true, const std::string& prefix = "") const {
        std::vector<std::string> names;
        if (!schema || !registry) { return names; }

        for (const auto& raw_mem : schema->members) {
            std::string full_name = prefix.empty() ? raw_mem.name : (prefix + "." + raw_mem.name);
            MemberDescriptor resolved = registry->resolve_typedef(raw_mem);

            if (recursive && (resolved.kind == FieldKind::STRUCT || resolved.kind == FieldKind::UNION) && !resolved.is_sequence()) {
                auto* const slot_value = field_at(field_index(raw_mem.name));
                if (slot_value != nullptr) {
                    if (auto* nested_ptr = std::get_if<std::shared_ptr<CDynamicInstance>>(slot_value)) {
                        if (*nested_ptr) {
                            auto sub_names = (*nested_ptr)->get_field_names(true, full_name);
                            names.insert(names.end(), sub_names.begin(), sub_names.end());
                            continue;
                        }
                    }
                }
            }
            names.push_back(full_name);
        }
        return names;
    }

    void print_field_names(std::ostream& os = std::cout, bool recursive = true) const {
        if (!schema || !registry) { return; }
        os << "  +=====================================================================\n";
        os << "  | [Schema Field List] Type: " << schema->fq_name << "\n";
        os << "  +---------------------------------------------------------------------\n";
        print_field_names_impl(os, recursive, "", false, false);
        os << "  +=====================================================================\n";
    }

    void print_all_values(std::ostream& os = std::cout) const {
        if (!schema || !registry) { return; }
        os << "  +=====================================================================\n";
        os << "  | [Instance Dump] Type: " << schema->fq_name << " | Total CDR Size: " << calculate_cdr_size() << " bytes\n";
        os << "  +---------------------------------------------------------------------\n";
        print_all_values_impl(os, "", false, false);
        os << "  +=====================================================================\n";
    }

    // Creation fixes the variant alternative of each scalar slot. Read and
    // write the held scalar, never the variant object or its padding.
    template<class Slot>
    static auto word_address(Slot& field)
        -> std::conditional_t<std::is_const_v<Slot>, const void*, void*> {
        if (auto* value = std::get_if<int32_t>(&field)) { return value; }
        if (auto* value = std::get_if<uint32_t>(&field)) { return value; }
        return &std::get<float>(field);
    }

    void extract_key_into(std::vector<uint8_t>& out) const {
        out.clear();
        // All writes to a keyless topic share a single empty key.
        if (!schema || !registry || schema->key_member_indices.empty()) { return; }
        if (words_ != 0U) {
            const auto& keys = schema->key_member_indices;
            out.resize(keys.size() * sizeof(uint32_t));
            std::size_t offset{0U};
            for (const auto slot : keys) {
                if (slot >= words_) { break; } // A sequence in the key needs its count.
                static_cast<void>(std::memcpy(&out.at(offset), word_address(fields_.at(slot)), sizeof(uint32_t)));
                offset += sizeof(uint32_t);
            }
            if (offset == out.size()) { return; }
            out.clear();
        }
        out.reserve(64);
        for (size_t idx : schema->key_member_indices) {
            const MemberDescriptor& resolved = get_resolved_member(idx);
            const FieldValue* fv = field_at(idx);
            if (fv) {
                serialize_cdr_field(*fv, resolved, out, 0);
            }
        }
    }

    std::vector<uint8_t> extract_cond_slot_bytes(size_t cond_slot) const {
        std::vector<uint8_t> out;
        if (!schema || !registry || cond_slot >= schema->cond_member_indices.size()) { return out; }
        const auto member_idx = schema->cond_member_indices[cond_slot];
        if (member_idx < words_) {
            out.resize(sizeof(uint32_t));
            static_cast<void>(std::memcpy(out.data(), word_address(fields_.at(member_idx)), sizeof(uint32_t)));
            return out;
        }
        out.reserve(32);
        const auto& raw = schema->members.at(member_idx);
        if (raw.is_optional && !is_optional_present(raw.name)) { return {}; }
        const MemberDescriptor& resolved = get_resolved_member(member_idx);
        const FieldValue* fv = field_at(member_idx);
        if (fv) {
            serialize_cdr_field(*fv, resolved, out, 0);
        }
        return out;
    }

    std::vector<uint8_t> to_cdr_buffer(CdrProfile profile = CdrProfile::DssLegacy) const {
        std::vector<uint8_t> out;
        static_cast<void>(to_cdr_buffer(out, profile));
        return out;
    }

    std::vector<uint8_t> to_cdr_buffer(size_t& out_byte_size) const {
        auto out = to_cdr_buffer();
        out_byte_size = out.size();
        return out;
    }

    size_t to_cdr_buffer(std::vector<uint8_t>& out_buf, CdrProfile profile = CdrProfile::DssLegacy) const {
        out_buf.clear();
        const auto count = calculate_cdr_size(profile);
        if (count == 0U) { return 0U; }
        out_buf.reserve(count);
        CdrStream::write_header(out_buf);
        if (words_ != 0U) {
            auto offset = CdrStream::ENCAPSULATION_HEADER_SIZE;
            // Include any trailing sequence count in the fixed prefix. Append
            // the payload separately so resize does not zero-fill it first.
            out_buf.resize(offset + (fields_.size() * sizeof(uint32_t)));
            for (std::size_t i{0U}; i < words_; ++i) {
                static_cast<void>(std::memcpy(&out_buf.at(offset), word_address(fields_.at(i)), sizeof(uint32_t)));
                offset += sizeof(uint32_t);
            }
            if (words_ != fields_.size()) {
                const auto& bytes = std::get<std::vector<uint8_t>>(fields_.back());
                const auto length = cdr_count(bytes.size());
                static_cast<void>(std::memcpy(&out_buf.at(offset), &length, sizeof(length)));
                out_buf.insert(out_buf.end(), bytes.begin(), bytes.end());
            }
            return out_buf.size();
        }
        serialize_struct_body(out_buf, CdrStream::ENCAPSULATION_HEADER_SIZE, profile == CdrProfile::Xcdr1Final);
        return out_buf.size();
    }

    size_t calculate_cdr_size(CdrProfile profile = CdrProfile::DssLegacy) const {
        if (!schema || !registry || ((profile != CdrProfile::DssLegacy) &&
                                      (profile != CdrProfile::Xcdr1Final))) { return 0U; }
        size_t offset{CdrStream::ENCAPSULATION_HEADER_SIZE};
        if (words_ != 0U) {
            offset += fields_.size() * sizeof(uint32_t); // Includes any sequence count.
            if (words_ != fields_.size()) {
                offset += std::get<std::vector<uint8_t>>(fields_.back()).size();
            }
            return offset;
        }
        calculate_struct_cdr_size(offset, CdrStream::ENCAPSULATION_HEADER_SIZE, profile == CdrProfile::Xcdr1Final);
        return offset;
    }

    bool detach_children(const std::size_t depth) {
        if (depth > 32U) { return false; }
        using Child = std::shared_ptr<CDynamicInstance>;
        const auto detach = [depth](Child& item) {
            if (!item || !item->impl_) { return false; }
            if (item.use_count() > 1L) {
                item = std::make_shared<CDynamicInstance>(*item);
            }
            return item->impl_->detach_children(depth + 1U);
        };
        for (auto& field : fields_) {
            if (auto* one = std::get_if<Child>(&field)) {
                if (!detach(*one)) { return false; }
            } else if (auto* many = std::get_if<std::vector<Child>>(&field)) {
                for (auto& child : *many) {
                    if (!detach(child)) { return false; }
                }
            } else {
                // Scalars and byte containers are already independently owned.
            }
        }
        return true;
    }

    bool decode_words(const uint8_t* data, const std::size_t size, std::vector<uint8_t>* owned_tail) {
        auto offset = CdrStream::ENCAPSULATION_HEADER_SIZE;
        const auto prefix = offset + (fields_.size() * sizeof(uint32_t));
        if (size < prefix) { return false; }
        auto* bytes = &pending_bytes_;
        if (words_ == fields_.size()) {
            if ((size != prefix) || owned_tail) { return false; }
        } else {
            uint32_t count{0U};
            static_cast<void>(std::memcpy(&count, &data[prefix - sizeof(count)], sizeof(count)));
            const auto limit = schema->resolved_members.back().sequence_max_length;
            if ((limit > 0) && (count > static_cast<uint32_t>(limit))) { return false; }
            if (owned_tail) {
                if ((size != prefix) || (count != owned_tail->size())) { return false; }
                bytes = owned_tail;
            } else {
                if (count != (size - prefix)) { return false; }
                pending_bytes_.assign(data + prefix, data + size);
            }
        }
        // Validate the complete frame and finish all allocation first. The
        // input may be borrowed from the current sequence, so swap it last.
        for (std::size_t i{0U}; i < words_; ++i) {
            static_cast<void>(std::memcpy(word_address(fields_.at(i)), &data[offset], sizeof(uint32_t)));
            offset += sizeof(uint32_t);
        }
        if (words_ != fields_.size()) {
            auto& current{std::get<std::vector<uint8_t>>(fields_.back())};
            if (&current != bytes) {
                current.swap(*bytes);
            }
        }
        return true;
    }

    bool from_cdr_buffer(const uint8_t* data, size_t size, CdrProfile profile = CdrProfile::DssLegacy,
                         std::vector<uint8_t>* owned_tail = nullptr) {
        if (!schema || !registry || ((profile != CdrProfile::DssLegacy) &&
                                      (profile != CdrProfile::Xcdr1Final))) { return false; }
        size_t offset{0U};
        if (!CdrStream::verify_and_skip_header(data, size, offset)) { return false; }
        const bool framed{profile == CdrProfile::Xcdr1Final};
        if (framed && ((data[2] != 0U) || (data[3] != 0U))) { return false; }
        if (words_ != 0U) { return decode_words(data, size, owned_tail); }
        if (!pending_) { pending_ = std::make_unique<Impl>(*this); }
        if (!pending_->detach_children(0U)) { return false; }
        if (!pending_->deserialize_struct_body(data, size, offset, CdrStream::ENCAPSULATION_HEADER_SIZE,
                                                framed, owned_tail)) {
            return false;
        }
        if (offset != size) { return false; }
        fields_.swap(pending_->fields_);
        present_optional_fields.swap(pending_->present_optional_fields);
        std::swap(union_discriminator_value, pending_->union_discriminator_value);
        return true;
    }

    bool from_cdr_buffer(const std::vector<uint8_t>& buf) {
        return from_cdr_buffer(buf.data(), buf.size());
    }

    // [Option 1] Zero-CDynamicInstance::create() search key builder for @cond fields
    static FieldValue create_single_member_default_value_static(const MemberDescriptor& resolved) {
        if (resolved.is_sequence()) {
            return std::vector<uint8_t>{};
        }
        if (resolved.is_array()) {
            size_t total_bytes = resolved.total_array_elements() * primitive_byte_size(resolved.kind);
            return std::vector<uint8_t>(total_bytes, 0);
        }
        switch (resolved.kind) {
            case FieldKind::BOOLEAN: return false;
            case FieldKind::BYTE:
            case FieldKind::CHAR8:   return uint8_t(0);
            case FieldKind::INT16:   return int16_t(0);
            case FieldKind::UINT16:  return uint16_t(0);
            case FieldKind::INT32:
            case FieldKind::ENUM:    return int32_t(0);
            case FieldKind::UINT32:  return uint32_t(0);
            case FieldKind::INT64:   return int64_t(0);
            case FieldKind::UINT64:  return uint64_t(0);
            case FieldKind::FLOAT32: return 0.0f;
            case FieldKind::FLOAT64: return 0.0;
            case FieldKind::STRING:  return std::string{};
            default:                 return int32_t(0);
        }
    }

    template <typename ValType>
    static std::vector<uint8_t> make_cond_search_key_static(
        const CTypeRegistry& reg,
        const TypeDescriptor& td,
        int cond_slot,
        const ValType& val)
    {
        if (cond_slot < 0 || static_cast<size_t>(cond_slot) >= td.cond_member_indices.size()) {
            return {};
        }
        size_t member_idx = td.cond_member_indices[static_cast<size_t>(cond_slot)];
        const MemberDescriptor& raw_mem = td.members[member_idx];
        const MemberDescriptor& resolved = (member_idx < td.resolved_members.size())
                                               ? td.resolved_members[member_idx]
                                               : reg.resolve_typedef(raw_mem);

        FieldValue fv = create_single_member_default_value_static(resolved);
        using DecayedT = std::decay_t<ValType>;
        bool ok = false;

        if constexpr (std::is_convertible_v<DecayedT, std::string_view>) {
            ok = assign_string_to_variant_static(&reg, fv, resolved, std::string(std::string_view(val)), raw_mem.name);
        } else if constexpr (std::is_arithmetic_v<DecayedT> || std::is_enum_v<DecayedT>) {
            ok = true;
            std::visit([&](auto& target_val) {
                using TargetT = std::decay_t<decltype(target_val)>;
                if constexpr (std::is_arithmetic_v<TargetT>) {
                    bool fits = fits_in<TargetT>(val);
                    if constexpr (std::is_same_v<TargetT, uint8_t>) {
                        if (resolved.kind == FieldKind::CHAR8) { fits = value_fits_kind(FieldKind::CHAR8, val); }
                    }
                    if (!fits) { ok = false; return; }
                    target_val = encode_number<TargetT>(val);
                } else if constexpr (std::is_same_v<TargetT, std::vector<uint8_t>>) {
                    if (!value_fits_kind(resolved.kind, val)) { ok = false; return; }
                    size_t prim_size = primitive_byte_size(resolved.kind);
                    if (prim_size == 0) { prim_size = 1; }
                    size_t elem_count = target_val.size() / prim_size;
                    for (size_t k = 0; k < elem_count; ++k) {
                        encode_primitive_element(resolved.kind, target_val.data() + k * prim_size, val);
                    }
                } else if constexpr (std::is_same_v<TargetT, std::string>) {
                    if constexpr (std::is_arithmetic_v<DecayedT>) {
                        std::string s = std::to_string(val);
                        if (resolved.string_max_length > 0 &&
                            s.size() > static_cast<size_t>(resolved.string_max_length)) {
                            ok = false;
                            return;
                        }
                        target_val = std::move(s);
                    }
                }
            }, fv);
        } else if constexpr (std::is_same_v<DecayedT, std::vector<uint8_t>>) {
            if (auto* target_vec = std::get_if<std::vector<uint8_t>>(&fv)) {
                if (primitive_byte_size(resolved.kind) > 1) {
                    std::cerr << "  [DSS ERROR] Ambiguous std::vector<uint8_t> for multi-byte @cond field '" << raw_mem.name
                              << "' (kind=" << to_string(resolved.kind)
                              << "): pass a typed container (e.g. std::vector<int32_t>)\n";
                    ok = false;
                } else {
                    std::vector<uint8_t> copy_bytes(val.begin(), val.end());
                    ok = validate_and_apply_byte_buffer(*target_vec, resolved, std::move(copy_bytes), raw_mem.name);
                }
            }
        } else if constexpr (detail::is_arithmetic_container_v<DecayedT>) {
            if (auto* target_vec = std::get_if<std::vector<uint8_t>>(&fv)) {
                size_t prim_size = primitive_byte_size(resolved.kind);
                if (prim_size == 0) { prim_size = 1; }
                bool all_fit = true;
                for (const auto& elem : val) {
                    if (!value_fits_kind(resolved.kind, elem)) { all_fit = false; break; }
                }
                if (!all_fit) { return {}; }
                if (val.size() > (target_vec->max_size() / prim_size)) { return {}; }
                std::vector<uint8_t> new_bytes(val.size() * prim_size);
                size_t idx_k = 0;
                for (const auto& elem : val) {
                    encode_primitive_element(resolved.kind, new_bytes.data() + idx_k * prim_size, elem);
                    ++idx_k;
                }
                ok = validate_and_apply_byte_buffer(*target_vec, resolved, std::move(new_bytes), raw_mem.name);
            }
        } else if constexpr (std::is_array_v<std::remove_cv_t<std::remove_reference_t<ValType>>>) {
            using RawArrayT = std::remove_cv_t<std::remove_reference_t<ValType>>;
            using BaseElemT = std::remove_cv_t<std::remove_all_extents_t<RawArrayT>>;
            constexpr size_t N = sizeof(RawArrayT) / sizeof(BaseElemT);
            if constexpr (std::is_arithmetic_v<BaseElemT>) {
                if (auto* target_vec = std::get_if<std::vector<uint8_t>>(&fv)) {
                    size_t prim_size = primitive_byte_size(resolved.kind);
                    if (prim_size == 0) { prim_size = 1; }
                    if ((N > (target_vec->max_size() / prim_size)) ||
                        !array_fits_kind(resolved.kind, val)) {
                        return {};
                    }
                    std::vector<uint8_t> new_bytes(N * prim_size);
                    encode_array(resolved.kind, val, new_bytes.data(), prim_size);
                    ok = validate_and_apply_byte_buffer(*target_vec, resolved, std::move(new_bytes), raw_mem.name);
                }
            }
        } else {
            std::ostringstream oss;
            oss << val;
            ok = assign_string_to_variant_static(&reg, fv, resolved, oss.str(), raw_mem.name);
        }

        if (!ok) { return {}; }
        std::vector<uint8_t> out;
        out.reserve(32);
        serialize_cdr_field(fv, resolved, out, 0);
        return out;
    }

    template <typename ValType>
    std::vector<uint8_t> make_field_search_key(const std::string& field_path, const ValType& val) {
        if (schema && registry) {
            int slot = schema->get_cond_slot(field_path);
            if (slot >= 0) {
                return make_cond_search_key_static(*registry, *schema, slot, val);
            }
        }
        if (!set(field_path, val)) { return {}; }
        MemberDescriptor resolved;
        if (!get_field_info(field_path, resolved)) { return {}; }
        const FieldValue* fv = nullptr;
        if (!try_get_raw_value(field_path, fv) || !fv) { return {}; }
        std::vector<uint8_t> out;
        serialize_cdr_field(*fv, resolved, out, 0);
        return out;
    }

public:
    void print_field_names_impl(std::ostream& os, bool recursive, const std::string& prefix, bool parent_key, bool parent_cond) const {
        for (const auto& raw_mem : schema->members) {
            std::string full_name = prefix.empty() ? raw_mem.name : (prefix + "." + raw_mem.name);
            MemberDescriptor resolved = registry->resolve_typedef(raw_mem);

            bool is_k = parent_key || raw_mem.is_key;
            bool is_c = parent_cond || raw_mem.is_cond;

            std::string tag_str = "       ";
            if (is_k && is_c) { tag_str = "[@k/@c]"; }
            else if (is_k) {    tag_str = "[@key] "; }
            else if (is_c) {    tag_str = "[@cond]"; }
            else if (raw_mem.is_optional) { tag_str = "[@opt] "; }

            std::string type_desc = to_string(resolved.kind);
            if (resolved.is_sequence()) {
                std::string inner = resolved.non_basic_type_name.empty() ? type_desc : resolved.non_basic_type_name;
                if (resolved.is_array()) {
                    for (uint32_t d : resolved.array_dimensions) { inner.push_back('['); inner += std::to_string(d); inner.push_back(']'); }
                }
                type_desc = "sequence<" + inner + ">";
            } else if (resolved.is_array()) {
                for (uint32_t d : resolved.array_dimensions) {
                    type_desc.push_back('['); type_desc += std::to_string(d); type_desc.push_back(']');
                }
            } else if (resolved.kind == FieldKind::STRUCT || resolved.kind == FieldKind::UNION || resolved.kind == FieldKind::ENUM) {
                type_desc += " (" + resolved.non_basic_type_name + ")";
            }

            os << "  | " << tag_str << " " << std::left << std::setw(28) << full_name << " : " << type_desc << "\n";

            if (recursive && (resolved.kind == FieldKind::STRUCT || resolved.kind == FieldKind::UNION) && !resolved.is_sequence()) {
                auto* const slot_value = field_at(field_index(raw_mem.name));
                if (slot_value != nullptr) {
                    if (auto* nested_ptr = std::get_if<std::shared_ptr<CDynamicInstance>>(slot_value)) {
                        if (*nested_ptr) { (*nested_ptr)->impl_->print_field_names_impl(os, true, full_name, is_k, is_c); }
                    }
                }
            }
        }
    }

    void print_all_values_impl(std::ostream& os, const std::string& prefix, bool parent_key, bool parent_cond) const {
        // For UNION types, print only the active discriminator (_d) and the selected case branch
        if (schema->category == TypeDescriptor::Category::UNION) {
            std::string d_name = prefix.empty() ? "_d" : (prefix + "._d");
            MemberDescriptor disc_res = registry->resolve_typedef(schema->union_discriminator);
            FieldValue disc_fv = union_discriminator_value;
            os << "  | [union] " << std::left << std::setw(28) << d_name
               << " = " << format_scalar_value(disc_fv, disc_res) << "\n";

            const MemberDescriptor* active_mem = schema->find_union_member_by_disc(union_discriminator_value);
            if (active_mem) {
                std::string full_name = prefix.empty() ? active_mem->name : (prefix + "." + active_mem->name);
                MemberDescriptor resolved = registry->resolve_typedef(*active_mem);
                auto* const slot_value = field_at(field_index(active_mem->name));
                if (slot_value != nullptr) {
                    if (auto* nested_ptr = std::get_if<std::shared_ptr<CDynamicInstance>>(slot_value)) {
                        if (*nested_ptr) { (*nested_ptr)->impl_->print_all_values_impl(os, full_name, parent_key, parent_cond); }
                    } else {
                        os << "  | [case]  " << std::left << std::setw(28) << full_name
                           << " = " << format_scalar_value(*slot_value, resolved) << "\n";
                    }
                }
            }
            return;
        }

        for (const auto& raw_mem : schema->members) {
            std::string full_name = prefix.empty() ? raw_mem.name : (prefix + "." + raw_mem.name);
            MemberDescriptor resolved = registry->resolve_typedef(raw_mem);

            bool is_k = parent_key || raw_mem.is_key;
            bool is_c = parent_cond || raw_mem.is_cond;

            std::string tag_str = "       ";
            if (is_k && is_c) { tag_str = "[@k/@c]"; }
            else if (is_k) {    tag_str = "[@key] "; }
            else if (is_c) {    tag_str = "[@cond]"; }
            else if (raw_mem.is_optional) { tag_str = "[@opt] "; }

            // Print <null (unset)> if an @optional field is not currently set
            if (raw_mem.is_optional && present_optional_fields.count(raw_mem.name) == 0) {
                os << "  | " << tag_str << " " << std::left << std::setw(28) << full_name << " = <null (unset)>\n";
                continue;
            }

            auto* const slot_value = field_at(field_index(raw_mem.name));
            if (slot_value == nullptr) { continue; }
            const auto& val_var = *slot_value;

            if (auto* nested_ptr = std::get_if<std::shared_ptr<CDynamicInstance>>(&val_var)) {
                if (*nested_ptr) { (*nested_ptr)->impl_->print_all_values_impl(os, full_name, is_k, is_c); }
                continue;
            }

            if (auto* seq_ptr = std::get_if<std::vector<std::shared_ptr<CDynamicInstance>>>(&val_var)) {
                os << "  | " << tag_str << " " << std::left << std::setw(28) << full_name
                   << " = <" << (resolved.is_sequence() ? "Sequence" : "Array")
                   << " count=" << seq_ptr->size() << ">\n";
                for (size_t i = 0; i < seq_ptr->size(); ++i) {
                    if ((*seq_ptr)[i]) {
                        std::string indexed_prefix = full_name + "[" + std::to_string(i) + "]";
                        (*seq_ptr)[i]->impl_->print_all_values_impl(os, indexed_prefix, is_k, is_c);
                    }
                }
                continue;
            }

            if (resolved.is_sequence() && resolved.is_array()) {
                if (auto* byte_vec = std::get_if<std::vector<uint8_t>>(&val_var)) {
                    size_t elem_size = resolved.total_array_elements() * primitive_byte_size(resolved.kind);
                    if (elem_size == 0) { elem_size = 1; }
                    size_t count = byte_vec->size() / elem_size;
                    os << "  | " << tag_str << " " << std::left << std::setw(28) << full_name
                       << " = <Sequence count=" << count << ">\n";
                    for (size_t i = 0; i < count; ++i) {
                        // count is the number of complete elements in byte_vec.
                        std::vector<uint8_t> slice(elem_size);
                        static_cast<void>(std::memcpy(slice.data(), &byte_vec->at(i * elem_size), elem_size));
                        FieldValue slice_fv = std::move(slice);
                        std::string indexed_name = full_name + "[" + std::to_string(i) + "]";
                        os << "  | " << tag_str << " " << std::left << std::setw(28) << indexed_name
                           << " = " << format_scalar_value(slice_fv, resolved) << "\n";
                    }
                    continue;
                }
            }

            os << "  | " << tag_str << " " << std::left << std::setw(28) << full_name
               << " = " << format_scalar_value(val_var, resolved) << "\n";
        }
    }

    std::string format_scalar_value(const FieldValue& v, const MemberDescriptor& resolved) const {
        std::ostringstream ss;
        std::visit([&](const auto& arg) {
            using T = std::decay_t<decltype(arg)>;
            if constexpr (std::is_same_v<T, bool>) {
                ss << (arg ? "true" : "false");
            } else if constexpr (std::is_same_v<T, uint8_t>) {
                ss << static_cast<int>(arg);
            } else if constexpr (std::is_same_v<T, int32_t>) {
                if (resolved.kind == FieldKind::ENUM && registry) {
                    const TypeDescriptor* enum_td = registry->get_type(resolved.non_basic_type_name);
                    if (enum_td && enum_td->category == TypeDescriptor::Category::ENUM) {
                        for (const auto& e : enum_td->enumerators) {
                            if (e.value == arg) {
                                ss << e.name << "(" << arg << ")";
                                return;
                            }
                        }
                    }
                }
                ss << arg;
            } else if constexpr (std::is_arithmetic_v<T>) {
                ss << arg;
            } else if constexpr (std::is_same_v<T, std::string>) {
                ss << "\"" << arg << "\"";
            } else if constexpr (std::is_same_v<T, std::vector<uint8_t>>) {
                size_t prim_size = primitive_byte_size(resolved.kind);
                if (prim_size > 1 && (arg.size() % prim_size) == 0) {
                    size_t elem_cnt = arg.size() / prim_size;
                    ss << to_string(resolved.kind) << "[" << elem_cnt << "] { ";
                    size_t show_cnt = std::min<size_t>(elem_cnt, 8);
                    for (size_t i = 0; i < show_cnt; ++i) {
                        FieldValue efv = decode_primitive_element_to_variant(resolved.kind, arg.data() + i * prim_size);
                        ss << format_scalar_value(efv, resolved);
                        if (i + 1 < show_cnt) { ss << ", "; }
                    }
                    if (elem_cnt > show_cnt) { ss << ", ..."; }
                    ss << " }";
                } else {
                    ss << "bytes[" << arg.size() << "] { ";
                    size_t show_cnt = std::min<size_t>(arg.size(), 8);
                    for (size_t i = 0; i < show_cnt; ++i) {
                        ss << "0x" << std::hex << std::uppercase << std::setw(2)
                           << std::setfill('0') << static_cast<int>(arg[i]) << std::dec << " ";
                    }
                    if (arg.size() > show_cnt) { ss << "... "; }
                    ss << "}";
                }
            }
        }, v);
        return ss.str();
    }

    // ========================================================================
    // FINAL XCDR1 optional fields carry an aligned parameter header and have
    // their own alignment origin. The default DSS profile keeps the legacy byte.
    // These helpers operate on the same little-endian hosts as CdrStream.
    static constexpr uint32_t last_short_id{0x3f00U};
    static constexpr uint32_t extended_pid{0x3f01U};
    static constexpr uint32_t short_mu{0x4000U};
    static constexpr uint32_t long_mu{0x40000000U};

    static size_t parameter_header_bytes(uint32_t id, uint32_t length) {
        if (id > max_member_id) {
            throw std::invalid_argument{"DSS XCDR1 invalid member ID"};
        }
        return ((id <= last_short_id) && (length <= 0xffffU)) ? 4U : 12U;
    }

    static void append_parameter(std::vector<uint8_t>& buf, uint32_t id, uint32_t length) {
        if (parameter_header_bytes(id, length) == 4U) {
            append_cdr_scalar(buf, static_cast<uint16_t>(id));
            append_cdr_scalar(buf, static_cast<uint16_t>(length));
        } else {
            append_cdr_scalar(buf, static_cast<uint16_t>(extended_pid | short_mu));
            append_cdr_scalar(buf, uint16_t{8U});
            append_cdr_scalar(buf, id);
            append_cdr_scalar(buf, length);
        }
    }

    // This is a known FINAL member, never an open-ended parameter list.
    // Accept the must-understand bit on the expected member. Reject foreign,
    // implementation-specific and reserved identifiers before parsing its value.
    static bool read_parameter(const uint8_t* buf, size_t size, size_t& offset,
                               uint32_t expected, size_t& end) {
        if ((expected > max_member_id) || (offset > size) || ((size - offset) < 4U)) {
            return false;
        }
        uint32_t header{0U};
        static_cast<void>(std::memcpy(&header, &buf[offset], sizeof(header)));
        offset += sizeof(header);
        uint32_t id{(header & 0xffffU) & ~short_mu};
        uint32_t length{header >> 16U};
        if (id == extended_pid) {
            if ((length != 8U) || ((size - offset) < 8U)) { return false; }
            static_cast<void>(std::memcpy(&id, &buf[offset], sizeof(id)));
            offset += sizeof(id);
            id &= ~long_mu;
            static_cast<void>(std::memcpy(&length, &buf[offset], sizeof(length)));
            offset += sizeof(length);
        } else if (id > last_short_id) {
            return false;
        } else {
            // A short header already contains both values.
        }
        if ((id != expected) || (length > (size - offset))) { return false; }
        end = offset + length;
        return true;
    }

    static uint32_t optional_length(const FieldValue& field, const MemberDescriptor& resolved) {
        size_t bytes{0U};
        calculate_field_cdr_size(field, resolved, bytes, 0U, true);
        if (bytes == 0U) {
            throw std::length_error{"DSS XCDR1 reserves zero length for absent members"};
        }
        return cdr_count(bytes);
    }

    static void validate_boolean_bytes(const MemberDescriptor& member,
                                       const std::vector<uint8_t>& bytes) {
        if ((member.kind == FieldKind::BOOLEAN) &&
            std::any_of(bytes.begin(), bytes.end(), [](uint8_t value) { return value > 1U; })) {
            throw std::invalid_argument{"DSS CDR invalid boolean element"};
        }
    }

    void calculate_struct_cdr_size(size_t& offset, size_t base_offset, bool xcdr1_optional = false) const {
        if (schema->category == TypeDescriptor::Category::UNION) {
            // 1) UNION discriminator (4B)
            CdrStream::align_read(offset, sizeof(int32_t), base_offset);
            offset += sizeof(int32_t);
            // 2) Currently active single case member
            const MemberDescriptor* active_mem = schema->find_union_member_by_disc(union_discriminator_value);
            if (active_mem) {
                MemberDescriptor resolved = registry->resolve_typedef(*active_mem);
                auto* const slot_value = field_at(field_index(active_mem->name));
                if (slot_value != nullptr) {
                    calculate_field_cdr_size(*slot_value, resolved, offset, base_offset, xcdr1_optional);
                }
            }
            return;
        }

        for (size_t i = 0; i < schema->members.size(); ++i) {
            const auto& raw_mem = schema->members[i];
            const MemberDescriptor& resolved = get_resolved_member(i);
            const FieldValue* fv = field_at(i);
            if (fv == nullptr) { throw std::logic_error{"DSS CDR missing field storage"}; }
            if (raw_mem.is_optional) {
                const bool present{is_optional_present(raw_mem.name)};
                if (xcdr1_optional) {
                    const uint32_t length{present ? optional_length(*fv, resolved) : 0U};
                    CdrStream::align_read(offset, 4U, base_offset);
                    offset += parameter_header_bytes(raw_mem.member_id, length) + length;
                    continue;
                }
                ++offset;
                if (!present) { continue; }
            }
            calculate_field_cdr_size(*fv, resolved, offset, base_offset, xcdr1_optional);
        }
    }

    static void calculate_field_cdr_size(const FieldValue& v, const MemberDescriptor& resolved, size_t& offset, size_t base_offset, bool xcdr1_optional = false) {
        std::visit([&](const auto& arg) {
            using T = std::decay_t<decltype(arg)>;
            if constexpr (std::is_same_v<T, bool>) {
                offset += 1;
            } else if constexpr (std::is_arithmetic_v<T>) {
                CdrStream::align_read(offset, sizeof(T), base_offset);
                offset += sizeof(T);
            } else if constexpr (std::is_same_v<T, std::string>) {
                CdrStream::align_read(offset, sizeof(uint32_t), base_offset);
                offset += sizeof(uint32_t) + arg.size() + 1;
            } else if constexpr (std::is_same_v<T, std::vector<uint8_t>>) {
                if (resolved.is_sequence()) {
                    CdrStream::align_read(offset, sizeof(uint32_t), base_offset);
                    offset += sizeof(uint32_t);
                    size_t elem_size = resolved.is_array()
                                           ? (resolved.total_array_elements() * primitive_byte_size(resolved.kind))
                                           : primitive_byte_size(resolved.kind);
                    if (elem_size == 0) { elem_size = 1; }
                    size_t count = arg.size() / elem_size;
                    if (count > 0) {
                        size_t elem_align = primitive_byte_size(resolved.kind);
                        CdrStream::align_read(offset, elem_align, base_offset);
                        offset += count * elem_size;
                    }
                } else {
                    size_t elem_align = primitive_byte_size(resolved.kind);
                    CdrStream::align_read(offset, elem_align, base_offset);
                    offset += arg.size();
                }
            } else if constexpr (std::is_same_v<T, std::shared_ptr<CDynamicInstance>>) {
                if (arg && arg->schema) { arg->impl_->calculate_struct_cdr_size(offset, base_offset, xcdr1_optional); }
            } else if constexpr (std::is_same_v<T, std::vector<std::shared_ptr<CDynamicInstance>>>) {
                if (resolved.is_sequence()) {
                    CdrStream::align_read(offset, sizeof(uint32_t), base_offset);
                    offset += sizeof(uint32_t);
                    size_t sub_count = resolved.is_array() ? resolved.total_array_elements() : 1;
                    if (sub_count == 0) { sub_count = 1; }
                    size_t total_structs = (arg.size() / sub_count) * sub_count;
                    for (size_t i = 0; i < total_structs; ++i) {
                        if (arg[i] && arg[i]->schema) { arg[i]->impl_->calculate_struct_cdr_size(offset, base_offset, xcdr1_optional); }
                    }
                } else {
                    // Fixed array of structs (1D or N-D): OMG XCDR1 has NO 4-byte length prefix
                    size_t total_structs = resolved.is_array() ? resolved.total_array_elements() : arg.size();
                    for (size_t i = 0; i < total_structs && i < arg.size(); ++i) {
                        if (arg[i] && arg[i]->schema) { arg[i]->impl_->calculate_struct_cdr_size(offset, base_offset, xcdr1_optional); }
                    }
                }
            }
        }, v);
    }

    void serialize_struct_body(std::vector<uint8_t>& buf, size_t base_offset, bool xcdr1_optional = false) const {
        if (schema->category == TypeDescriptor::Category::UNION) {
            CdrStream::align_write(buf, sizeof(int32_t), base_offset);
            append_cdr_scalar(buf, union_discriminator_value);

            const MemberDescriptor* active_mem = schema->find_union_member_by_disc(union_discriminator_value);
            if (active_mem) {
                MemberDescriptor resolved = registry->resolve_typedef(*active_mem);
                auto* const slot_value = field_at(field_index(active_mem->name));
                if (slot_value != nullptr) {
                    serialize_cdr_field(*slot_value, resolved, buf, base_offset, xcdr1_optional);
                }
            }
            return;
        }

        for (size_t i = 0; i < schema->members.size(); ++i) {
            const auto& raw_mem = schema->members[i];
            const MemberDescriptor& resolved = get_resolved_member(i);
            const FieldValue* fv = field_at(i);
            if (fv == nullptr) { throw std::logic_error{"DSS CDR missing field storage"}; }
            if (raw_mem.is_optional) {
                const bool present{is_optional_present(raw_mem.name)};
                if (xcdr1_optional) {
                    const uint32_t length{present ? optional_length(*fv, resolved) : 0U};
                    CdrStream::align_write(buf, 4U, base_offset);
                    append_parameter(buf, raw_mem.member_id, length);
                    if (present) {
                        const size_t origin{buf.size()};
                        serialize_cdr_field(*fv, resolved, buf, origin, true);
                        if ((buf.size() - origin) != length) {
                            throw std::length_error{"DSS XCDR1 optional length mismatch"};
                        }
                    }
                    continue;
                }
                buf.push_back(present ? 0x01U : 0x00U);
                if (!present) { continue; }
            }
            serialize_cdr_field(*fv, resolved, buf, base_offset, xcdr1_optional);
        }
    }

    static void serialize_cdr_field(const FieldValue& v, const MemberDescriptor& resolved, std::vector<uint8_t>& buf, size_t base_offset, bool xcdr1_optional = false) {
        std::visit([&](const auto& arg) {
            using T = std::decay_t<decltype(arg)>;
            if constexpr (std::is_same_v<T, bool>) {
                buf.push_back(arg ? 1 : 0);
            } else if constexpr (std::is_arithmetic_v<T>) {
                CdrStream::align_write(buf, sizeof(T), base_offset);
                append_cdr_scalar(buf, arg);
            } else if constexpr (std::is_same_v<T, std::string>) {
                CdrStream::align_write(buf, sizeof(uint32_t), base_offset);
                if (arg.find('\0') != std::string::npos) {
                    throw std::invalid_argument{"DSS CDR string contains an embedded NUL"};
                }
                if (arg.size() >= std::numeric_limits<uint32_t>::max()) {
                    throw std::length_error{"DSS CDR string including terminator exceeds 32 bits"};
                }
                const auto cdr_len = static_cast<uint32_t>(arg.size() + 1U);
                append_cdr_scalar(buf, cdr_len);
                const auto offset = buf.size();
                if (cdr_len > (buf.max_size() - offset)) {
                    throw std::length_error{"DSS CDR string exceeds output buffer limit"};
                }
                buf.resize(offset + cdr_len);
                static_cast<void>(std::memcpy(&buf.at(offset), arg.c_str(), cdr_len));
            } else if constexpr (std::is_same_v<T, std::vector<uint8_t>>) {
                validate_boolean_bytes(resolved, arg);
                if (resolved.is_sequence()) {
                    CdrStream::align_write(buf, sizeof(uint32_t), base_offset);
                    size_t elem_size = resolved.is_array()
                                           ? (resolved.total_array_elements() * primitive_byte_size(resolved.kind))
                                           : primitive_byte_size(resolved.kind);
                    if (elem_size == 0) { elem_size = 1; }
                    if ((arg.size() % elem_size) != 0U) {
                        throw std::length_error{"DSS CDR sequence has an incomplete element"};
                    }
                    const auto count = cdr_count(arg.size() / elem_size);
                    append_cdr_scalar(buf, count);
                    if (count > 0) {
                        size_t elem_align = primitive_byte_size(resolved.kind);
                        CdrStream::align_write(buf, elem_align, base_offset);
                        buf.insert(buf.end(), arg.begin(), arg.end());
                    }
                } else {
                    size_t elem_align = primitive_byte_size(resolved.kind);
                    CdrStream::align_write(buf, elem_align, base_offset);
                    buf.insert(buf.end(), arg.begin(), arg.end());
                }
            } else if constexpr (std::is_same_v<T, std::shared_ptr<CDynamicInstance>>) {
                if (arg && arg->schema) { arg->impl_->serialize_struct_body(buf, base_offset, xcdr1_optional); }
            } else if constexpr (std::is_same_v<T, std::vector<std::shared_ptr<CDynamicInstance>>>) {
                if (resolved.is_sequence()) {
                    CdrStream::align_write(buf, sizeof(uint32_t), base_offset);
                    size_t sub_count = resolved.is_array() ? resolved.total_array_elements() : 1;
                    if (sub_count == 0) { sub_count = 1; }
                    const auto seq_count = cdr_count(arg.size() / sub_count);
                    append_cdr_scalar(buf, seq_count);
                    size_t total_structs = static_cast<size_t>(seq_count) * sub_count;
                    for (size_t i = 0; i < total_structs; ++i) {
                        if (arg[i] && arg[i]->schema) { arg[i]->impl_->serialize_struct_body(buf, base_offset, xcdr1_optional); }
                    }
                } else {
                    // Fixed array of structs (1D or N-D): OMG XCDR1 has NO 4-byte length prefix
                    size_t total_structs = resolved.is_array() ? resolved.total_array_elements() : arg.size();
                    for (size_t i = 0; i < total_structs && i < arg.size(); ++i) {
                        if (arg[i] && arg[i]->schema) { arg[i]->impl_->serialize_struct_body(buf, base_offset, xcdr1_optional); }
                    }
                }
            }
        }, v);
    }

    bool deserialize_single_member_fast(const MemberDescriptor& raw_mem,
                                        const MemberDescriptor& resolved,
                                        FieldValue& val_var,
                                        const uint8_t* buf,
                                        size_t size,
                                        size_t& offset,
                                        size_t base_offset, bool xcdr1_optional = false,
                                        std::vector<uint8_t>* owned_tail = nullptr)
    {
        bool ok = true;
        std::visit([&](auto& arg) {
            using T = std::decay_t<decltype(arg)>;
            if constexpr (std::is_same_v<T, bool>) {
                if ((offset >= size) || (buf[offset] > 1U)) { ok = false; return; }
                arg = buf[offset] == 1U;
                ++offset;
            } else if constexpr (std::is_arithmetic_v<T>) {
                CdrStream::align_read(offset, sizeof(T), base_offset);
                if (offset > size || sizeof(T) > size - offset) { ok = false; return; }
                static_cast<void>(std::memcpy(&arg, buf + offset, sizeof(T)));
                offset += sizeof(T);
            } else if constexpr (std::is_same_v<T, std::string>) {
                CdrStream::align_read(offset, sizeof(uint32_t), base_offset);
                if (offset > size || sizeof(uint32_t) > size - offset) { ok = false; return; }
                uint32_t cdr_len = 0;
                static_cast<void>(std::memcpy(&cdr_len, buf + offset, sizeof(uint32_t)));
                offset += sizeof(uint32_t);
                if ((cdr_len == 0U) || (cdr_len > (size - offset))) { ok = false; return; }
                const size_t str_len{static_cast<size_t>(cdr_len) - 1U};
                if ((buf[offset + str_len] != 0U) ||
                    (std::memchr(&buf[offset], 0, str_len) != nullptr)) {
                    ok = false;
                    return;
                }
                if (resolved.string_max_length > 0 &&
                    str_len > static_cast<size_t>(resolved.string_max_length)) {
                    std::cerr << "  [DSS ERROR] CDR string length (" << str_len
                              << ") exceeds max length (" << resolved.string_max_length
                              << ") for field '" << raw_mem.name << "'\n";
                    ok = false;
                    return;
                }
                arg.resize(str_len);
                if (str_len > 0U) {
                    static_cast<void>(std::memcpy(arg.data(), &buf[offset], str_len));
                }
                offset += cdr_len;
            } else if constexpr (std::is_same_v<T, std::vector<uint8_t>>) {
                size_t byte_len = 0;
                if (resolved.is_sequence()) {
                    CdrStream::align_read(offset, sizeof(uint32_t), base_offset);
                    if (offset > size || sizeof(uint32_t) > size - offset) { ok = false; return; }
                    uint32_t count = 0;
                    static_cast<void>(std::memcpy(&count, buf + offset, sizeof(uint32_t)));
                    offset += sizeof(uint32_t);
                    if (resolved.sequence_max_length > 0 &&
                        count > static_cast<uint32_t>(resolved.sequence_max_length)) {
                        std::cerr << "  [DSS ERROR] CDR sequence count (" << count
                                  << ") exceeds max length (" << resolved.sequence_max_length
                                  << ") for field '" << raw_mem.name << "'\n";
                        ok = false;
                        return;
                    }

                    if (owned_tail != nullptr) {
                        // The same count and bound checks apply to both CDR profiles.
                        // No pointer into the mapping is ever stored in the sample.
                        if ((resolved.kind != FieldKind::BYTE) || resolved.is_array() ||
                            (offset != size) || (count != owned_tail->size())) {
                            ok = false;
                            return;
                        }
                        arg.swap(*owned_tail);
                        return;
                    }
                    if (count > 0) {
                        size_t elem_align = primitive_byte_size(resolved.kind);
                        CdrStream::align_read(offset, elem_align, base_offset);
                        if (offset > size) { ok = false; return; }
                    }
                    size_t elem_size = resolved.is_array()
                                           ? (resolved.total_array_elements() * primitive_byte_size(resolved.kind))
                                           : primitive_byte_size(resolved.kind);
                    if (elem_size == 0) { elem_size = 1; }
                    // Guard against multiplication overflow & oversized count
                    if (static_cast<size_t>(count) > (size - offset) / elem_size) { ok = false; return; }
                    byte_len = static_cast<size_t>(count) * elem_size;
                } else {
                    size_t elem_align = primitive_byte_size(resolved.kind);
                    CdrStream::align_read(offset, elem_align, base_offset);
                    if (offset > size) { ok = false; return; }
                    byte_len = resolved.total_array_elements() * elem_align;
                    if (byte_len == 0) { byte_len = arg.size(); }
                }
                if (offset > size || byte_len > size - offset) { ok = false; return; }
                if (resolved.kind == FieldKind::BOOLEAN) {
                    for (size_t n{0U}; n < byte_len; ++n) {
                        if (buf[offset + n] > 1U) { ok = false; return; }
                    }
                }
                arg.assign(buf + offset, buf + offset + byte_len);
                offset += byte_len;
            } else if constexpr (std::is_same_v<T, std::shared_ptr<CDynamicInstance>>) {
                if (arg) { ok = arg->impl_->deserialize_struct_body(buf, size, offset, base_offset, xcdr1_optional); }
            } else if constexpr (std::is_same_v<T, std::vector<std::shared_ptr<CDynamicInstance>>>) {
                size_t total_structs = 0;
                if (resolved.is_sequence()) {
                    CdrStream::align_read(offset, sizeof(uint32_t), base_offset);
                    if (offset > size || sizeof(uint32_t) > size - offset) { ok = false; return; }
                    uint32_t seq_count = 0;
                    static_cast<void>(std::memcpy(&seq_count, buf + offset, sizeof(uint32_t)));
                    offset += sizeof(uint32_t);
                    if (resolved.sequence_max_length > 0 &&
                        seq_count > static_cast<uint32_t>(resolved.sequence_max_length)) {
                        std::cerr << "  [DSS ERROR] CDR sequence count (" << seq_count
                                  << ") exceeds max length (" << resolved.sequence_max_length
                                  << ") for field '" << raw_mem.name << "'\n";
                        ok = false;
                        return;
                    }
                    size_t sub_count = resolved.is_array() ? resolved.total_array_elements() : 1;
                    if (sub_count == 0) { sub_count = 1; }
                    if (static_cast<size_t>(seq_count) > std::numeric_limits<size_t>::max() / sub_count) {
                        ok = false;
                        return;
                    }
                    total_structs = static_cast<size_t>(seq_count) * sub_count;
                    // Zero-allocation hot path: only query registry->get_type() when total_structs exceeds remaining bytes
                    // (malformed packet or rare 0-byte empty struct type)
                    if (total_structs > size - offset) {
                        const TypeDescriptor* elem_td = registry->get_type(resolved.non_basic_type_name);
                        if (!elem_td ||
                            elem_td->category == TypeDescriptor::Category::UNION ||
                            !elem_td->members.empty()) {
                            ok = false;
                            return;
                        }
                    }
                } else {
                    // Fixed array of structs (1D or N-D): OMG XCDR1 has NO 4-byte length prefix
                    total_structs = resolved.is_array() ? resolved.total_array_elements() : arg.size();
                }

                // [Option 2] Reuse existing element CDynamicInstances in-place instead of arg.clear() + create()
                const size_t existing_sz = arg.size();
                if (total_structs > arg.capacity()) {
                    arg.reserve(total_structs);
                }
                for (size_t i = 0; i < total_structs; ++i) {
                    if (i < existing_sz && arg[i]) {
                        if (!arg[i]->impl_->deserialize_struct_body(buf, size, offset, base_offset, xcdr1_optional)) {
                            ok = false;
                            return;
                        }
                    } else {
                        auto elem = CDynamicInstance::create(*registry, resolved.non_basic_type_name);
                        if (!elem || !elem->impl_->deserialize_struct_body(buf, size, offset, base_offset, xcdr1_optional)) {
                            ok = false;
                            return;
                        }
                        if (i < existing_sz) {
                            arg[i] = std::move(elem);
                        } else {
                            arg.push_back(std::move(elem));
                        }
                    }
                }
                if (total_structs < existing_sz) {
                    arg.resize(total_structs);
                }
            }
        }, val_var);

        if (!ok) {
            std::cerr << "  [DSS ERROR] CDR invalid or truncated field '" << raw_mem.name
                      << "' (offset=" << offset << ", total_size=" << size << ")\n";
        }
        return ok;
    }

    bool deserialize_single_member(const MemberDescriptor& raw_mem, const uint8_t* buf, size_t size, size_t& offset, size_t base_offset, bool xcdr1_optional = false) {
        MemberDescriptor resolved = registry->resolve_typedef(raw_mem);
        auto* const slot_value = field_at(field_index(raw_mem.name));
        if (slot_value == nullptr) { return true; }
        return deserialize_single_member_fast(raw_mem, resolved, *slot_value, buf, size, offset, base_offset, xcdr1_optional);
    }

    bool deserialize_struct_body(const uint8_t* buf, size_t size, size_t& offset, size_t base_offset,
                                 bool xcdr1_optional = false, std::vector<uint8_t>* owned_tail = nullptr) {
        if (!schema || !registry) { return false; }

        if (schema->category == TypeDescriptor::Category::UNION) {
            CdrStream::align_read(offset, sizeof(int32_t), base_offset);
            if (offset > size || sizeof(int32_t) > size - offset) { return false; }
            static_cast<void>(std::memcpy(&union_discriminator_value, buf + offset, sizeof(int32_t)));
            fields_.back() = union_discriminator_value;
            offset += sizeof(int32_t);

            const MemberDescriptor* active_mem = schema->find_union_member_by_disc(union_discriminator_value);
            if (active_mem) {
                return deserialize_single_member(*active_mem, buf, size, offset, base_offset, xcdr1_optional);
            }
            return true;
        }

        for (size_t i = 0; i < schema->members.size(); ++i) {
            const auto& raw_mem = schema->members[i];
            size_t member_limit{size};
            size_t origin{base_offset};
            const bool parameter{raw_mem.is_optional && xcdr1_optional};
            if (raw_mem.is_optional) {
                bool present{false};
                if (parameter) {
                    CdrStream::align_read(offset, 4U, base_offset);
                    if (!read_parameter(buf, size, offset, raw_mem.member_id, member_limit)) {
                        return false;
                    }
                    origin = offset;
                    present = offset != member_limit;
                } else {
                    if ((offset >= size) || (buf[offset] > 1U)) { return false; }
                    present = buf[offset] == 1U;
                    ++offset;
                }
                if (!present) {
                    reset_optional(raw_mem.name);
                    continue;
                }
            }
            const MemberDescriptor& resolved = get_resolved_member(i);
            FieldValue* fv = field_at(i);
            if (fv == nullptr) { return false; }
            if (!deserialize_single_member_fast(raw_mem, resolved, *fv, buf, member_limit, offset,
                                                origin, xcdr1_optional,
                                                (i + 1U == schema->members.size()) ? owned_tail : nullptr)) {
                return false;
            }
            if (parameter && (offset != member_limit)) { return false; }
            if (raw_mem.is_optional) {
                static_cast<void>(present_optional_fields.insert(raw_mem.name));
            }
        }
        return true;
    }

    template <typename ElemT>
    bool equals_typed_array(const std::string& path, const ElemT* data, size_t count) const {
        std::vector<uint8_t> cur = get_as_bytes(path);
        MemberDescriptor resolved;
        if (!get_field_info(path, resolved)) { return false; }
        const size_t prim_size = primitive_byte_size(resolved.kind);
        if (((data == nullptr) && (count != 0U)) || (count > (cur.size() / prim_size))) {
            return false;
        }
        const size_t req_bytes = count * prim_size;
        uint8_t tmp[8]{};
        for (size_t i = 0; i < count; ++i) {
            if (!value_fits_kind(resolved.kind, data[i])) { return false; }
            encode_primitive_element(resolved.kind, tmp, data[i]);
            if (std::memcmp(cur.data() + i * prim_size, tmp, prim_size) != 0) { return false; }
        }
        for (size_t i = req_bytes; i < cur.size(); ++i) {
            if (cur[i] != 0) { return false; }
        }
        return true;
    }
};

CDynamicInstance::CDynamicInstance()
    : schema(nullptr), impl_(std::make_unique<Impl>()) {}

CDynamicInstance::CDynamicInstance(const CDynamicInstance& other)
    : schema(other.schema),
      impl_(other.impl_ ? std::make_unique<Impl>(*other.impl_) : std::make_unique<Impl>()) {}

CDynamicInstance& CDynamicInstance::operator=(const CDynamicInstance& other) {
    if (this != &other) {
        schema = other.schema;
        impl_ = other.impl_ ? std::make_unique<Impl>(*other.impl_) : std::make_unique<Impl>();
    }
    return *this;
}

CDynamicInstance::CDynamicInstance(CDynamicInstance&& other) noexcept = default;
CDynamicInstance& CDynamicInstance::operator=(CDynamicInstance&& other) noexcept = default;
CDynamicInstance::~CDynamicInstance() noexcept = default;

std::shared_ptr<CDynamicInstance> CDynamicInstance::create(
    const CTypeRegistry& reg, const std::string& fq_type_name, int depth)
{
    return Impl::create(reg, fq_type_name, depth);
}

size_t CDynamicInstance::get_create_call_count() noexcept { return Impl::get_create_call_count(); }
void CDynamicInstance::reset_create_call_count() noexcept { Impl::reset_create_call_count(); }
size_t CDynamicInstance::primitive_byte_size(FieldKind k) noexcept { return Impl::primitive_byte_size(k); }

std::uint32_t CDynamicInstance::get_member_id_by_name(const std::string_view name) const noexcept {
    return (impl_ && impl_->schema) ? impl_->schema->get_member_id(name) : invalid_member_id;
}

MemberStatus CDynamicInstance::read_member(const std::uint32_t id, const FieldValue*& out) const noexcept {
    if (!impl_ || !impl_->schema) { return MemberStatus::UnknownMember; }
    const int index = impl_->schema->find_member_index_by_id(id);
    if (index < 0) { return MemberStatus::UnknownMember; }
    const auto slot = static_cast<std::size_t>(index);
    const auto& raw = impl_->schema->members[slot];
    if (raw.is_optional && !impl_->is_optional_present(raw.name)) { return MemberStatus::NotPresent; }
    const auto* const value = impl_->field_at(slot);
    if (value == nullptr) { return MemberStatus::Unsupported; }
    out = value;
    return MemberStatus::Ok;
}

MemberStatus CDynamicInstance::set_value(const std::uint32_t id, FieldValue value) {
    if (!impl_ || !impl_->schema) { return MemberStatus::UnknownMember; }
    const int index = impl_->schema->find_member_index_by_id(id);
    if (index < 0) { return MemberStatus::UnknownMember; }
    const auto slot = static_cast<std::size_t>(index);
    auto* const target = impl_->field_at(slot);
    if (!target || value.valueless_by_exception()) { return MemberStatus::Unsupported; }
    if (target->index() != value.index()) { return MemberStatus::TypeMismatch; }
    const auto& raw = impl_->schema->members.at(slot);
    const auto& resolved = impl_->get_resolved_member(slot);
    if (const auto* text = std::get_if<std::string>(&value)) {
        if (((resolved.string_max_length > 0) &&
             (text->size() > static_cast<size_t>(resolved.string_max_length))) ||
            (text->find('\0') != std::string::npos)) { return MemberStatus::OutOfRange; }
    } else if (const auto* bytes = std::get_if<std::vector<uint8_t>>(&value)) {
        if ((resolved.kind != FieldKind::BYTE) && (resolved.kind != FieldKind::CHAR8)) {
            return MemberStatus::TypeMismatch;
        }
        const auto width = resolved.is_array() ? resolved.total_array_elements() : 1U;
        if ((width == 0U) || ((bytes->size() % width) != 0U) ||
            (!resolved.is_sequence() && (bytes->size() != width)) ||
            ((resolved.sequence_max_length > 0) &&
             ((bytes->size() / width) > static_cast<size_t>(resolved.sequence_max_length)))) {
            return MemberStatus::OutOfRange;
        }
    } else if (std::holds_alternative<std::shared_ptr<CDynamicInstance>>(value) ||
               std::holds_alternative<std::vector<std::shared_ptr<CDynamicInstance>>>(value)) {
        return MemberStatus::Unsupported;
    } else {
        // The exact scalar alternative was checked above.
    }
    if (raw.is_optional) { static_cast<void>(impl_->present_optional_fields.insert(raw.name)); }
    *target = std::move(value);
    return MemberStatus::Ok;
}

MemberStatus CDynamicInstance::clear_optional(const std::uint32_t id) {
    if (!impl_ || !impl_->schema) { return MemberStatus::UnknownMember; }
    const int index = impl_->schema->find_member_index_by_id(id);
    if (index < 0) { return MemberStatus::UnknownMember; }
    const auto& field = impl_->schema->members.at(static_cast<size_t>(index));
    if (!field.is_optional) { return MemberStatus::TypeMismatch; }
    impl_->reset_optional(field.name);
    return MemberStatus::Ok;
}

bool CDynamicInstance::is_optional_present(const std::string& field_name) const { return impl_ ? impl_->is_optional_present(field_name) : false; }
void CDynamicInstance::reset_optional(const std::string& field_name) { if (impl_) { impl_->reset_optional(field_name); } }
void CDynamicInstance::clear() { if (impl_) { impl_->clear(); } }
void CDynamicInstance::reset() { if (impl_) { impl_->reset(); } }

bool CDynamicInstance::get_field_info(const std::string& path, MemberDescriptor& out_resolved, MemberDescriptor* out_raw) const { return impl_ ? impl_->get_field_info(path, out_resolved, out_raw) : false; }
FieldKind CDynamicInstance::get_field_kind(const std::string& path) const { return impl_ ? impl_->get_field_kind(path) : FieldKind::UNKNOWN; }
std::string CDynamicInstance::get_field_type_name(const std::string& path) const { return impl_ ? impl_->get_field_type_name(path) : "unknown"; }
MemberDescriptor CDynamicInstance::get_field_type(const std::string& path) const { return impl_ ? impl_->get_field_type(path) : MemberDescriptor{}; }
bool CDynamicInstance::print_field_type_info(const std::string& path, std::ostream& os) const { return impl_ ? impl_->print_field_type_info(path, os) : false; }
std::vector<std::string> CDynamicInstance::get_field_names(bool recursive, const std::string& prefix) const { return impl_ ? impl_->get_field_names(recursive, prefix) : std::vector<std::string>{}; }
void CDynamicInstance::print_field_names(std::ostream& os, bool recursive) const { if (impl_) { impl_->print_field_names(os, recursive); } }
void CDynamicInstance::print_all_values(std::ostream& os) const { if (impl_) { impl_->print_all_values(os); } }

bool CDynamicInstance::set_from_string(const std::string& path, const std::string& str_val) { return impl_ ? impl_->set_from_string(path, str_val) : false; }
bool CDynamicInstance::set_raw_bytes(const std::string& path, const uint8_t* data, size_t len) { return impl_ ? impl_->set_raw_bytes(path, data, len) : false; }
bool CDynamicInstance::set_raw_bytes(const std::string& path, const std::vector<uint8_t>& bytes) { return impl_ ? impl_->set_raw_bytes(path, bytes) : false; }

bool CDynamicInstance::set_bool(const std::string& path, bool val) { return impl_ ? impl_->set(path, val) : false; }
bool CDynamicInstance::set_int64(const std::string& path, int64_t val) { return impl_ ? impl_->set(path, val) : false; }
bool CDynamicInstance::set_uint64(const std::string& path, uint64_t val) { return impl_ ? impl_->set(path, val) : false; }
bool CDynamicInstance::set_double(const std::string& path, double val) { return impl_ ? impl_->set(path, val) : false; }
bool CDynamicInstance::set_uint8_vector(const std::string& path, const std::vector<uint8_t>& bytes) { return impl_ ? impl_->set(path, bytes) : false; }

template <typename T>
static bool valid_array_input(const T* const data, const size_t count) noexcept {
    return (count == 0U) || ((data != nullptr) && (count <= std::vector<T>{}.max_size()));
}

struct RawBoolArrayView {
    using value_type = bool;
    std::unique_ptr<bool[]> buf;
    size_t sz = 0;
    RawBoolArrayView(const uint8_t* data, size_t count)
        : buf(count > 0 ? std::make_unique<bool[]>(count) : nullptr), sz(count) {
        for (size_t i = 0; i < count; ++i) { buf[i] = (data[i] != 0); }
    }
    const bool* begin() const noexcept { return buf.get(); }
    const bool* end() const noexcept { return buf.get() + sz; }
    size_t size() const noexcept { return sz; }
};

bool CDynamicInstance::set_bool_array(const std::string& path, const uint8_t* data, size_t count) {
    if (!impl_ || !valid_array_input(data, count)) { return false; }
    RawBoolArrayView view(data, count);
    return impl_->set(path, view);
}
bool CDynamicInstance::set_int64_array(const std::string& path, const int64_t* data, size_t count) {
    if (!impl_ || !valid_array_input(data, count)) { return false; }
    std::vector<int64_t> vec(data, data + count);
    return impl_->set(path, vec);
}
bool CDynamicInstance::set_uint64_array(const std::string& path, const uint64_t* data, size_t count) {
    if (!impl_ || !valid_array_input(data, count)) { return false; }
    std::vector<uint64_t> vec(data, data + count);
    return impl_->set(path, vec);
}
bool CDynamicInstance::set_double_array(const std::string& path, const double* data, size_t count) {
    if (!impl_ || !valid_array_input(data, count)) { return false; }
    std::vector<double> vec(data, data + count);
    return impl_->set(path, vec);
}
bool CDynamicInstance::set_uint8_ptr(const std::string& path, const uint8_t* ptr) { return impl_ ? impl_->set(path, ptr) : false; }
bool CDynamicInstance::set_nested_instance(const std::string& path, const std::shared_ptr<CDynamicInstance>& val) { return impl_ ? impl_->set(path, val) : false; }
bool CDynamicInstance::set_instance_sequence(const std::string& path, const std::vector<std::shared_ptr<CDynamicInstance>>& val) { return impl_ ? impl_->set(path, val) : false; }

size_t CDynamicInstance::get_element_count(const std::string& path) const { return impl_ ? impl_->get_element_count(path) : 0; }
void CDynamicInstance::clear_sequence(const std::string& path) { if (impl_) { impl_->clear_sequence(path); } }
bool CDynamicInstance::resize_sequence(const std::string& path, size_t count) { return impl_ ? impl_->resize_sequence(path, count) : false; }
bool CDynamicInstance::copy_from_proxy(const std::string& dst_path, const CDynamicInstance& src_inst, const std::string& src_path) { return impl_ ? impl_->copy_from_proxy(dst_path, src_inst, src_path) : false; }
bool CDynamicInstance::try_get_raw_value(const std::string& path, const FieldValue*& out_fv, int* out_byte_index, int* out_slice_len) const { return impl_ ? impl_->try_get_raw_value(path, out_fv, out_byte_index, out_slice_len) : false; }

bool CDynamicInstance::get_as_bool(const std::string& path) const { return impl_ ? impl_->get_as<bool>(path) : false; }
int64_t CDynamicInstance::get_as_int64(const std::string& path) const { return impl_ ? impl_->get_as<int64_t>(path) : 0; }
uint64_t CDynamicInstance::get_as_uint64(const std::string& path) const { return impl_ ? impl_->get_as<uint64_t>(path) : 0; }
double CDynamicInstance::get_as_double(const std::string& path) const { return impl_ ? impl_->get_as<double>(path) : 0.0; }
std::string CDynamicInstance::get_as_string(const std::string& path) const { return impl_ ? impl_->get_as_string(path) : std::string{}; }
std::vector<uint8_t> CDynamicInstance::get_as_bytes(const std::string& path) const { return impl_ ? impl_->get_as_bytes(path) : std::vector<uint8_t>{}; }

bool CDynamicInstance::equals_bool_array(const std::string& path, const uint8_t* data, size_t count) const {
    if (!impl_) { return false; }
    std::vector<uint8_t> cur = impl_->get_as_bytes(path);
    MemberDescriptor resolved;
    if (!impl_->get_field_info(path, resolved)) { return false; }
    const size_t prim_size = Impl::primitive_byte_size(resolved.kind);
    if (!Impl::value_fits_kind(resolved.kind, false) ||
        ((data == nullptr) && (count != 0U)) || (count > (cur.size() / prim_size))) {
        return false;
    }
    const size_t req_bytes = count * prim_size;
    uint8_t tmp[8]{};
    for (size_t i = 0; i < count; ++i) {
        Impl::encode_primitive_element(resolved.kind, tmp, data[i] != 0);
        if (std::memcmp(cur.data() + i * prim_size, tmp, prim_size) != 0) { return false; }
    }
    for (size_t i = req_bytes; i < cur.size(); ++i) {
        if (cur[i] != 0) { return false; }
    }
    return true;
}
bool CDynamicInstance::equals_int64_array(const std::string& path, const int64_t* data, size_t count) const { return impl_ ? impl_->equals_typed_array(path, data, count) : false; }
bool CDynamicInstance::equals_uint64_array(const std::string& path, const uint64_t* data, size_t count) const { return impl_ ? impl_->equals_typed_array(path, data, count) : false; }
bool CDynamicInstance::equals_double_array(const std::string& path, const double* data, size_t count) const { return impl_ ? impl_->equals_typed_array(path, data, count) : false; }

bool CDynamicInstance::index_words(std::array<std::size_t, 4U>& conditions) const noexcept {
    if (!impl_ || !schema || (schema != impl_->schema) || (impl_->words_ == 0U)) { return false; }
    const auto& keys{schema->key_member_indices};
    const auto& slots{schema->cond_member_indices};
    if (keys.empty() || (keys.size() > impl_->words_) || (slots.size() > conditions.size())) {
        return false;
    }
    for (std::size_t i{0U}; i < keys.size(); ++i) {
        if (keys[i] != i) { return false; }
    }
    for (std::size_t i{0U}; i < slots.size(); ++i) {
        if (slots[i] >= impl_->words_) { return false; }
        conditions[i] = slots[i];
    }
    return true;
}

void CDynamicInstance::extract_key_into(std::vector<std::uint8_t>& out) const {
    if (impl_) { impl_->extract_key_into(out); } else { out.clear(); }
}

std::vector<uint8_t> CDynamicInstance::extract_composite_key_bytes() const {
    std::vector<uint8_t> out;
    extract_key_into(out);
    return out;
}
std::vector<uint8_t> CDynamicInstance::extract_cond_slot_bytes(size_t cond_slot) const { return impl_ ? impl_->extract_cond_slot_bytes(cond_slot) : std::vector<uint8_t>{}; }
std::vector<uint8_t> CDynamicInstance::to_cdr_buffer(CdrProfile profile) const {
    return impl_ ? impl_->to_cdr_buffer(profile) : std::vector<uint8_t>{};
}
size_t CDynamicInstance::calculate_cdr_size(CdrProfile profile) const {
    return impl_ ? impl_->calculate_cdr_size(profile) : 0U;
}
std::size_t CDynamicInstance::fixed_octet_prefix(const TypeDescriptor* const descriptor) {
    if (!descriptor || (descriptor->category != TypeDescriptor::Category::STRUCT) ||
        descriptor->members.empty() || (descriptor->resolved_members.size() != descriptor->members.size())) {
        return 0U;
    }
    const auto& last = descriptor->resolved_members.back();
    if ((last.kind != FieldKind::BYTE) || !last.is_sequence() || last.is_array() ||
        descriptor->members.back().is_optional) {
        return 0U;
    }
    constexpr auto base = CdrStream::ENCAPSULATION_HEADER_SIZE;
    std::size_t offset{base};
    for (std::size_t i{0U}; i < (descriptor->members.size() - 1U); ++i) {
        const auto& member = descriptor->resolved_members.at(i);
        if (descriptor->members.at(i).is_optional || member.is_array() || member.is_sequence() ||
            (member.kind == FieldKind::STRING) || (member.kind == FieldKind::STRUCT) ||
            (member.kind == FieldKind::UNION) || (member.kind == FieldKind::UNKNOWN) ||
            (member.kind == FieldKind::TYPEDEF)) {
            return 0U;
        }
        const auto width = Impl::primitive_byte_size(member.kind);
        CdrStream::align_read(offset, width, base);
        offset += width;
    }
    CdrStream::align_read(offset, sizeof(std::uint32_t), base);
    return offset + sizeof(std::uint32_t);
}

// Only the flat word decoder validates all fields before publishing.
std::vector<std::uint8_t>* CDynamicInstance::reusable_word_tail() noexcept {
    if (!impl_ || (impl_->words_ == 0U) || (impl_->words_ == impl_->fields_.size())) {
        return nullptr;
    }
    return std::get_if<std::vector<std::uint8_t>>(&impl_->fields_.back());
}

std::size_t CDynamicInstance::octet_prefix_size() {
    if (!impl_) { return 0U; }
    if (!impl_->octet_prefix_) {
        impl_->octet_prefix_ = fixed_octet_prefix(impl_->schema);
    }
    return *impl_->octet_prefix_;
}

// Only used on final release. The application can move out of the
// sample or replace its data. Never consult the borrowed registry here.
void CDynamicInstance::release_snapshot(std::vector<std::uint8_t>& bytes) noexcept {
    if (impl_ && !impl_->fields_.empty()) {
        auto* const tail = std::get_if<std::vector<std::uint8_t>>(&impl_->fields_.back());
        if (tail != nullptr) {
            bytes.swap(*tail);
        }
    }
}

bool CDynamicInstance::from_snapshot(const std::uint8_t* prefix, const std::size_t size,
                                     std::vector<std::uint8_t>& bytes, const CdrProfile profile) {
    if (size == 0U) { return from_cdr_buffer(bytes, profile); }
    return (size == octet_prefix_size()) && impl_->from_cdr_buffer(prefix, size, profile, &bytes);
}

bool CDynamicInstance::from_cdr_buffer(const uint8_t* data, size_t size, CdrProfile profile) {
    return impl_ && impl_->from_cdr_buffer(data, size, profile);
}
bool CDynamicInstance::from_cdr_buffer(const std::vector<uint8_t>& buf, CdrProfile profile) {
    return from_cdr_buffer(buf.data(), buf.size(), profile);
}

std::vector<uint8_t> CDynamicInstance::to_cdr_buffer() const { return impl_ ? impl_->to_cdr_buffer() : std::vector<uint8_t>{}; }
std::vector<uint8_t> CDynamicInstance::to_cdr_buffer(size_t& out_byte_size) const { if (!impl_) { out_byte_size = 0; return {}; } return impl_->to_cdr_buffer(out_byte_size); }
size_t CDynamicInstance::to_cdr_buffer(std::vector<uint8_t>& out_buf) const { return impl_ ? impl_->to_cdr_buffer(out_buf) : 0; }
size_t CDynamicInstance::calculate_cdr_size() const { return impl_ ? impl_->calculate_cdr_size() : 0; }
bool CDynamicInstance::from_cdr_buffer(const uint8_t* data, size_t size) { return impl_ ? impl_->from_cdr_buffer(data, size) : false; }
bool CDynamicInstance::from_cdr_buffer(const std::vector<uint8_t>& buf) { return impl_ ? impl_->from_cdr_buffer(buf) : false; }

std::vector<uint8_t> CDynamicInstance::make_cond_search_key_string(const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, const std::string& val) { return Impl::make_cond_search_key_static(reg, td, cond_slot, val); }
std::vector<uint8_t> CDynamicInstance::make_cond_search_key_bool(const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, bool val) { return Impl::make_cond_search_key_static(reg, td, cond_slot, val); }
std::vector<uint8_t> CDynamicInstance::make_cond_search_key_int64(const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, int64_t val) { return Impl::make_cond_search_key_static(reg, td, cond_slot, val); }
std::vector<uint8_t> CDynamicInstance::make_cond_search_key_uint64(const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, uint64_t val) { return Impl::make_cond_search_key_static(reg, td, cond_slot, val); }
std::vector<uint8_t> CDynamicInstance::make_cond_search_key_double(const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, double val) { return Impl::make_cond_search_key_static(reg, td, cond_slot, val); }
std::vector<uint8_t> CDynamicInstance::make_cond_search_key_uint8_vector(const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, const std::vector<uint8_t>& val) { return Impl::make_cond_search_key_static(reg, td, cond_slot, val); }
std::vector<uint8_t> CDynamicInstance::make_cond_search_key_bool_array(const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, const uint8_t* data, size_t count) {
    if (!valid_array_input(data, count)) { return {}; }
    RawBoolArrayView view(data, count);
    return Impl::make_cond_search_key_static(reg, td, cond_slot, view);
}
std::vector<uint8_t> CDynamicInstance::make_cond_search_key_int64_array(const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, const int64_t* data, size_t count) {
    if (!valid_array_input(data, count)) { return {}; }
    std::vector<int64_t> vec(data, data + count);
    return Impl::make_cond_search_key_static(reg, td, cond_slot, vec);
}
std::vector<uint8_t> CDynamicInstance::make_cond_search_key_uint64_array(const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, const uint64_t* data, size_t count) {
    if (!valid_array_input(data, count)) { return {}; }
    std::vector<uint64_t> vec(data, data + count);
    return Impl::make_cond_search_key_static(reg, td, cond_slot, vec);
}
std::vector<uint8_t> CDynamicInstance::make_cond_search_key_double_array(const CTypeRegistry& reg, const TypeDescriptor& td, int cond_slot, const double* data, size_t count) {
    if (!valid_array_input(data, count)) { return {}; }
    std::vector<double> vec(data, data + count);
    return Impl::make_cond_search_key_static(reg, td, cond_slot, vec);
}

const CTypeRegistry* CDynamicInstance::get_registry_ptr() const noexcept { return impl_ ? impl_->registry : nullptr; }
std::vector<uint8_t> CDynamicInstance::serialize_field_for_search_key(const std::string& field_path) const {
    if (!impl_) { return {}; }
    MemberDescriptor resolved;
    if (!impl_->get_field_info(field_path, resolved)) { return {}; }
    const FieldValue* fv = nullptr;
    if (!impl_->try_get_raw_value(field_path, fv) || !fv) { return {}; }
    std::vector<uint8_t> out;
    Impl::serialize_cdr_field(*fv, resolved, out, 0);
    return out;
}

} // namespace DSS
