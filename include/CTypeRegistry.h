#pragma once

#include "DssExport.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

DSS_PUSH_DLL_WARNINGS

namespace DSS {

namespace fs = std::filesystem;

enum class FieldKind : uint8_t {
    BOOLEAN = 0, BYTE,
    INT16, UINT16, INT32, UINT32, INT64, UINT64,
    FLOAT32, FLOAT64, CHAR8, STRING,
    ENUM, TYPEDEF, STRUCT, UNION, UNKNOWN
};

DSS_API std::string to_string(FieldKind k);

struct MemberDescriptor {
    std::string name;
    FieldKind kind = FieldKind::UNKNOWN;
    std::string non_basic_type_name;

    bool is_key = false;      // @key (key="true")
    bool is_cond = false;     // @cond (<annotate name="cond"/>)
    bool is_optional = false; // @optional (optional="true")

    int32_t string_max_length = 0;
    int32_t sequence_max_length = 0;
    std::vector<uint32_t> array_dimensions;

    std::vector<int32_t> case_discriminators;
    std::vector<std::string> raw_case_discriminators;
    bool is_default_case = false;

    std::string raw_string_max_length;
    std::string raw_sequence_max_length;
    std::string raw_array_dimensions;

    bool is_sequence() const noexcept { return sequence_max_length != 0; }
    bool is_array() const noexcept { return !array_dimensions.empty(); }
    uint32_t total_array_elements() const noexcept {
        if (array_dimensions.empty()) return 0;
        uint32_t total = 1;
        for (uint32_t d : array_dimensions) total *= d;
        return total;
    }
};

struct EnumEnumerator {
    std::string name;
    int32_t value = 0;
};

struct TypeDescriptor {
    enum class Category : uint8_t { STRUCT = 0, TYPEDEF = 1, ENUM = 2, UNION = 3 };

    Category category = Category::STRUCT;
    std::string fq_name;
    std::string short_name;
    std::string base_type;

    std::vector<MemberDescriptor> members;
    std::vector<MemberDescriptor> resolved_members;
    std::unordered_map<std::string, size_t> member_index_map;
    std::vector<size_t> key_member_indices;
    std::vector<size_t> cond_member_indices;

    MemberDescriptor typedef_target;
    std::vector<EnumEnumerator> enumerators;
    MemberDescriptor union_discriminator;
    MemberDescriptor resolved_union_discriminator;

    int find_member_index(std::string_view field_name) const {
        if (members.size() <= 16) {
            for (size_t i = 0; i < members.size(); ++i) {
                if (members[i].name == field_name) return static_cast<int>(i);
            }
            return -1;
        }
        auto it = member_index_map.find(std::string(field_name));
        return (it != member_index_map.end()) ? static_cast<int>(it->second) : -1;
    }

    int get_cond_slot(const std::string& field_name) const {
        for (size_t slot = 0; slot < cond_member_indices.size(); ++slot) {
            if (members[cond_member_indices[slot]].name == field_name) {
                return static_cast<int>(slot);
            }
        }
        return -1;
    }

    const MemberDescriptor* find_union_member_by_disc(int32_t disc_val) const {
        const MemberDescriptor* default_mem = nullptr;
        for (const auto& m : members) {
            if (m.is_default_case) default_mem = &m;
            for (int32_t cval : m.case_discriminators) {
                if (cval == disc_val) return &m;
            }
        }
        return default_mem ? default_mem : (members.empty() ? nullptr : &members.front());
    }
};

enum class CacheValidationMode : uint8_t {
    DISABLED    = 0,
    FINGERPRINT = 1,
    TRUST_CACHE = 2
};

class DSS_API CTypeRegistry {
public:
    explicit CTypeRegistry(const fs::path& root_or_file_path = ".",
                           bool use_binary_cache = true,
                           CacheValidationMode cache_mode = CacheValidationMode::FINGERPRINT);
    ~CTypeRegistry() noexcept;

    CTypeRegistry(const CTypeRegistry&) = delete;
    CTypeRegistry& operator=(const CTypeRegistry&) = delete;
    CTypeRegistry(CTypeRegistry&& other) noexcept;
    CTypeRegistry& operator=(CTypeRegistry&& other) noexcept;

    void set_use_binary_cache(bool enable);
    void set_cache_validation_mode(CacheValidationMode mode);
    CacheValidationMode get_cache_validation_mode() const noexcept;

    void set_cache_file_path(const fs::path& cache_path);
    const fs::path& get_cache_file_path() const noexcept;

    size_t load();
    size_t load_from_path(const fs::path& target_path);
    size_t load_all_from_directory();

    bool load_file(const fs::path& file_path);
    bool load_xml_file(const fs::path& xml_path);
    bool load_idl_file(const fs::path& idl_path);

    bool load_xml_string(std::string_view xml_content);
    bool load_idl_string(std::string_view idl_content, const fs::path& current_file_dir = ".");

    const TypeDescriptor* get_type(const std::string& fq_name) const;
    std::string resolve_type_fqn(const std::string& raw_name, const std::string& current_scope) const;
    MemberDescriptor resolve_typedef(const MemberDescriptor& member) const;
    int32_t resolve_enum_or_int(const std::string& raw_expr, const std::string& scope) const;

    const std::unordered_map<std::string, TypeDescriptor>& all_types() const;
    const std::unordered_map<std::string, std::string>& all_constants() const;

    bool save_binary_cache(const fs::path& cache_path, size_t file_count, uintmax_t fingerprint) const;
    bool load_binary_cache(const fs::path& cache_path,
                           size_t& out_file_count,
                           uintmax_t expected_fingerprint,
                           size_t expected_file_count = 0);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace DSS

DSS_POP_DLL_WARNINGS
