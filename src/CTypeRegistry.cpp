#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include "CTypeRegistry.h"
#include "DssText.hpp"
#include "RegistryAccess.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <type_traits>
#include <charconv>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#include <process.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace DSS {

std::string to_string(FieldKind k) {
    switch (k) {
        case FieldKind::BOOLEAN: return "bool";
        case FieldKind::BYTE:    return "byte(uint8)";
        case FieldKind::INT16:   return "int16";
        case FieldKind::UINT16:  return "uint16";
        case FieldKind::INT32:   return "int32";
        case FieldKind::UINT32:  return "uint32";
        case FieldKind::INT64:   return "int64";
        case FieldKind::UINT64:  return "uint64";
        case FieldKind::FLOAT32: return "float32";
        case FieldKind::FLOAT64: return "float64";
        case FieldKind::CHAR8:   return "char8";
        case FieldKind::STRING:  return "string";
        case FieldKind::ENUM:    return "enum";
        case FieldKind::TYPEDEF: return "typedef";
        case FieldKind::STRUCT:  return "struct";
        case FieldKind::UNION:   return "union";
        default:                 return "unknown";
    }
}

namespace {

// DSS2 stores declared (not flattened) fields and their requested IDs.
// DSS1 cannot represent a declared ID, so a cache miss forces reparsing.
// The cache stores native integer representations. Do not convert the
// byte order or write padding. Read the complete value before changing output.
constexpr uint32_t maxCacheEntries{1000000U};
constexpr uint32_t maxCacheString{1048576U};
constexpr uint32_t maxCacheVector{65536U};
constexpr uint32_t cacheMagic{0x44535332U};

template<class Integer>
void write_integer(std::ostream& stream, const Integer value) {
    static_assert(std::is_integral_v<Integer> && !std::is_same_v<Integer, bool>);
    std::array<char, sizeof(Integer)> bytes{};
    static_cast<void>(std::memcpy(bytes.data(), &value, bytes.size()));
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

template<class Integer>
[[nodiscard]] bool read_integer(std::istream& stream, Integer& value) {
    static_assert(std::is_integral_v<Integer> && !std::is_same_v<Integer, bool>);
    std::array<char, sizeof(Integer)> bytes{};
    const auto width = static_cast<std::streamsize>(bytes.size());
    stream.read(bytes.data(), width);
    const bool complete = stream.good() && (stream.gcount() == width);
    if (complete) {
        static_cast<void>(std::memcpy(&value, bytes.data(), bytes.size()));
    }
    return complete;
}

void write_count(std::ostream& stream, const size_t count, const uint32_t maximum) {
    if (count <= maximum) {
        write_integer(stream, static_cast<uint32_t>(count));
    } else {
        stream.setstate(std::ios::failbit);
    }
}

template<class Integer>
void write_cache_vector(std::ostream& stream, const std::vector<Integer>& values) {
    write_count(stream, values.size(), maxCacheVector);
    if (stream.good()) {
        for (const Integer value : values) {
            write_integer(stream, value);
        }
    }
}

template<class Integer>
[[nodiscard]] bool read_cache_vector(std::istream& stream, std::vector<Integer>& values) {
    static_assert(std::is_same_v<Integer, uint32_t> || std::is_same_v<Integer, int32_t>);
    uint32_t count{0U};
    bool valid = read_integer(stream, count) && (count <= maxCacheVector);
    std::vector<Integer> candidate{};
    if (valid) {
        candidate.reserve(count);
        for (uint32_t i{0U}; valid && (i < count); ++i) {
            Integer value{};
            valid = read_integer(stream, value);
            if (valid) {
                candidate.push_back(value);
            }
        }
    }
    if (valid) {
        values.swap(candidate);
    }
    return valid;
}

// [Optimization] Contiguous small vector attribute list instead of std::unordered_map
struct MiniXmlNode {
    std::string tag;
    std::vector<std::pair<std::string, std::string>> attrs;
    std::vector<MiniXmlNode> children;

    std::string attr(std::string_view key, const std::string& def = "") const {
        for (const auto& kv : attrs) {
            if (kv.first == key) { return kv.second; }
        }
        return def;
    }
};

} // namespace

struct CTypeRegistry::Impl {
public:
    explicit Impl(const fs::path& root_or_file_path = ".",
                           bool use_binary_cache = true,
                           CacheValidationMode cache_mode = CacheValidationMode::FINGERPRINT)
        : use_binary_cache_(use_binary_cache && cache_mode != CacheValidationMode::DISABLED),
          cache_mode_(use_binary_cache ? cache_mode : CacheValidationMode::DISABLED)
    {
        types_.reserve(2048);
        short_name_to_fqn_.reserve(2048);
        constants_.reserve(1024);
        short_const_to_val_.reserve(1024);
        enum_value_map_.reserve(4096);

        std::error_code ec;
        if (fs::exists(root_or_file_path, ec)) {
            if (fs::is_regular_file(root_or_file_path, ec)) {
                fs::path abs_f = fs::absolute(root_or_file_path, ec).lexically_normal();
                root_dir_ = abs_f.parent_path();
                initial_target_path_ = abs_f;
            } else {
                root_dir_ = normalize_root_dir(root_or_file_path);
                initial_target_path_ = root_dir_;
            }
        } else {
            root_dir_ = root_or_file_path;
            initial_target_path_ = root_or_file_path;
        }
    }

    // A document can contain multiple types and include other files. Resolve
    // and validate them together before publishing any definitions, file
    // markers or constants. Borrowed frozen descriptors must keep their addresses.
    template<class Loader>
    auto load_checked(const Loader& loader) {
        const std::lock_guard<std::mutex> guard{freeze_mtx_};
        Impl staged{root_dir_, use_binary_cache_, cache_mode_};
        staged.initial_target_path_ = initial_target_path_;
        staged.custom_cache_path_ = custom_cache_path_;
        staged.file_index_built_ = file_index_built_;
        staged.loaded_files_ = loaded_files_;
        staged.file_index_map_ = file_index_map_;
        staged.types_ = types_;
        staged.short_name_to_fqn_ = short_name_to_fqn_;
        staged.constants_ = constants_;
        staged.short_const_to_val_ = short_const_to_val_;
        staged.enum_value_map_ = enum_value_map_;
        staged.own_members_cache_ = own_members_cache_;
        staged.frozen_types_ = frozen_types_;
        const auto result = loader(staged);
        if (!result || staged.parse_failed_ || !staged.members_valid_) {
            return decltype(result){};
        }

        // Node merge preserves the identity of all pre-existing descriptors.
        reset_hashes_locked();
        types_.reserve(staged.types_.size());
        for (auto it = types_.begin(); it != types_.end();) {
            const auto item = staged.types_.find(it->first);
            if (item == staged.types_.end()) {
                it = types_.erase(it);
            } else {
                if (frozen_types_.count(it->first) == 0U) {
                    it->second = std::move(item->second);
                }
                ++it;
            }
        }
        types_.merge(staged.types_);
        root_dir_.swap(staged.root_dir_);
        file_index_built_ = staged.file_index_built_;
        loaded_files_.swap(staged.loaded_files_);
        file_index_map_.swap(staged.file_index_map_);
        short_name_to_fqn_.swap(staged.short_name_to_fqn_);
        constants_.swap(staged.constants_);
        short_const_to_val_.swap(staged.short_const_to_val_);
        enum_value_map_.swap(staged.enum_value_map_);
        inheritance_resolved_.swap(staged.inheritance_resolved_);
        own_members_cache_.swap(staged.own_members_cache_);
        return result;
    }

    void set_use_binary_cache(bool enable) {
        use_binary_cache_ = enable;
        if (!enable) {
            cache_mode_ = CacheValidationMode::DISABLED;
        } else if (cache_mode_ == CacheValidationMode::DISABLED) {
            cache_mode_ = CacheValidationMode::FINGERPRINT;
        }
    }

    void set_cache_validation_mode(CacheValidationMode mode) {
        cache_mode_ = mode;
        use_binary_cache_ = (mode != CacheValidationMode::DISABLED);
    }

    CacheValidationMode get_cache_validation_mode() const noexcept { return cache_mode_; }

    // Optional override for binary cache file location (e.g., local SSD path when schemas live on a VM shared folder)
    void set_cache_file_path(const fs::path& cache_path) { custom_cache_path_ = cache_path; }
    const fs::path& get_cache_file_path() const noexcept { return custom_cache_path_; }

    size_t load() { return load_from_path(initial_target_path_); }

    size_t load_from_path(const fs::path& target_path) {
        std::error_code ec;
        if (!fs::exists(target_path, ec)) { return 0; }

        // 1) Load a single schema file
        if (fs::is_regular_file(target_path, ec)) {
            root_dir_ = fs::absolute(target_path, ec).lexically_normal().parent_path();
            build_directory_file_index(root_dir_);
            is_bulk_loading_ = false;
            bool ok = load_file_internal(target_path);
            resolve_all_inheritance();
            return (ok && valid_array_sizes()) ? 1U : 0U;
        }

        // 2) Batch load directory (fast path + automatic binary schema cache)
        if (fs::is_directory(target_path, ec)) {
            root_dir_ = normalize_root_dir(target_path);
            fs::path cache_file = custom_cache_path_.empty()
                                      ? (root_dir_ / ".dds_type_registry.cache")
                                      : custom_cache_path_;

            // Fast path (TRUST_CACHE): load existing cache immediately with 0 directory scans / 0 stat() calls
            if (use_binary_cache_ && cache_mode_ == CacheValidationMode::TRUST_CACHE) {
                size_t cached_file_cnt = 0;
                if (load_binary_cache(cache_file, cached_file_cnt, 0, 0)) {
                    return cached_file_cnt;
                }
            }

            // Collect schema files + normalized metadata in a single pass
            std::vector<SchemaFileMeta> all_schema_files;
            all_schema_files.reserve(1024);

#ifdef _WIN32
            const int64_t clock_offset_sec = compute_file_clock_to_unix_offset_sec();
#endif
            for (const auto& entry : fs::recursive_directory_iterator(root_dir_, ec)) {
                if (ec) { ec.clear(); continue; }
                const fs::path& p = entry.path();
                // Check extension in-memory first to avoid stat() on subdirectories and non-schema files
                if (!has_schema_extension(p)) { continue; }

                SchemaFileMeta meta;
#ifdef _WIN32
                if (!entry.is_regular_file(ec)) { ec.clear(); continue; }
                uintmax_t fsz = entry.file_size(ec);
                if (ec) { ec.clear(); continue; }
                auto ftime = entry.last_write_time(ec);
                if (ec) { ec.clear(); continue; }
                meta.file_size = static_cast<uint64_t>(fsz);
                meta.mtime_sec = file_time_to_unix_sec(ftime, clock_offset_sec);
#else
                struct stat st{};
                if (::stat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) { continue; }
                meta.file_size = static_cast<uint64_t>(st.st_size);
                meta.mtime_sec = static_cast<int64_t>(st.st_mtime);
#endif
                meta.full_path = p;
                meta.rel_path = p.lexically_relative(root_dir_).generic_string();
                if (meta.rel_path.empty()) { meta.rel_path = p.generic_string(); }
                all_schema_files.push_back(std::move(meta));
            }

            std::sort(all_schema_files.begin(), all_schema_files.end(),
                      [](const SchemaFileMeta& a, const SchemaFileMeta& b) {
                          return a.rel_path < b.rel_path;
                      });

            const uintmax_t fingerprint = compute_schema_fingerprint(all_schema_files);

            // Restore immediately from binary cache if file count & cross-platform fingerprint match
            size_t cached_file_cnt = 0;
            if (use_binary_cache_ &&
                cache_mode_ == CacheValidationMode::FINGERPRINT &&
                !all_schema_files.empty() &&
                load_binary_cache(cache_file, cached_file_cnt, fingerprint, all_schema_files.size())) {
                return cached_file_cnt;
            }

            // [Optimization] Skip recursive <include> file lookups during bulk directory loading
            is_bulk_loading_ = true;
            size_t count = 0;
            for (const auto& meta : all_schema_files) {
                if (load_file_fast_no_resolve(meta.full_path)) { ++count; }
            }
            is_bulk_loading_ = false;

            resolve_all_inheritance();
            if (parse_failed_ || !members_valid_ || !valid_array_sizes()) { return 0U; }

            if (use_binary_cache_ && count > 0) {
                save_binary_cache(cache_file, all_schema_files.size(), fingerprint);
            }
            return count;
        }
        return 0;
    }

    size_t load_all_from_directory() { return load(); }

    bool load_file(const fs::path& file_path) {
        build_directory_file_index(root_dir_);
        is_bulk_loading_ = false;
        bool ok = load_file_internal(file_path);
        resolve_all_inheritance();
        return ok && valid_array_sizes();
    }

    bool load_xml_file(const fs::path& xml_path) { return load_file(xml_path); }
    bool load_idl_file(const fs::path& idl_path) { return load_file(idl_path); }

    bool load_xml_string(std::string_view xml_content) {
        parse_failed_ = false;
        MiniXmlNode root = parse_xml_document(xml_content);
        for (const auto& child : root.children) {
            if (child.tag == "types" || child.tag == "dds") {
                parse_xml_scope(child, "");
            }
        }
        resolve_all_inheritance();
        return (!parse_failed_) && valid_array_sizes();
    }

    bool load_idl_string(std::string_view idl_content, const fs::path& current_file_dir = ".") {
        parse_failed_ = false;
        parse_idl_document(idl_content, current_file_dir);
        resolve_all_inheritance();
        return (!parse_failed_) && valid_array_sizes();
    }

    static std::string extract_short_name(const std::string& fq_name) {
        auto pos = fq_name.rfind("::");
        return (pos != std::string::npos) ? fq_name.substr(pos + 2) : fq_name;
    }

    static std::string extract_scope(const std::string& fq_name) {
        auto pos = fq_name.rfind("::");
        return (pos != std::string::npos) ? fq_name.substr(0, pos) : std::string{};
    }

    TypeDescriptor* get_mutable_type(const std::string& fq_name) {
        if (fq_name.empty()) { return nullptr; }
        std::string norm = normalize_fqn(fq_name);
        auto it = types_.find(norm);
        if (it != types_.end()) { return &it->second; }
        std::string short_target = extract_short_name(norm);
        auto sit = short_name_to_fqn_.find(short_target);
        if (sit != short_name_to_fqn_.end()) {
            auto tit = types_.find(sit->second);
            if (tit != types_.end()) { return &tit->second; }
        }
        return nullptr;
    }

    bool is_type_frozen(const std::string& fq_name) const noexcept {
        const std::lock_guard<std::mutex> guard{freeze_mtx_};
        const auto* const td = get_type(fq_name);
        return td != nullptr && frozen_types_.count(td->fq_name) > 0U;
    }

    void freeze_recursive_locked(const std::string& fq_name, int depth) const {
        if (depth > 32 || fq_name.empty()) { return; }
        const TypeDescriptor* td = get_type(fq_name);
        if (!td) { return; }
        if (!frozen_types_.try_emplace(td->fq_name, 0U).second) { return; }

        if (!td->base_type.empty()) {
            freeze_recursive_locked(td->base_type, depth + 1);
        }
        if (td->category == TypeDescriptor::Category::TYPEDEF) {
            if (!td->typedef_target.non_basic_type_name.empty()) {
                freeze_recursive_locked(td->typedef_target.non_basic_type_name, depth + 1);
            }
        } else if (td->category == TypeDescriptor::Category::UNION) {
            if (!td->union_discriminator.non_basic_type_name.empty()) {
                freeze_recursive_locked(td->union_discriminator.non_basic_type_name, depth + 1);
            }
        }
        for (size_t i = 0; i < td->members.size(); ++i) {
            if (!td->members[i].non_basic_type_name.empty()) {
                freeze_recursive_locked(td->members[i].non_basic_type_name, depth + 1);
            }
            if (i < td->resolved_members.size() && !td->resolved_members[i].non_basic_type_name.empty()) {
                freeze_recursive_locked(td->resolved_members[i].non_basic_type_name, depth + 1);
            }
        }
    }

    bool freeze_type(const std::string& fq_type_name) const {
        const std::lock_guard<std::mutex> guard{freeze_mtx_};
        if (frozen_types_.count(fq_type_name) != 0U) {
            return true;
        }
        const auto* const td = get_type(fq_type_name);
        if (!td) { return false; }
        if (frozen_types_.count(td->fq_name) == 0U) {
            freeze_recursive_locked(td->fq_name, 0);
        }
        return true;
    }

    static void hash_u64(uint64_t& h, uint64_t v) noexcept {
        for (int i = 0; i < 8; ++i) {
            h ^= static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
            h *= 1099511628211ULL;
        }
    }

    static void hash_str(uint64_t& h, const std::string& s) noexcept {
        hash_u64(h, static_cast<uint64_t>(s.size()));
        for (const char c : s) {
            h ^= static_cast<unsigned char>(c);
            h *= 1099511628211ULL;
        }
    }

    void hash_member_recursive(uint64_t& h,
                               const MemberDescriptor& raw_m,
                               const MemberDescriptor& res_m,
                               std::unordered_set<std::string>& active_stack,
                               int depth) const
    {
        hash_str(h, raw_m.name);
        hash_u64(h, static_cast<uint64_t>(res_m.kind));
        hash_u64(h, raw_m.is_key ? 1ULL : 0ULL);
        hash_u64(h, raw_m.is_cond ? 1ULL : 0ULL);
        hash_u64(h, raw_m.is_optional ? 1ULL : 0ULL);
        hash_u64(h, static_cast<uint64_t>(static_cast<int64_t>(res_m.string_max_length)));
        hash_u64(h, static_cast<uint64_t>(static_cast<int64_t>(res_m.sequence_max_length)));
        hash_u64(h, static_cast<uint64_t>(res_m.array_dimensions.size()));
        for (uint32_t d : res_m.array_dimensions) {
            hash_u64(h, static_cast<uint64_t>(d));
        }
        if (res_m.kind == FieldKind::STRUCT || res_m.kind == FieldKind::UNION || res_m.kind == FieldKind::ENUM) {
            const TypeDescriptor* sub_td = get_type(res_m.non_basic_type_name);
            if (sub_td) {
                hash_type_recursive(h, *sub_td, active_stack, depth + 1);
            } else {
                hash_str(h, res_m.non_basic_type_name);
            }
        }
    }

    void hash_type_recursive(uint64_t& h,
                             const TypeDescriptor& td,
                             std::unordered_set<std::string>& active_stack,
                             int depth) const
    {
        if (depth > 32) { return; }
        hash_u64(h, static_cast<uint64_t>(td.category));
        if (!active_stack.insert(td.fq_name).second) {
            hash_str(h, td.fq_name);
            return;
        }
        if (td.category == TypeDescriptor::Category::STRUCT) {
            hash_u64(h, static_cast<uint64_t>(td.members.size()));
            for (size_t i = 0; i < td.members.size(); ++i) {
                MemberDescriptor res = (i < td.resolved_members.size())
                                           ? td.resolved_members[i]
                                           : resolve_typedef(td.members[i]);
                // Preserve the historical hash for every sequential schema.
                if (td.members[i].member_id != i) {
                    hash_u64(h, 0x4D454D4245524944ULL); // MEMBERID
                    hash_u64(h, td.members[i].member_id);
                }
                hash_member_recursive(h, td.members[i], res, active_stack, depth);
            }
        } else if (td.category == TypeDescriptor::Category::UNION) {
            MemberDescriptor disc_res = resolve_typedef(td.union_discriminator);
            hash_u64(h, static_cast<uint64_t>(disc_res.kind));
            hash_u64(h, static_cast<uint64_t>(td.members.size()));
            for (size_t i = 0; i < td.members.size(); ++i) {
                const auto& m = td.members[i];
                hash_u64(h, m.is_default_case ? 1ULL : 0ULL);
                hash_u64(h, static_cast<uint64_t>(m.case_discriminators.size()));
                for (int32_t c : m.case_discriminators) {
                    hash_u64(h, static_cast<uint64_t>(static_cast<int64_t>(c)));
                }
                MemberDescriptor res = (i < td.resolved_members.size())
                                           ? td.resolved_members[i]
                                           : resolve_typedef(m);
                hash_member_recursive(h, m, res, active_stack, depth);
            }
        } else if (td.category == TypeDescriptor::Category::ENUM) {
            hash_u64(h, static_cast<uint64_t>(td.enumerators.size()));
            for (const auto& e : td.enumerators) {
                hash_str(h, e.name);
                hash_u64(h, static_cast<uint64_t>(static_cast<int64_t>(e.value)));
            }
        } else if (td.category == TypeDescriptor::Category::TYPEDEF) {
            MemberDescriptor res = resolve_typedef(td.typedef_target);
            hash_member_recursive(h, td.typedef_target, res, active_stack, depth);
        }
        active_stack.erase(td.fq_name);
    }

    // A frozen definition can still refer to a name resolved by a later
    // document or edit. Invalidate the derived hashes when publishing changes.
    void reset_hashes_locked() {
        for (auto& entry : frozen_types_) {
            entry.second = 0U;
        }
    }

    // A nonzero expected hash requests a conditional freeze. A cached
    // nonzero hash already denotes a frozen type. Never trust a prior match
    // across calls, since loading a dependency invalidates cached hashes.
    uint64_t compute_type_hash(const std::string& fq_type_name, uint64_t freeze_if_matching = 0U) const {
        const std::lock_guard<std::mutex> guard{freeze_mtx_};
        // Exact canonical names dominate typed lookups. Keep the slow path
        // for aliases, newly frozen types and invalidated dependent schemas.
        const auto cached = frozen_types_.find(fq_type_name);
        if ((cached != frozen_types_.end()) && (cached->second != 0U)) {
            return cached->second;
        }
        const auto* const td = get_type(fq_type_name);
        if (!td) { return 0; }
        const auto frozen = frozen_types_.find(td->fq_name);
        if (frozen != frozen_types_.end() && frozen->second != 0U) {
            return frozen->second;
        }
        uint64_t h = 14695981039346656037ULL;
        std::unordered_set<std::string> stack;
        hash_type_recursive(h, *td, stack, 0);
        if (h == 0U) { h = 1U; }
        if (frozen != frozen_types_.end()) {
            frozen->second = h;
        } else if (freeze_if_matching == h) {
            freeze_recursive_locked(td->fq_name, 0);
        }
        return h;
    }

    bool check_editable(const TypeDescriptor* td, const std::string& requested_name, const char* op_name) const {
        if (!td) {
            std::cerr << "  [DSS ERROR] " << op_name << ": type '" << requested_name << "' not found.\n";
            return false;
        }
        if (is_type_frozen(td->fq_name)) {
            std::cerr << "  [DSS ERROR] " << op_name << ": type '" << td->fq_name
                      << "' is frozen (registered to SHM or instantiated) and cannot be modified.\n";
            return false;
        }
        return true;
    }

    static void refresh_indices(TypeDescriptor& td) {
        td.key_member_indices.clear();
        td.cond_member_indices.clear();
        for (size_t i = 0; i < td.members.size(); ++i) {
            if (td.members[i].is_key) { td.key_member_indices.push_back(i); }
            if (td.members[i].is_cond) { td.cond_member_indices.push_back(i); }
        }
    }

    bool create_struct(const std::string& fq_name, const std::string& base_type) {
        std::string norm = normalize_fqn(fq_name);
        if (norm.empty()) { return false; }
        if (types_.count(norm)) {
            std::cerr << "  [DSS ERROR] create_struct: type '" << norm << "' already exists.\n";
            return false;
        }
        TypeDescriptor td;
        td.category = TypeDescriptor::Category::STRUCT;
        td.fq_name = norm;
        td.short_name = extract_short_name(norm);
        if (!base_type.empty()) {
            td.base_type = resolve_type_fqn(base_type, extract_scope(norm));
            const auto* const base = get_type(td.base_type);
            if (!base || (base->category != TypeDescriptor::Category::STRUCT) ||
                    (td.base_type == norm)) { return false; }
        }
        short_name_to_fqn_[td.short_name] = td.fq_name;
        types_[td.fq_name] = std::move(td);
        own_members_cache_[norm] = {};
        resolve_all_inheritance();
        return true;
    }

    bool create_enum(const std::string& fq_name, const std::vector<EnumEnumerator>& enumerators) {
        std::string norm = normalize_fqn(fq_name);
        if (norm.empty()) { return false; }
        if (types_.count(norm)) {
            std::cerr << "  [DSS ERROR] create_enum: type '" << norm << "' already exists.\n";
            return false;
        }
        TypeDescriptor td;
        td.category = TypeDescriptor::Category::ENUM;
        td.fq_name = norm;
        td.short_name = extract_short_name(norm);
        std::string scope = extract_scope(norm);
        td.enumerators = enumerators;
        for (const auto& e : td.enumerators) {
            enum_value_map_[e.name] = e.value;
            enum_value_map_[join_scope(scope, e.name)] = e.value;
            enum_value_map_[norm + "::" + e.name] = e.value;
        }
        short_name_to_fqn_[td.short_name] = td.fq_name;
        types_[td.fq_name] = std::move(td);
        resolve_all_inheritance();
        return true;
    }

    bool add_enumerator(const std::string& fq_enum_name, const std::string& enumerator_name, int32_t value) {
        TypeDescriptor* td = get_mutable_type(fq_enum_name);
        if (!check_editable(td, fq_enum_name, "add_enumerator")) { return false; }
        if (td->category != TypeDescriptor::Category::ENUM || enumerator_name.empty()) { return false; }
        for (const auto& e : td->enumerators) {
            if (e.name == enumerator_name) { return false; }
        }
        const std::lock_guard<std::mutex> guard{freeze_mtx_};
        reset_hashes_locked();
        td->enumerators.push_back(EnumEnumerator{enumerator_name, value});
        std::string scope = extract_scope(td->fq_name);
        enum_value_map_[enumerator_name] = value;
        enum_value_map_[join_scope(scope, enumerator_name)] = value;
        enum_value_map_[td->fq_name + "::" + enumerator_name] = value;
        return true;
    }

    bool create_typedef(const std::string& fq_name, const MemberDescriptor& target) {
        std::string norm = normalize_fqn(fq_name);
        if (norm.empty()) { return false; }
        if (types_.count(norm)) {
            std::cerr << "  [DSS ERROR] create_typedef: type '" << norm << "' already exists.\n";
            return false;
        }
        TypeDescriptor td;
        td.category = TypeDescriptor::Category::TYPEDEF;
        td.fq_name = norm;
        td.short_name = extract_short_name(norm);
        td.typedef_target = target;
        td.typedef_target.name = td.short_name;
        if (!td.typedef_target.non_basic_type_name.empty()) {
            td.typedef_target.non_basic_type_name = resolve_type_fqn(td.typedef_target.non_basic_type_name, extract_scope(norm));
        }
        if (!resolve_typedef(td.typedef_target).valid_array_size()) { return false; }
        short_name_to_fqn_[td.short_name] = td.fq_name;
        types_[td.fq_name] = std::move(td);
        resolve_all_inheritance();
        return true;
    }

    bool remove_type(const std::string& fq_name) {
        TypeDescriptor* td = get_mutable_type(fq_name);
        if (!check_editable(td, fq_name, "remove_type")) { return false; }
        std::string exact_fq = td->fq_name;
        std::string short_n = td->short_name;
        for (const auto& item : types_) {
            if (item.second.base_type == exact_fq) { return false; }
        }
        types_.erase(exact_fq);
        own_members_cache_.erase(exact_fq);
        auto sit = short_name_to_fqn_.find(short_n);
        if (sit != short_name_to_fqn_.end() && sit->second == exact_fq) {
            short_name_to_fqn_.erase(sit);
        }
        resolve_all_inheritance();
        return true;
    }

    // An edit of the base type can invalidate a derived declaration. Keep
    // the original declaration until every descendant has been checked.
    bool apply_members(const TypeDescriptor& td, std::vector<MemberDescriptor> changed) {
        auto& original = own_members_cache_.at(td.fq_name);
        original.swap(changed);
        resolve_all_inheritance();
        if (!members_valid_) {
            original.swap(changed);
            resolve_all_inheritance();
            return false;
        }
        return true;
    }

    bool add_member(const std::string& fq_type_name, const MemberDescriptor& member) {
        TypeDescriptor* td = get_mutable_type(fq_type_name);
        if (!check_editable(td, fq_type_name, "add_member")) { return false; }
        if (td->category != TypeDescriptor::Category::STRUCT) {
            std::cerr << "  [DSS ERROR] add_member: type '" << td->fq_name << "' is not a STRUCT.\n";
            return false;
        }
        if (member.name.empty()) {
            std::cerr << "  [DSS ERROR] add_member: member name must not be empty.\n";
            return false;
        }
        for (const auto& existing : td->members) {
            if (existing.name == member.name) {
                std::cerr << "  [DSS ERROR] add_member: member '" << member.name
                          << "' already exists in '" << td->fq_name << "'.\n";
                return false;
            }
        }
        MemberDescriptor m = member;
        std::string scope = extract_scope(td->fq_name);
        if (!m.non_basic_type_name.empty()) {
            m.non_basic_type_name = resolve_type_fqn(m.non_basic_type_name, scope);
        }
        if (!resolve_typedef(m).valid_array_size()) { return false; }
        auto changed = own_members_cache_.at(td->fq_name);
        changed.push_back(std::move(m));
        return apply_members(*td, std::move(changed));
    }

    bool update_member(const std::string& fq_type_name,
                       const std::string& member_name,
                       const MemberDescriptor& updated_member)
    {
        TypeDescriptor* td = get_mutable_type(fq_type_name);
        if (!check_editable(td, fq_type_name, "update_member")) { return false; }
        if (td->category != TypeDescriptor::Category::STRUCT) { return false; }

        int idx = td->find_member_index(member_name);
        if (idx < 0) {
            std::cerr << "  [DSS ERROR] update_member: member '" << member_name
                      << "' not found in '" << td->fq_name << "'.\n";
            return false;
        }
        MemberDescriptor m = updated_member;
        if (m.name.empty()) { m.name = member_name; }
        if (m.name != member_name) {
            if (td->find_member_index(m.name) >= 0) {
                std::cerr << "  [DSS ERROR] update_member: target member name '" << m.name
                          << "' already exists in '" << td->fq_name << "'.\n";
                return false;
            }
        }
        std::string scope = extract_scope(td->fq_name);
        if (!m.non_basic_type_name.empty()) {
            m.non_basic_type_name = resolve_type_fqn(m.non_basic_type_name, scope);
        }
        if (!resolve_typedef(m).valid_array_size()) { return false; }
        auto changed = own_members_cache_.at(td->fq_name);
        for (auto& decl : changed) {
            if (decl.name == member_name) {
                // A descriptor without an ID updates the other attributes.
                // A copy of the published field preserves its assignment mode.
                if ((m.member_id == invalid_member_id) ||
                        (m.member_id == td->members[static_cast<std::size_t>(idx)].member_id)) {
                    m.member_id = decl.member_id;
                }
                decl = std::move(m);
                return apply_members(*td, std::move(changed));
            }
        }
        return false; // inherited fields are editable at their declaration
    }

    bool remove_member(const std::string& fq_type_name, const std::string& member_name) {
        TypeDescriptor* td = get_mutable_type(fq_type_name);
        if (!check_editable(td, fq_type_name, "remove_member")) { return false; }
        if (td->category != TypeDescriptor::Category::STRUCT) { return false; }

        int idx = td->find_member_index(member_name);
        if (idx < 0) {
            std::cerr << "  [DSS ERROR] remove_member: member '" << member_name
                      << "' not found in '" << td->fq_name << "'.\n";
            return false;
        }
        auto changed = own_members_cache_.at(td->fq_name);
        const auto pos = std::find_if(changed.begin(), changed.end(), [&](const MemberDescriptor& m) {
            return m.name == member_name;
        });
        if (pos == changed.end()) { return false; }
        changed.erase(pos);
        return apply_members(*td, std::move(changed));
    }

    bool set_member_flag(const std::string& fq_type_name,
                         const std::string& member_name,
                         int flag_kind,
                         bool flag_val)
    {
        TypeDescriptor* td = get_mutable_type(fq_type_name);
        if (!check_editable(td, fq_type_name, "set_member_flag")) { return false; }
        if (td->category != TypeDescriptor::Category::STRUCT) { return false; }
        int idx = td->find_member_index(member_name);
        if (idx < 0) {
            std::cerr << "  [DSS ERROR] Member '" << member_name << "' not found in '" << td->fq_name << "'.\n";
            return false;
        }
        auto changed = own_members_cache_.at(td->fq_name);
        for (auto& m : changed) {
            if (m.name != member_name) { continue; }
            if (flag_kind == 0) { m.is_key = flag_val; }
            else if (flag_kind == 1) { m.is_cond = flag_val; }
            else if (flag_kind == 2) { m.is_optional = flag_val; }
            else { return false; }
            return apply_members(*td, std::move(changed));
        }
        return false;
    }

    // [Optimization] O(1) hash lookup for type descriptors
    const TypeDescriptor* get_type(const std::string& fq_name) const {
        if (fq_name.empty()) { return nullptr; }
        const auto exact = types_.find(fq_name);
        if (exact != types_.end()) { return &exact->second; }
        std::string norm = normalize_fqn(fq_name);
        auto it = types_.find(norm);
        if (it != types_.end()) { return &it->second; }

        auto last_colon = norm.rfind("::");
        std::string short_target = (last_colon != std::string::npos) ? norm.substr(last_colon + 2) : norm;
        auto sit = short_name_to_fqn_.find(short_target);
        if (sit != short_name_to_fqn_.end()) {
            auto tit = types_.find(sit->second);
            if (tit != types_.end()) { return &tit->second; }
        }
        return nullptr;
    }

    std::string resolve_type_fqn(const std::string& raw_name, const std::string& current_scope) const {
        std::string norm = normalize_fqn(raw_name);
        if (norm.empty()) { return norm; }
        if (types_.count(norm)) { return norm; }

        std::string scope = current_scope;
        while (!scope.empty()) {
            std::string candidate = scope + "::" + norm;
            if (types_.count(candidate)) { return candidate; }
            auto pos = scope.rfind("::");
            if (pos == std::string::npos) { scope.clear(); }
            else { scope = scope.substr(0, pos); }
        }

        auto last_colon = norm.rfind("::");
        std::string short_target = (last_colon != std::string::npos) ? norm.substr(last_colon + 2) : norm;
        if (auto sit = short_name_to_fqn_.find(short_target); sit != short_name_to_fqn_.end()) {
            return sit->second;
        }
        return norm;
    }

    MemberDescriptor resolve_typedef(const MemberDescriptor& member) const {
        MemberDescriptor resolved = member;
        for (unsigned depth{0U}; (depth < 32U) &&
             ((resolved.kind == FieldKind::UNKNOWN) || !resolved.non_basic_type_name.empty()); ++depth) {
            const TypeDescriptor* td = get_type(resolved.non_basic_type_name);
            if (!td) { break; }

            if (td->category == TypeDescriptor::Category::STRUCT) {
                resolved.kind = FieldKind::STRUCT;
                resolved.non_basic_type_name = td->fq_name;
                break;
            } else if (td->category == TypeDescriptor::Category::UNION) {
                resolved.kind = FieldKind::UNION;
                resolved.non_basic_type_name = td->fq_name;
                break;
            } else if (td->category == TypeDescriptor::Category::ENUM) {
                resolved.kind = FieldKind::ENUM;
                resolved.non_basic_type_name = td->fq_name;
                break;
            } else if (td->category == TypeDescriptor::Category::TYPEDEF) {
                resolved.kind = td->typedef_target.kind;
                resolved.non_basic_type_name = td->typedef_target.non_basic_type_name;
                if (resolved.string_max_length == 0) {
                    resolved.string_max_length = td->typedef_target.string_max_length;
                }
                if (resolved.sequence_max_length == 0) {
                    resolved.sequence_max_length = td->typedef_target.sequence_max_length;
                }
                if (!td->typedef_target.array_dimensions.empty()) {
                    resolved.array_dimensions.insert(
                        resolved.array_dimensions.end(),
                        td->typedef_target.array_dimensions.begin(),
                        td->typedef_target.array_dimensions.end());
                }
                if (resolved.kind != FieldKind::UNKNOWN && resolved.non_basic_type_name.empty()) {
                    break;
                }
            }
        }
        return resolved;
    }

    // A short label can appear in unrelated modules. Prefer the lexical
    // scope of the union to the last short alias entered in the registry.
    int32_t resolve_enum_or_int(const std::string& raw_expr, const std::string& scope) const {
        std::string clean = strip_parens_and_quotes(raw_expr);
        if (clean.empty()) { return 0; }
        if (clean == "true" || clean == "TRUE") { return 1; }
        if (clean == "false" || clean == "FALSE") { return 0; }

        if (::DSS::text::digit(clean[0]) || clean[0] == '-') {
            return safe_stoi(clean).value_or(-1);
        }

        std::string norm = normalize_fqn(clean);
        if (clean.rfind("::", 0U) != 0U) {
            for (auto current = scope; !current.empty(); current = extract_scope(current)) {
                const auto candidate = enum_value_map_.find(join_scope(current, norm));
                if (candidate != enum_value_map_.end()) { return candidate->second; }
            }
        }
        if (auto it = enum_value_map_.find(norm); it != enum_value_map_.end()) {
            return it->second;
        }
        auto last_colon = norm.rfind("::");
        std::string short_enum = (last_colon != std::string::npos) ? norm.substr(last_colon + 2) : norm;
        if (auto it = enum_value_map_.find(short_enum); it != enum_value_map_.end()) {
            return it->second;
        }
        return parse_length(clean, scope);
    }

    const std::unordered_map<std::string, TypeDescriptor>& all_types() const { return types_; }
    const std::unordered_map<std::string, std::string>& all_constants() const { return constants_; }

    // ========================================================================
    // Fast binary schema cache save and load (atomic rename + corruption rollback)
    // ========================================================================
    bool save_binary_cache(const fs::path& cache_path, size_t file_count, uintmax_t fingerprint) const {
        const auto now_ns = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
#ifdef _WIN32
        const int pid = _getpid();
#else
        const int pid = static_cast<int>(getpid());
#endif
        if (!cache_path.parent_path().empty()) {
            std::error_code dir_ec;
            fs::create_directories(cache_path.parent_path(), dir_ec);
        }
        fs::path tmp_path = cache_path;
        tmp_path += "." + std::to_string(pid) + "." + std::to_string(now_ns) + ".tmp";

        {
            std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
            if (!ofs) {
                return false;
            }

            write_integer(ofs, cacheMagic);
            write_integer(ofs, static_cast<uint64_t>(file_count));
            write_integer(ofs, static_cast<uint64_t>(fingerprint));

            // 1. Constants
            write_count(ofs, constants_.size(), maxCacheEntries);
            for (const auto& [k, v] : constants_) {
                write_str(ofs, k);
                write_str(ofs, v);
            }

            // 2. Types
            write_count(ofs, types_.size(), maxCacheEntries);
            for (const auto& [k, td] : types_) {
                uint8_t cat = static_cast<uint8_t>(td.category);
                write_integer(ofs, cat);
                write_str(ofs, td.fq_name);
                write_str(ofs, td.short_name);
                write_str(ofs, td.base_type);

                // Store each declaration once, preserving implicit ID requests.
                // Use resolved bounds even if they came from constant expressions.
                const auto declared = own_members_cache_.find(k);
                const bool is_struct = td.category == TypeDescriptor::Category::STRUCT;
                if (is_struct && ((declared == own_members_cache_.end()) ||
                                  (declared->second.size() > td.members.size()))) {
                    ofs.setstate(std::ios::failbit);
                    break;
                }
                const auto count = is_struct ? declared->second.size() : td.members.size();
                write_count(ofs, count, maxCacheEntries);
                const auto inherited = td.members.size() - count;
                for (std::size_t i{0U}; i < count; ++i) {
                    write_member(ofs, td.members[inherited + i]);
                    if (is_struct) {
                        write_integer(ofs, declared->second[i].member_id);
                    }
                }

                write_member(ofs, td.typedef_target);
                write_member(ofs, td.union_discriminator);

                write_count(ofs, td.enumerators.size(), maxCacheEntries);
                for (const auto& e : td.enumerators) {
                    write_str(ofs, e.name);
                    write_integer(ofs, e.value);
                }
            }
            ofs.flush();
            ofs.close();
            if (!ofs.good()) {
                std::error_code rm_ec;
                static_cast<void>(fs::remove(tmp_path, rm_ec));
                return false;
            }
        }

        std::error_code ren_ec;
        fs::rename(tmp_path, cache_path, ren_ec);
        if (ren_ec) {
            // Leave the old cache in place if replacement fails.
            std::error_code rm_ec;
            static_cast<void>(fs::remove(tmp_path, rm_ec));
        }
        return !ren_ec;
    }

    bool load_binary_cache(const fs::path& cache_path,
                           size_t& out_file_count,
                           uintmax_t expected_fingerprint,
                           size_t expected_file_count = 0)
    {
        std::ifstream ifs(cache_path, std::ios::binary);
        uint32_t magic{0U};
        uint64_t fc{0U};
        uint64_t fp{0U};
        if ((!read_integer(ifs, magic)) || (magic != cacheMagic)) {
            return false;
        }
        if ((!read_integer(ifs, fc)) || (fc == 0U) ||
            ((expected_file_count != 0U) && (fc != expected_file_count))) {
            return false;
        }
        if ((!read_integer(ifs, fp)) ||
            ((expected_fingerprint != 0U) && (fp != expected_fingerprint))) {
            return false;
        }

        // Parse away from the live registry. A short read or allocation
        // failure must not discard preexisting types or publish partial state.
        Impl candidate{root_dir_, false};
        if (!candidate.read_cache_body(ifs)) {
            return false;
        }
        const std::lock_guard<std::mutex> guard{freeze_mtx_};
        if (!frozen_types_.empty()) {
            // Existing instances borrow descriptors from these maps.
            return false;
        }
        types_.swap(candidate.types_);
        short_name_to_fqn_.swap(candidate.short_name_to_fqn_);
        constants_.swap(candidate.constants_);
        short_const_to_val_.swap(candidate.short_const_to_val_);
        enum_value_map_.swap(candidate.enum_value_map_);
        inheritance_resolved_.swap(candidate.inheritance_resolved_);
        own_members_cache_.swap(candidate.own_members_cache_);
        out_file_count = static_cast<size_t>(fc);
        return true;
    }

private:
    bool read_cache_body(std::istream& ifs) {
        uint32_t num_consts = 0;
        if (!read_integer(ifs, num_consts) || num_consts > maxCacheEntries) {
            return false;
        }
        for (uint32_t i = 0; i < num_consts; ++i) {
            std::string k, v;
            if (!read_str_checked(ifs, k)) {
                return false;
            }
            if (!read_str_checked(ifs, v)) {
                return false;
            }
            register_constant(k, v);
        }

        uint32_t num_types = 0;
        if (!read_integer(ifs, num_types) || num_types > maxCacheEntries) {
            return false;
        }
        for (uint32_t i = 0; i < num_types; ++i) {
            TypeDescriptor td;
            uint8_t cat = 0;
            if (!read_integer(ifs, cat) || cat > static_cast<uint8_t>(TypeDescriptor::Category::UNION)) {
                return false;
            }
            td.category = static_cast<TypeDescriptor::Category>(cat);
            if (!read_str_checked(ifs, td.fq_name)) {
                return false;
            }
            if (!read_str_checked(ifs, td.short_name)) {
                return false;
            }
            if (!read_str_checked(ifs, td.base_type)) {
                return false;
            }

            uint32_t num_mem = 0;
            if (!read_integer(ifs, num_mem) || num_mem > maxCacheEntries) {
                return false;
            }
            // Grow only as records are consumed. An invalid count in a short
            // file must not allocate a million default descriptors up front.
            for (uint32_t m = 0U; m < num_mem; ++m) {
                auto& member = td.members.emplace_back();
                if (!read_member_checked(ifs, member)) {
                    return false;
                }
                if (td.category == TypeDescriptor::Category::STRUCT) {
                    if (!read_integer(ifs, member.member_id)) { return false; }
                }
                if (member.is_key) {
                    td.key_member_indices.push_back(m);
                }
                if (member.is_cond) {
                    td.cond_member_indices.push_back(m);
                }
            }

            if (!read_member_checked(ifs, td.typedef_target)) {
                return false;
            }
            if (!read_member_checked(ifs, td.union_discriminator)) {
                return false;
            }

            uint32_t num_enums = 0;
            if (!read_integer(ifs, num_enums) || num_enums > maxCacheEntries) {
                return false;
            }
            for (uint32_t e = 0U; e < num_enums; ++e) {
                auto& enumerator = td.enumerators.emplace_back();
                if (!read_str_checked(ifs, enumerator.name)) {
                    return false;
                }
                if (!read_integer(ifs, enumerator.value)) {
                    return false;
                }
                enum_value_map_[enumerator.name] = enumerator.value;
                enum_value_map_[join_scope(extract_scope(td.fq_name), enumerator.name)] = enumerator.value;
                enum_value_map_[td.fq_name + "::" + enumerator.name] = enumerator.value;
            }

            if (td.fq_name.empty() || (types_.count(td.fq_name) != 0U)) { return false; }
            short_name_to_fqn_[td.short_name] = td.fq_name;
            types_[td.fq_name] = std::move(td);
        }

        if (!ifs.good() || (ifs.peek() != std::char_traits<char>::eof())) {
            return false;
        }

        resolve_all_inheritance();
        return members_valid_ && valid_array_sizes();
    }

    struct SchemaFileMeta {
        fs::path full_path;
        std::string rel_path;
        uint64_t file_size = 0;
        int64_t mtime_sec = 0;
    };

    fs::path root_dir_;
    fs::path initial_target_path_;
    fs::path custom_cache_path_;
    bool use_binary_cache_ = true;
    CacheValidationMode cache_mode_ = CacheValidationMode::FINGERPRINT;
    bool is_bulk_loading_ = false;
    bool file_index_built_ = false;

    std::unordered_set<std::string> loaded_files_;
    std::unordered_map<std::string, fs::path> file_index_map_;

    std::unordered_map<std::string, TypeDescriptor> types_;
    std::unordered_map<std::string, std::string> short_name_to_fqn_;
    std::unordered_map<std::string, std::string> constants_;
    std::unordered_map<std::string, std::string> short_const_to_val_;
    std::unordered_map<std::string, int32_t> enum_value_map_;
    std::unordered_set<std::string> inheritance_resolved_;
    std::unordered_map<std::string, std::vector<MemberDescriptor>> own_members_cache_;
    mutable std::mutex freeze_mtx_;
    // Only frozen names have an entry. Zero denotes an uncached hash.
    mutable std::unordered_map<std::string, std::uint64_t> frozen_types_;
    bool parse_failed_ = false;
    bool members_valid_{true};

    static void write_str(std::ostream& os, const std::string& s) {
        write_count(os, s.size(), maxCacheString);
        if (os.good() && (!s.empty())) {
            os.write(s.data(), static_cast<std::streamsize>(s.size()));
        }
    }

    static fs::path normalize_root_dir(const fs::path& p) {
        std::error_code ec;
        fs::path abs_p = fs::absolute(p, ec).lexically_normal();
        // Strip trailing separator component so lexically_relative() always produces clean relative paths
        if (abs_p.has_relative_path() && abs_p.filename().empty()) {
            abs_p = abs_p.parent_path();
        }
        return abs_p;
    }

    static bool has_schema_extension(const fs::path& p) {
        const std::string ext = p.extension().string();
        if (ext.size() != 4 || ext[0] != '.') { return false; }
        const char c1 = ::DSS::text::lower(ext[1]);
        const char c2 = ::DSS::text::lower(ext[2]);
        const char c3 = ::DSS::text::lower(ext[3]);
        return (c1 == 'x' && c2 == 'm' && c3 == 'l') || (c1 == 'i' && c2 == 'd' && c3 == 'l');
    }

    // Exact integer-second epoch difference between std::filesystem::file_time_type and Unix epoch (1970-01-01 UTC).
    // Uses milliseconds to avoid 64-bit nanosecond overflow on Windows (1601 epoch) and absorbs up to +/-499ms jitter.
    static int64_t compute_file_clock_to_unix_offset_sec() noexcept {
        using namespace std::chrono;
        const auto s_now = system_clock::now();
        const auto f_now = fs::file_time_type::clock::now();
        const int64_t s_ms = duration_cast<milliseconds>(s_now.time_since_epoch()).count();
        const int64_t f_ms = duration_cast<milliseconds>(f_now.time_since_epoch()).count();
        const int64_t diff_ms = s_ms - f_ms;
        return (diff_ms >= 0) ? ((diff_ms + 500) / 1000) : ((diff_ms - 500) / 1000);
    }

    static int64_t file_time_to_unix_sec(fs::file_time_type ftime, int64_t epoch_offset_sec) noexcept {
        using namespace std::chrono;
        // floor<seconds> matches POSIX st_mtime truncation toward -infinity across all OS/compiler epochs
        const int64_t f_sec = floor<seconds>(ftime.time_since_epoch()).count();
        return f_sec + epoch_offset_sec;
    }

    static uintmax_t compute_schema_fingerprint(const std::vector<SchemaFileMeta>& files) noexcept {
        uint64_t h = 14695981039346656037ULL;
        auto mix = [&](uint64_t v) noexcept { h ^= v; h *= 1099511628211ULL; };
        // Reparse directories whose cached descriptors predate scoped IDL
        // members and lexical enum resolution. The binary layout is unchanged.
        constexpr uint64_t parserRevision{1U};
        mix(parserRevision);
        mix(static_cast<uint64_t>(files.size()));
        for (const auto& f : files) {
            for (const char c : f.rel_path) {
                mix(static_cast<unsigned char>(c));
            }
            mix(0xFFULL); // Delimiter prevents path concatenation ambiguity
            mix(f.file_size);
            mix(static_cast<uint64_t>(f.mtime_sec));
        }
        return static_cast<uintmax_t>(h ? h : 1); // Avoid 0 sentinel ("skip check")
    }

    static bool read_str_checked(std::istream& is, std::string& out) {
        uint32_t len{0U};
        if ((!read_integer(is, len)) || (len > maxCacheString)) {
            return false;
        }
        out.resize(len);
        if (len > 0U) {
            is.read(out.data(), static_cast<std::streamsize>(len));
        }
        return is.good();
    }

    static void write_member(std::ostream& os, const MemberDescriptor& m) {
        write_str(os, m.name);
        write_integer(os, static_cast<uint8_t>(m.kind));
        write_str(os, m.non_basic_type_name);
        const uint32_t flags = (m.is_key ? 1U : 0U) | (m.is_cond ? 2U : 0U) |
                               (m.is_optional ? 4U : 0U) | (m.is_default_case ? 8U : 0U);
        write_integer(os, static_cast<uint8_t>(flags));
        write_integer(os, m.string_max_length);
        write_integer(os, m.sequence_max_length);
        if (!m.valid_array_size()) {
            os.setstate(std::ios::failbit);
        }
        write_cache_vector(os, m.array_dimensions);
        write_cache_vector(os, m.case_discriminators);
    }

    static bool read_member_checked(std::istream& is, MemberDescriptor& m) {
        uint8_t kind{0U};
        uint8_t flags{0U};
        if (!read_str_checked(is, m.name)) {
            return false;
        }
        if ((!read_integer(is, kind)) || (kind > static_cast<uint8_t>(FieldKind::UNKNOWN))) {
            return false;
        }
        if (!read_str_checked(is, m.non_basic_type_name)) {
            return false;
        }
        if ((!read_integer(is, flags)) || (flags > 15U)) {
            return false;
        }
        m.kind = static_cast<FieldKind>(kind);
        m.is_key = (flags & 1U) != 0U;
        m.is_cond = (flags & 2U) != 0U;
        m.is_optional = (flags & 4U) != 0U;
        m.is_default_case = (flags & 8U) != 0U;
        if (!read_integer(is, m.string_max_length)) {
            return false;
        }
        if (!read_integer(is, m.sequence_max_length)) {
            return false;
        }
        if ((!read_cache_vector(is, m.array_dimensions)) || (!m.valid_array_size())) {
            return false;
        }
        return read_cache_vector(is, m.case_discriminators);
    }

    void register_constant(const std::string& fq_cname, const std::string& cval) {
        constants_[fq_cname] = cval;
        auto last_colon = fq_cname.rfind("::");
        if (last_colon != std::string::npos) {
            short_const_to_val_[fq_cname.substr(last_colon + 2)] = cval;
        } else {
            short_const_to_val_[fq_cname] = cval;
        }
    }

    void build_directory_file_index(const fs::path& base_dir) {
        if (file_index_built_) { return; }
        file_index_built_ = true;
        std::error_code ec;
        if (!fs::exists(base_dir, ec) || !fs::is_directory(base_dir, ec)) { return; }

        for (const auto& entry : fs::recursive_directory_iterator(base_dir, ec)) {
            if (ec) { ec.clear(); continue; }
            if (entry.is_regular_file(ec)) {
                file_index_map_[entry.path().filename().string()] = entry.path();
            }
        }
    }

    static std::string to_lower(std::string s) {
        for (char& c : s) { c = ::DSS::text::lower(c); }
        return s;
    }

    static std::string trim(std::string_view sv) {
        size_t s = 0, e = sv.size();
        while (s < e && ::DSS::text::space(sv[s])) { ++s; }
        while (e > s && ::DSS::text::space(sv[e - 1])) { --e; }
        return std::string(sv.substr(s, e - s));
    }

    static std::string strip_parens_and_quotes(std::string s) {
        s = trim(s);
        while (s.size() >= 2 &&
               ((s.front() == '(' && s.back() == ')') ||
                (s.front() == '"' && s.back() == '"') ||
                (s.front() == '\'' && s.back() == '\''))) {
            s = trim(s.substr(1, s.size() - 2));
        }
        return s;
    }

    // [Optimization] Single-allocation file read instead of std::stringstream
    static bool read_file_fast(const fs::path& p, std::string& out_content) {
        std::ifstream ifs(p, std::ios::in | std::ios::binary | std::ios::ate);
        if (!ifs) { return false; }
        auto sz = ifs.tellg();
        if (sz <= 0) { out_content.clear(); return true; }
        out_content.resize(static_cast<size_t>(sz));
        ifs.seekg(0, std::ios::beg);
        ifs.read(&out_content[0], sz);
        return true;
    }

    bool load_file_fast_no_resolve(const fs::path& exact_path) {
        std::string path_key = exact_path.string();
        if (!loaded_files_.insert(path_key).second) { return true; }

        std::string content;
        if (!read_file_fast(exact_path, content)) { return false; }

        std::string ext = to_lower(exact_path.extension().string());
        if (ext == ".idl") {
            parse_idl_document(content, exact_path.parent_path());
        } else {
            MiniXmlNode root = parse_xml_document(content);
            for (const auto& child : root.children) {
                if (child.tag == "types" || child.tag == "dds") {
                    parse_xml_scope(child, "", exact_path.parent_path());
                }
            }
        }
        return true;
    }

    bool load_file_internal(const fs::path& file_path, const fs::path& caller_dir = {}) {
        // Skip redundant <include> resolution during bulk directory loading
        if (is_bulk_loading_) { return true; }

        // load_file_fast_no_resolve deduplicates resolved paths, including
        // cyclic includes. Distinct modules may use the same basename.
        const auto resolved = resolve_path(file_path, caller_dir);
        return !resolved.empty() && load_file_fast_no_resolve(resolved);
    }

    fs::path resolve_path(const fs::path& p, const fs::path& caller_dir = {}) const {
        // An explicit path and a file relative to the including schema
        // take precedence over the recursive basename index.
        std::error_code ec;
        if (p.is_absolute()) {
            return fs::is_regular_file(p, ec) ? p.lexically_normal() : fs::path{};
        }
        if (!caller_dir.empty() && fs::is_regular_file(caller_dir / p, ec)) {
            return fs::absolute(caller_dir / p, ec).lexically_normal();
        }
        if (caller_dir.empty() && fs::is_regular_file(p, ec)) {
            return fs::absolute(p, ec).lexically_normal();
        }
        if (fs::is_regular_file(root_dir_ / p, ec)) {
            return fs::absolute(root_dir_ / p, ec).lexically_normal();
        }
        if (!caller_dir.empty() && fs::is_regular_file(p, ec)) {
            return fs::absolute(p, ec).lexically_normal();
        }

        std::string flat_name = p.string();
        std::replace(flat_name.begin(), flat_name.end(), '/', '_');
        std::replace(flat_name.begin(), flat_name.end(), '\\', '_');
        fs::path cur = caller_dir.empty() ? root_dir_ : caller_dir;
        for (int i = 0; i < 6 && !cur.empty(); ++i) {
            if (fs::exists(cur / p, ec) && fs::is_regular_file(cur / p, ec)) {
                return fs::absolute(cur / p, ec).lexically_normal();
            }
            if (fs::exists(cur / flat_name, ec) && fs::is_regular_file(cur / flat_name, ec)) {
                return fs::absolute(cur / flat_name, ec).lexically_normal();
            }
            if (cur == cur.parent_path()) { break; }
            cur = cur.parent_path();
        }
        if (auto it = file_index_map_.find(flat_name); it != file_index_map_.end()) {
            return it->second;
        }
        if (auto it = file_index_map_.find(p.filename().string()); it != file_index_map_.end()) {
            return it->second;
        }
        return {};
    }

    static std::string normalize_fqn(std::string name) {
        name = strip_parens_and_quotes(name);
        if (name.rfind("::", 0) == 0) { return name.substr(2); }
        return name;
    }

    static std::string join_scope(const std::string& scope, const std::string& name) {
        if (name.empty()) { return scope; }
        return scope.empty() ? name : (scope + "::" + name);
    }

    static std::string decode_xml_entities(std::string_view sv) {
        if (sv.find('&') == std::string_view::npos) { return std::string(sv); }
        std::string out;
        out.reserve(sv.size());
        for (size_t i = 0; i < sv.size(); ++i) {
            if (sv[i] == '&') {
                if (sv.substr(i, 6) == "&quot;") { out.push_back('"'); i += 5; continue; }
                if (sv.substr(i, 6) == "&apos;") { out.push_back('\''); i += 5; continue; }
                if (sv.substr(i, 4) == "&lt;")   { out.push_back('<'); i += 3; continue; }
                if (sv.substr(i, 4) == "&gt;")   { out.push_back('>'); i += 3; continue; }
                if (sv.substr(i, 5) == "&amp;")  { out.push_back('&'); i += 4; continue; }
            }
            out.push_back(sv[i]);
        }
        return out;
    }

    MiniXmlNode parse_xml_document(std::string_view src) {
        MiniXmlNode root{"root", {}, {}};
        std::vector<MiniXmlNode*> stack = {&root};
        stack.reserve(16);
        size_t pos = 0;

        while (pos < src.size()) {
            size_t lt = src.find('<', pos);
            if (lt == std::string_view::npos) { break; }
            pos = lt + 1;
            if (pos >= src.size()) { break; }

            if (src.substr(pos, 3) == "!--") {
                size_t end_comment = src.find("-->", pos + 3);
                pos = (end_comment == std::string_view::npos) ? src.size() : end_comment + 3;
                continue;
            }
            if (src[pos] == '?' || src[pos] == '!') {
                size_t gt = src.find('>', pos);
                pos = (gt == std::string_view::npos) ? src.size() : gt + 1;
                continue;
            }
            if (src[pos] == '/') {
                size_t gt = src.find('>', pos);
                if (stack.size() > 1) { stack.pop_back(); }
                pos = (gt == std::string_view::npos) ? src.size() : gt + 1;
                continue;
            }

            size_t gt = pos;
            bool in_quote = false;
            char quote_char = 0;
            while (gt < src.size()) {
                if (in_quote) {
                    if (src[gt] == quote_char) { in_quote = false; }
                } else {
                    if (src[gt] == '"' || src[gt] == '\'') {
                        in_quote = true;
                        quote_char = src[gt];
                    } else if (src[gt] == '>') {
                        break;
                    }
                }
                ++gt;
            }
            if (gt >= src.size()) { parse_failed_ = true; break; }

            bool self_closing = (gt > pos && src[gt - 1] == '/');
            std::string_view tag_content = src.substr(pos, (self_closing ? gt - 1 : gt) - pos);

            MiniXmlNode node = parse_xml_tag_header(tag_content);
            stack.back()->children.push_back(std::move(node));
            if (!self_closing) {
                stack.push_back(&stack.back()->children.back());
            }
            pos = gt + 1;
        }
        return root;
    }

    MiniXmlNode parse_xml_tag_header(std::string_view content) {
        MiniXmlNode node;
        size_t i = 0;
        while (i < content.size() && ::DSS::text::space(content[i])) { ++i; }
        size_t name_start = i;
        while (i < content.size() && !::DSS::text::space(content[i]) && content[i] != '/') { ++i; }
        node.tag = std::string(content.substr(name_start, i - name_start));
        if (auto colon = node.tag.find(':'); colon != std::string::npos) {
            node.tag = node.tag.substr(colon + 1);
        }

        node.attrs.reserve(4);
        while (i < content.size()) {
            while (i < content.size() && ::DSS::text::space(content[i])) { ++i; }
            if (i >= content.size()) { break; }

            size_t eq = content.find('=', i);
            if (eq == std::string_view::npos) { parse_failed_ = true; break; }
            std::string key(content.substr(i, eq - i));
            while (!key.empty() && ::DSS::text::space(key.back())) { key.pop_back(); }

            i = eq + 1;
            while (i < content.size() && ::DSS::text::space(content[i])) { ++i; }
            if (i < content.size() && (content[i] == '"' || content[i] == '\'')) {
                char quote = content[i++];
                size_t val_end = content.find(quote, i);
                if (val_end == std::string_view::npos) { parse_failed_ = true; break; }
                node.attrs.emplace_back(std::move(key), decode_xml_entities(content.substr(i, val_end - i)));
                i = val_end + 1;
            } else {
                // Unquoted attributes must not silently turn an explicit ID
                // into a sequential ID.
                parse_failed_ = true;
                break;
            }
        }
        return node;
    }

    void parse_xml_scope(const MiniXmlNode& node, const std::string& current_scope, const fs::path& caller_dir = {}) {
        if ((node.tag == "module") && !xml_id_policy(node, nullptr)) {
            parse_failed_ = true;
            return;
        }
        for (const auto& child : node.children) {
            if (child.tag == "types") {
                parse_xml_scope(child, current_scope, caller_dir);
            } else if (child.tag == "include") {
                if (!is_bulk_loading_) {
                    std::string file = child.attr("file");
                    if (!file.empty()) { load_file_internal(file, caller_dir); }
                }
            } else if (child.tag == "module") {
                parse_xml_scope(child, join_scope(current_scope, child.attr("name")), caller_dir);
            } else if (child.tag == "const") {
                std::string cname = join_scope(current_scope, child.attr("name"));
                if (constants_.find(cname) == constants_.end()) {
                    std::string cval = strip_parens_and_quotes(child.attr("value"));
                    register_constant(cname, cval);
                }
            } else if (child.tag == "struct" || child.tag == "valuetype") {
                parse_xml_struct(child, current_scope);
            } else if (child.tag == "union") {
                parse_xml_union(child, current_scope);
            } else if (child.tag == "typedef") {
                parse_xml_typedef(child, current_scope);
            } else if (child.tag == "enum") {
                parse_xml_enum(child, current_scope);
            }
        }
    }

    static bool parse_requested_id(std::string_view value, std::uint32_t& id) noexcept {
        if ((id != invalid_member_id) || value.empty()) { return false; }
        int radix{10};
        if ((value.size() > 2U) && (value[0] == '0') &&
                ((value[1] == 'x') || (value[1] == 'X'))) {
            radix = 16;
            value.remove_prefix(2U);
        }
        std::uint32_t parsed{0U};
        const auto* const end = value.data() + value.size();
        const auto result = std::from_chars(value.data(), end, parsed, radix);
        if ((result.ec != std::errc{}) || (result.ptr != end) || (parsed > max_member_id)) {
            return false;
        }
        id = parsed;
        return true;
    }

    static bool xml_id_policy(const MiniXmlNode& node, std::uint32_t* id) {
        const auto allowed = [id](const std::string& name, const std::string& value) {
            const auto key = to_lower(normalize_fqn(name));
            if ((key == "id") || (key == "idl::id") || (key == "builtin::id")) {
                if (id == nullptr) { return false; }
                return parse_requested_id(trim(value), *id);
            }
            if ((key == "autoid") || (key == "idl::autoid")) {
                return to_lower(trim(value)) == "sequential";
            }
            return (key != "hashid") && (key != "idl::hashid") && (key != "builtin::hashid");
        };
        for (const auto& attribute : node.attrs) {
            if (!allowed(attribute.first, attribute.second)) { return false; }
        }
        for (const auto& child : node.children) {
            if ((child.tag == "annotate") || (child.tag == "annotation")) {
                if (!allowed(child.attr("name"), child.attr("value"))) { return false; }
            }
        }
        return true;
    }

    void parse_xml_struct(const MiniXmlNode& node, const std::string& scope) {
        std::string short_name = node.attr("name");
        if (short_name.empty()) { return; }
        std::string fq_name = join_scope(scope, short_name);

        if (is_type_frozen(fq_name)) {
            std::cerr << "  [DSS ERROR] Cannot redefine frozen XML struct '" << fq_name << "'\n";
            parse_failed_ = true;
            return;
        }
        if (!xml_id_policy(node, nullptr)) {
            parse_failed_ = true;
            return;
        }

        TypeDescriptor td;
        td.category = TypeDescriptor::Category::STRUCT;
        td.short_name = short_name;
        td.fq_name = fq_name;
        td.base_type = normalize_fqn(node.attr("baseType"));

        td.members.reserve(node.children.size());
        for (const auto& child : node.children) {
            if (child.tag == "member") {
                MemberDescriptor mem = parse_xml_member(child, scope);
                if (!xml_id_policy(child, &mem.member_id)) {
                    parse_failed_ = true;
                    return;
                }
                size_t idx = td.members.size();
                if (mem.is_key) { td.key_member_indices.push_back(idx); }
                if (mem.is_cond) { td.cond_member_indices.push_back(idx); }
                td.members.push_back(std::move(mem));
            }
        }
        own_members_cache_.erase(td.fq_name);
        short_name_to_fqn_[td.short_name] = td.fq_name;
        types_[td.fq_name] = std::move(td);
    }

    void parse_xml_union(const MiniXmlNode& node, const std::string& scope) {
        std::string short_name = node.attr("name");
        if (short_name.empty()) { return; }
        std::string fq_name = join_scope(scope, short_name);

        if (auto it = types_.find(fq_name); it != types_.end() && !it->second.members.empty()) {
            return;
        }

        TypeDescriptor td;
        td.category = TypeDescriptor::Category::UNION;
        td.short_name = short_name;
        td.fq_name = fq_name;
        td.union_discriminator.name = "_d";
        td.union_discriminator.kind = FieldKind::INT32;

        for (const auto& child : node.children) {
            if (child.tag == "discriminator") {
                td.union_discriminator = parse_xml_member(child, scope);
                td.union_discriminator.name = "_d";
            } else if (child.tag == "case") {
                std::vector<std::string> raw_discs;
                bool is_def = false;
                for (const auto& cchild : child.children) {
                    if (cchild.tag == "caseDiscriminator") {
                        std::string v = strip_parens_and_quotes(cchild.attr("value"));
                        if (to_lower(v) == "default") { is_def = true; }
                        else { raw_discs.push_back(v); }
                    } else if (cchild.tag == "member") {
                        MemberDescriptor mem = parse_xml_member(cchild, scope);
                        mem.raw_case_discriminators = raw_discs;
                        mem.is_default_case = is_def;
                        td.members.push_back(std::move(mem));
                    }
                }
            }
        }
        short_name_to_fqn_[td.short_name] = td.fq_name;
        types_[td.fq_name] = std::move(td);
    }

    void parse_xml_typedef(const MiniXmlNode& node, const std::string& scope) {
        std::string short_name = node.attr("name");
        if (short_name.empty()) { return; }
        std::string fq_name = join_scope(scope, short_name);
        if (types_.find(fq_name) != types_.end()) { return; }

        TypeDescriptor td;
        td.category = TypeDescriptor::Category::TYPEDEF;
        td.short_name = std::move(short_name);
        td.fq_name = std::move(fq_name);
        td.typedef_target = parse_xml_member(node, scope);
        short_name_to_fqn_[td.short_name] = td.fq_name;
        types_[td.fq_name] = std::move(td);
    }

    bool append_enumerator(TypeDescriptor& td, const std::string& scope, const std::string& name,
                           const std::optional<std::string>& expression) {
        int32_t value{0};
        if (expression.has_value()) {
            const auto parsed = parse_integer(*expression, scope, true);
            if (!parsed.has_value()) { return false; }
            value = *parsed;
        } else if (!td.enumerators.empty()) {
            // INT32_MAX is valid as a final value or before an explicit reset.
            const int32_t previous = td.enumerators.back().value;
            if (previous == std::numeric_limits<int32_t>::max()) { return false; }
            value = previous + 1;
        }
        enum_value_map_[name] = value;
        enum_value_map_[join_scope(scope, name)] = value;
        enum_value_map_[td.fq_name + "::" + name] = value;
        td.enumerators.push_back(EnumEnumerator{name, value});
        return true;
    }

    void parse_xml_enum(const MiniXmlNode& node, const std::string& scope) {
        std::string short_name = node.attr("name");
        if (short_name.empty()) { return; }
        std::string fq_name = join_scope(scope, short_name);
        if (types_.find(fq_name) != types_.end()) { return; }

        TypeDescriptor td;
        td.category = TypeDescriptor::Category::ENUM;
        td.short_name = std::move(short_name);
        td.fq_name = std::move(fq_name);

        td.enumerators.reserve(node.children.size());
        for (const auto& child : node.children) {
            if (child.tag == "enumerator") {
                std::optional<std::string> expression;
                for (const auto& attribute : child.attrs) {
                    if (attribute.first == "value") {
                        expression = attribute.second;
                        break;
                    }
                }
                if (!append_enumerator(td, scope, child.attr("name"), expression)) {
                    parse_failed_ = true;
                    return;
                }
            }
        }
        short_name_to_fqn_[td.short_name] = td.fq_name;
        types_[td.fq_name] = std::move(td);
    }

    MemberDescriptor parse_xml_member(const MiniXmlNode& node, const std::string& scope) const {
        MemberDescriptor m;
        m.name = node.attr("name");
        m.kind = map_primitive_type(node.attr("type"));
        m.non_basic_type_name = normalize_fqn(node.attr("nonBasicTypeName"));

        std::string key_attr = to_lower(node.attr("key"));
        m.is_key = (key_attr == "true" || key_attr == "1");

        std::string opt_attr = to_lower(node.attr("optional"));
        m.is_optional = (opt_attr == "true" || opt_attr == "1");

        if (std::string smax = node.attr("stringMaxLength"); !smax.empty()) {
            m.raw_string_max_length = smax;
            m.string_max_length = parse_length(smax, scope);
        }
        if (std::string seqmax = node.attr("sequenceMaxLength"); !seqmax.empty()) {
            m.raw_sequence_max_length = seqmax;
            m.sequence_max_length = parse_length(seqmax, scope);
        }
        if (std::string arr_dim = node.attr("arrayDimensions"); !arr_dim.empty()) {
            m.raw_array_dimensions = arr_dim;
            parse_array_dims(arr_dim, scope, m.array_dimensions);
        }

        for (const auto& child : node.children) {
            if (child.tag == "annotate" || child.tag == "annotation") {
                std::string anno_name = to_lower(normalize_fqn(child.attr("name")));
                if (anno_name == "cond" || anno_name == "dss::cond") { m.is_cond = true; }
                else if (anno_name == "key" || anno_name == "idl::key" || anno_name == "builtin::key") { m.is_key = true; }
                else if (anno_name == "optional" || anno_name == "idl::optional") { m.is_optional = true; }
            }
        }
        return m;
    }

    static std::string extract_comment_annotations(std::string_view comment_body) {
        std::string s = trim(comment_body);
        if (s.empty() || s[0] != '@') { return {}; }

        std::string out;
        size_t p = 0;
        while (p < s.size()) {
            while (p < s.size() && (::DSS::text::space(s[p]) || s[p] == '/')) { ++p; }
            if (p >= s.size() || s[p] != '@') { break; }

            size_t start = p++;
            while (p < s.size() && (::DSS::text::alphanumeric(s[p]) || s[p] == '_' || s[p] == ':')) {
                ++p;
            }
            if (p == start + 1) { break; } // '@' with no identifier

            while (p < s.size() && ::DSS::text::space(s[p])) { ++p; }
            if (p < s.size() && s[p] == '(') {
                int depth = 1;
                ++p;
                while (p < s.size() && depth > 0) {
                    if (s[p] == '(') { ++depth; }
                    else if (s[p] == ')') { --depth; }
                    ++p;
                }
            }
            if (!out.empty()) { out.push_back(' '); }
            out.append(s.substr(start, p - start));
        }
        return out;
    }

    static void append_or_attach_idl_annotation(std::string& clean, const std::string& extracted) {
        // Check if the current line in `clean` ends with ';'.
        // If so, this comment annotation (e.g., `long aaa; //@key`) belongs to the member on the same line,
        // so we insert it right before the ';' instead of after ';'.
        size_t scan = clean.size();
        while (scan > 0 && (clean[scan - 1] == ' ' || clean[scan - 1] == '\t' || clean[scan - 1] == '\r')) {
            --scan;
        }
        if (scan > 0 && clean[scan - 1] == ';') {
            clean.insert(scan - 1, " " + extracted + " ");
        } else {
            clean += " " + extracted + " ";
        }
    }

    void parse_idl_document(std::string_view src, const fs::path& caller_dir) {
        std::string clean;
        clean.reserve(src.size());

        size_t i = 0;
        while (i < src.size()) {
            if (i + 1 < src.size() && src[i] == '/' && src[i + 1] == '/') {
                size_t line_end = src.find('\n', i + 2);
                std::string_view comment_body = src.substr(i + 2, (line_end == std::string_view::npos ? src.size() : line_end) - (i + 2));
                std::string extracted = extract_comment_annotations(comment_body);
                if (!extracted.empty()) {
                    append_or_attach_idl_annotation(clean, extracted);
                }
                if (line_end != std::string_view::npos) { clean.push_back('\n'); }
                i = (line_end == std::string_view::npos) ? src.size() : line_end + 1;
                continue;
            }
            if (i + 1 < src.size() && src[i] == '/' && src[i + 1] == '*') {
                size_t end_c = src.find("*/", i + 2);
                std::string_view comment_body = src.substr(i + 2, (end_c == std::string_view::npos ? src.size() : end_c) - (i + 2));
                if (comment_body.find('\n') == std::string_view::npos) {
                    std::string extracted = extract_comment_annotations(comment_body);
                    if (!extracted.empty()) {
                        append_or_attach_idl_annotation(clean, extracted);
                    }
                }
                i = (end_c == std::string_view::npos) ? src.size() : end_c + 2;
                continue;
            }
            if (src[i] == '#') {
                size_t line_end = src.find('\n', i + 1);
                if (!is_bulk_loading_) {
                    std::string line = trim(src.substr(i + 1, (line_end == std::string_view::npos ? src.size() : line_end) - (i + 1)));
                    if (line.rfind("include", 0) == 0) {
                        size_t q1 = line.find_first_of("\"<");
                        size_t q2 = line.find_first_of("\">", q1 == std::string::npos ? 0 : q1 + 1);
                        if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1) {
                            std::string inc_file = line.substr(q1 + 1, q2 - q1 - 1);
                            load_file_internal(inc_file, caller_dir);
                        }
                    }
                }
                i = (line_end == std::string_view::npos) ? src.size() : line_end + 1;
                continue;
            }
            clean.push_back(src[i++]);
        }

        std::vector<std::string> tokens = tokenize_idl(clean);
        size_t pos = 0;
        parse_idl_scope(tokens, pos, "");
    }

    static std::vector<std::string> tokenize_idl(std::string_view s) {
        std::vector<std::string> tokens;
        size_t i = 0;
        while (i < s.size()) {
            if (::DSS::text::space(s[i])) { ++i; continue; }

            if (s[i] == '"') {
                size_t start = i++;
                while (i < s.size() && s[i] != '"') {
                    if (s[i] == '\\' && i + 1 < s.size()) { ++i; }
                    ++i;
                }
                if (i < s.size()) { ++i; }
                tokens.emplace_back(s.substr(start, i - start));
                continue;
            }

            if (i + 1 < s.size() && s[i] == ':' && s[i + 1] == ':') {
                tokens.emplace_back("::");
                i += 2;
                continue;
            }

            if (std::string_view("{};,:<>()[]=@").find(s[i]) != std::string_view::npos) {
                tokens.emplace_back(1, s[i++]);
                continue;
            }

            size_t start = i;
            while (i < s.size() && !::DSS::text::space(s[i]) &&
                   std::string_view("{};,:<>()[]=@\"").find(s[i]) == std::string_view::npos) {
                ++i;
            }
            tokens.emplace_back(s.substr(start, i - start));
        }

        std::vector<std::string> merged;
        merged.reserve(tokens.size());
        for (size_t k = 0; k < tokens.size(); ++k) {
            if (tokens[k] == "::") {
                if (!merged.empty() && k + 1 < tokens.size() && is_ident(merged.back()) &&
                    is_ident(tokens[k + 1]) && !starts_scoped_name(merged)) {
                    merged.back() += "::" + tokens[++k];
                } else if (k + 1 < tokens.size() && is_ident(tokens[k + 1])) {
                    merged.push_back(tokens[++k]);
                }
            } else {
                merged.push_back(tokens[k]);
            }
        }
        return merged;
    }

    static bool is_ident(const std::string& t) {
        if (t.empty()) { return false; }
        char c = t[0];
        return ::DSS::text::alphanumeric(c) || c == '_';
    }

    static std::string annotation_name(const std::string& token) {
        auto name = to_lower(normalize_fqn(token));
        if ((name.rfind("idl::", 0U) == 0U) || (name.rfind("builtin::", 0U) == 0U)) {
            return extract_short_name(name);
        }
        return name;
    }

    // In "@key ::Common::Id id" the scope separator begins the type,
    // whereas in "@IDL::key" it belongs to the annotation itself.
    static bool starts_scoped_name(const std::vector<std::string>& tokens) {
        const auto& previous{tokens.back()};
        if ((previous == "typedef") || (previous == "const") ||
            (previous == "case") || (previous == "optional")) {
            return true;
        }
        if ((tokens.size() < 2U) || (tokens.at(tokens.size() - 2U) != "@")) {
            return false;
        }
        const auto name{annotation_name(previous)};
        return (name == "key") || (name == "optional") || (name == "cond") || (name == "dss::cond");
    }

    // Called with pos immediately after '@'. Unknown annotations retain
    // their prior balanced-argument handling. Do not guess hashed IDs.
    bool parse_annotation(const std::vector<std::string>& tokens, std::size_t& pos,
                          MemberDescriptor* member) {
        if (pos >= tokens.size()) { return false; }
        const auto name = annotation_name(tokens[pos++]);
        if (name == "hashid") { return false; }
        std::string_view argument;
        const bool has_args = (pos < tokens.size()) && (tokens[pos] == "(");
        if (has_args) {
            ++pos;
            auto first = pos;
            std::size_t depth{1U};
            while ((pos < tokens.size()) && (depth > 0U)) {
                if (tokens[pos] == "(") { ++depth; }
                else if (tokens[pos] == ")") { --depth; }
                ++pos;
            }
            if (depth != 0U) { return false; }
            const auto last = pos - 1U;
            if (((last - first) == 3U) && (tokens[first] == "value") && (tokens[first + 1U] == "=")) {
                first += 2U;
            }
            if ((last - first) == 1U) { argument = tokens[first]; }
        }
        if (name == "autoid") {
            return to_lower(std::string(argument)) == "sequential";
        }
        if (name == "id") {
            if (member == nullptr) { return false; }
            return parse_requested_id(argument, member->member_id);
        }
        if (member != nullptr) {
            const bool enabled = !has_args || ((argument != "false") && (argument != "FALSE") && (argument != "0"));
            if (name == "key") { member->is_key = enabled; }
            else if ((name == "cond") || (name == "dss::cond")) { member->is_cond = enabled; }
            else if (name == "optional") { member->is_optional = enabled; }
        }
        return true;
    }

    void parse_idl_scope(const std::vector<std::string>& tok, size_t& pos, const std::string& scope) {
        while (pos < tok.size()) {
            if (tok[pos] == "}") { ++pos; return; }
            if (tok[pos] == ";") { ++pos; continue; }

            if (tok[pos] == "@") {
                ++pos;
                if (pos < tok.size() && tok[pos] == "annotation") {
                    while (pos < tok.size() && tok[pos] != "}") { ++pos; }
                    if (pos < tok.size()) { ++pos; }
                    continue;
                }
                if (!parse_annotation(tok, pos, nullptr)) { parse_failed_ = true; return; }
                continue;
            }

            if (tok[pos] == "module") {
                ++pos;
                if (pos >= tok.size()) { break; }
                std::string mod_name = tok[pos++];
                if (pos < tok.size() && tok[pos] == "{") {
                    ++pos;
                    parse_idl_scope(tok, pos, join_scope(scope, mod_name));
                }
            } else if (tok[pos] == "const") {
                ++pos;
                std::string eq_name, eq_val;
                while (pos < tok.size() && tok[pos] != "=" && tok[pos] != ";") {
                    eq_name = tok[pos++];
                }
                if (pos < tok.size() && tok[pos] == "=") {
                    ++pos;
                    while (pos < tok.size() && tok[pos] != ";") {
                        eq_val += tok[pos++];
                    }
                }
                eq_val = strip_parens_and_quotes(eq_val);
                if (!eq_name.empty()) {
                    register_constant(join_scope(scope, eq_name), eq_val);
                }
            } else if (tok[pos] == "enum") {
                ++pos;
                if (pos >= tok.size()) { break; }
                TypeDescriptor td;
                td.category = TypeDescriptor::Category::ENUM;
                td.short_name = tok[pos++];
                td.fq_name = join_scope(scope, td.short_name);
                if (pos < tok.size() && tok[pos] == "{") {
                    ++pos;
                    while (pos < tok.size() && tok[pos] != "}") {
                        if (tok[pos] == "," || tok[pos] == "@") {
                            if (tok[pos] == "@") {
                                ++pos; if (pos < tok.size()) { ++pos; }
                                if (pos < tok.size() && tok[pos] == "(") {
                                    while (pos < tok.size() && tok[pos] != ")") { ++pos; }
                                    if (pos < tok.size()) { ++pos; }
                                }
                            } else { ++pos; }
                            continue;
                        }
                        const auto& name = tok[pos];
                        ++pos;
                        std::optional<std::string> expression;
                        if ((pos < tok.size()) && (tok[pos] == "=")) {
                            ++pos;
                            expression.emplace();
                            while ((pos < tok.size()) && (tok[pos] != ",") && (tok[pos] != "}")) {
                                // Preserve token boundaries (1 2 is not 12), except a unary sign.
                                if (!expression->empty() && (tok[pos - 1U] != "-") && (tok[pos - 1U] != "+")) {
                                    expression->push_back(' ');
                                }
                                expression->append(tok[pos]);
                                ++pos;
                            }
                            if (pos == tok.size()) { parse_failed_ = true; return; }
                        }
                        if (!append_enumerator(td, scope, name, expression)) {
                            parse_failed_ = true;
                            return;
                        }
                    }
                    if (pos < tok.size() && tok[pos] == "}") { ++pos; }
                }
                if (is_type_frozen(td.fq_name)) {
                    std::cerr << "  [DSS ERROR] Cannot redefine frozen enum '" << td.fq_name << "'\n";
                    parse_failed_ = true;
                } else {
                    if (is_type_frozen(td.fq_name)) {
                        std::cerr << "  [DSS ERROR] Cannot redefine frozen type '" << td.fq_name << "'\n";
                        parse_failed_ = true;
                    } else {
                        short_name_to_fqn_[td.short_name] = td.fq_name;
                        types_[td.fq_name] = std::move(td);
                    }
                }
            } else if (tok[pos] == "typedef") {
                ++pos;
                TypeDescriptor td;
                td.category = TypeDescriptor::Category::TYPEDEF;
                MemberDescriptor target = parse_idl_type_and_name(tok, pos, scope);
                td.short_name = target.name;
                td.fq_name = join_scope(scope, td.short_name);
                td.typedef_target = std::move(target);
                if (!td.short_name.empty()) {
                    if (is_type_frozen(td.fq_name)) {
                        std::cerr << "  [DSS ERROR] Cannot redefine frozen type '" << td.fq_name << "'\n";
                        parse_failed_ = true;
                    } else {
                        short_name_to_fqn_[td.short_name] = td.fq_name;
                        types_[td.fq_name] = std::move(td);
                    }
                }
            } else if (tok[pos] == "union") {
                ++pos;
                if (pos >= tok.size()) { break; }
                std::string uname = tok[pos++];
                if (pos < tok.size() && tok[pos] == ";") { ++pos; continue; }

                TypeDescriptor td;
                td.category = TypeDescriptor::Category::UNION;
                td.short_name = uname;
                td.fq_name = join_scope(scope, uname);
                td.union_discriminator.name = "_d";
                td.union_discriminator.kind = FieldKind::INT32;

                if (pos < tok.size() && tok[pos] == "switch") {
                    ++pos;
                    if (pos < tok.size() && tok[pos] == "(") {
                        ++pos;
                        td.union_discriminator = parse_idl_type_only(tok, pos, scope);
                        td.union_discriminator.name = "_d";
                        if (pos < tok.size() && tok[pos] == ")") { ++pos; }
                    }
                }
                if (pos < tok.size() && tok[pos] == "{") {
                    ++pos;
                    std::vector<std::string> current_cases;
                    bool is_def = false;
                    while (pos < tok.size() && tok[pos] != "}") {
                        if (tok[pos] == ";") { ++pos; continue; }
                        if (tok[pos] == "case") {
                            ++pos;
                            std::string cval;
                            while (pos < tok.size() && tok[pos] != ":") { cval += tok[pos++]; }
                            if (pos < tok.size() && tok[pos] == ":") { ++pos; }
                            current_cases.push_back(strip_parens_and_quotes(cval));
                        } else if (tok[pos] == "default") {
                            ++pos;
                            if (pos < tok.size() && tok[pos] == ":") { ++pos; }
                            is_def = true;
                        } else if (tok[pos] == "@") {
                            ++pos; if (pos < tok.size()) { ++pos; }
                            if (pos < tok.size() && tok[pos] == "(") {
                                int d = 1; ++pos;
                                while (pos < tok.size() && d > 0) {
                                    if (tok[pos] == "(") { ++d; } else if (tok[pos] == ")") { --d; }
                                    ++pos;
                                }
                            }
                        } else {
                            MemberDescriptor mem = parse_idl_type_and_name(tok, pos, scope);
                            mem.raw_case_discriminators = current_cases;
                            mem.is_default_case = is_def;
                            current_cases.clear();
                            is_def = false;
                            if (pos < tok.size() && tok[pos] == ";") { ++pos; }
                            if (!mem.name.empty()) { td.members.push_back(std::move(mem)); }
                        }
                    }
                    if (pos < tok.size() && tok[pos] == "}") { ++pos; }
                    if (is_type_frozen(td.fq_name)) {
                        std::cerr << "  [DSS ERROR] Cannot redefine frozen type '" << td.fq_name << "'\n";
                        parse_failed_ = true;
                    } else {
                        short_name_to_fqn_[td.short_name] = td.fq_name;
                        types_[td.fq_name] = std::move(td);
                    }
                }
            } else if (tok[pos] == "struct" || tok[pos] == "valuetype") {
                ++pos;
                if (pos >= tok.size()) { break; }
                std::string sname = tok[pos++];
                std::string fq = join_scope(scope, sname);

                if (pos < tok.size() && tok[pos] == ";") { ++pos; continue; }

                std::string base_t;
                if (pos < tok.size() && tok[pos] == ":") {
                    ++pos;
                    if (pos < tok.size()) { base_t = normalize_fqn(tok[pos++]); }
                }

                if (pos < tok.size() && tok[pos] == "{") {
                    ++pos;
                    TypeDescriptor td;
                    td.category = TypeDescriptor::Category::STRUCT;
                    td.short_name = sname;
                    td.fq_name = fq;
                    td.base_type = base_t;

                    while (pos < tok.size() && tok[pos] != "}") {
                        if (tok[pos] == ";") { ++pos; continue; }
                        MemberDescriptor annotations;
                        while ((pos < tok.size()) && ((tok[pos] == "@") || (tok[pos] == "optional"))) {
                            if (tok[pos++] == "optional") {
                                annotations.is_optional = true;
                            } else if (!parse_annotation(tok, pos, &annotations)) {
                                parse_failed_ = true;
                                return;
                            }
                        }
                        if ((pos >= tok.size()) || (tok[pos] == ";") || (tok[pos] == "}")) {
                            parse_failed_ = true;
                            return;
                        }
                        MemberDescriptor mem = parse_idl_type_and_name(tok, pos, scope);
                        mem.is_key = annotations.is_key;
                        mem.is_cond = annotations.is_cond;
                        mem.is_optional = annotations.is_optional;
                        mem.member_id = annotations.member_id;
                        while ((pos < tok.size()) && (tok[pos] == "@")) {
                            ++pos;
                            if (!parse_annotation(tok, pos, &mem)) { parse_failed_ = true; return; }
                        }
                        if (pos < tok.size() && tok[pos] == ";") { ++pos; }
                        if (mem.name.empty() && (mem.member_id != invalid_member_id)) {
                            parse_failed_ = true;
                            return;
                        }

                        if (!mem.name.empty()) {
                            size_t idx = td.members.size();
                            if (mem.is_key) { td.key_member_indices.push_back(idx); }
                            if (mem.is_cond) { td.cond_member_indices.push_back(idx); }
                            td.members.push_back(std::move(mem));
                        }
                    }
                    if (pos < tok.size() && tok[pos] == "}") { ++pos; }
                    if (is_type_frozen(td.fq_name)) {
                        std::cerr << "  [DSS ERROR] Cannot redefine frozen type '" << td.fq_name << "'\n";
                        parse_failed_ = true;
                    } else {
                        own_members_cache_.erase(td.fq_name);
                        short_name_to_fqn_[td.short_name] = td.fq_name;
                        types_[td.fq_name] = std::move(td);
                    }
                }
            } else {
                ++pos;
            }
        }
    }

    MemberDescriptor parse_idl_type_and_name(const std::vector<std::string>& tok, size_t& pos, const std::string& scope) const {
        MemberDescriptor m;
        if (pos >= tok.size()) { return m; }

        if (tok[pos] == "sequence") {
            ++pos;
            if (pos < tok.size() && tok[pos] == "<") {
                ++pos;
                MemberDescriptor elem = parse_idl_type_only(tok, pos, scope);
                m.kind = elem.kind;
                m.non_basic_type_name = elem.non_basic_type_name;
                m.string_max_length = elem.string_max_length;
                m.raw_string_max_length = elem.raw_string_max_length;
                m.sequence_max_length = -1;
                if (pos < tok.size() && tok[pos] == ",") {
                    ++pos;
                    std::string bound_expr;
                    while (pos < tok.size() && tok[pos] != ">") { bound_expr += tok[pos++]; }
                    m.raw_sequence_max_length = bound_expr;
                    m.sequence_max_length = parse_length(bound_expr, scope);
                }
                if (pos < tok.size() && tok[pos] == ">") { ++pos; }
            }
        } else {
            MemberDescriptor base = parse_idl_type_only(tok, pos, scope);
            m.kind = base.kind;
            m.non_basic_type_name = base.non_basic_type_name;
            m.string_max_length = base.string_max_length;
            m.raw_string_max_length = base.raw_string_max_length;
        }

        if (pos < tok.size() && tok[pos] != ";" && tok[pos] != "}" && tok[pos] != "[" && tok[pos] != "@") {
            m.name = tok[pos++];
        }

        std::string raw_dims;
        while (pos < tok.size() && tok[pos] == "[") {
            ++pos;
            std::string dim_expr;
            while (pos < tok.size() && tok[pos] != "]") { dim_expr += tok[pos++]; }
            if (pos < tok.size() && tok[pos] == "]") { ++pos; }
            if (!raw_dims.empty()) { raw_dims += ","; }
            raw_dims += dim_expr;
            int32_t d = parse_length(dim_expr, scope);
            if (d > 0) { m.array_dimensions.push_back(static_cast<uint32_t>(d)); }
        }
        if (!raw_dims.empty()) { m.raw_array_dimensions = raw_dims; }
        return m;
    }

    MemberDescriptor parse_idl_type_only(const std::vector<std::string>& tok, size_t& pos, const std::string& scope) const {
        MemberDescriptor m;
        if (pos >= tok.size()) { return m; }

        std::string t = tok[pos++];
        if (t == "unsigned") {
            if (pos < tok.size()) {
                if (tok[pos] == "short") { ++pos; t = "uint16"; }
                else if (tok[pos] == "long") {
                    ++pos;
                    if (pos < tok.size() && tok[pos] == "long") { ++pos; t = "uint64"; }
                    else { t = "uint32"; }
                }
            }
        } else if (t == "long") {
            if (pos < tok.size() && tok[pos] == "long") { ++pos; t = "int64"; }
            else if (pos < tok.size() && tok[pos] == "double") { ++pos; t = "float64"; }
        } else if (t == "string" || t == "wstring") {
            if (pos < tok.size() && tok[pos] == "<") {
                ++pos;
                std::string bound_expr;
                while (pos < tok.size() && tok[pos] != ">") { bound_expr += tok[pos++]; }
                if (pos < tok.size() && tok[pos] == ">") { ++pos; }
                m.raw_string_max_length = bound_expr;
                m.string_max_length = parse_length(bound_expr, scope);
            }
        }

        m.kind = map_primitive_type(t);
        if (m.kind == FieldKind::UNKNOWN) {
            m.non_basic_type_name = normalize_fqn(t);
        }
        return m;
    }

    // [Optimization] O(1) short_const_to_val_ hash lookup
    std::optional<int32_t> parse_integer(const std::string& raw_val, const std::string& scope,
                                         bool require_full, int depth = 0) const {
        if (depth > 8) { return std::nullopt; }
        std::string val = strip_parens_and_quotes(raw_val);
        if (val.empty() || val == "UNBOUNDED") { return std::nullopt; }

        if (!::DSS::text::digit(val[0]) && val[0] != '-') {
            std::string norm = normalize_fqn(val);
            if (auto it = constants_.find(norm); it != constants_.end()) {
                return parse_integer(it->second, scope, require_full, depth + 1);
            }
            std::string cur = scope;
            while (!cur.empty()) {
                if (auto it = constants_.find(cur + "::" + norm); it != constants_.end()) {
                    return parse_integer(it->second, cur, require_full, depth + 1);
                }
                auto p = cur.rfind("::");
                cur = (p == std::string::npos) ? "" : cur.substr(0, p);
            }
            auto last_colon = norm.rfind("::");
            std::string short_c = (last_colon != std::string::npos) ? norm.substr(last_colon + 2) : norm;
            if (auto it = short_const_to_val_.find(short_c); it != short_const_to_val_.end()) {
                return parse_integer(it->second, scope, require_full, depth + 1);
            }
        }
        return safe_stoi(val, require_full);
    }

    static std::optional<int32_t> safe_stoi(const std::string& s, bool require_full = false) {
        std::string clean = strip_parens_and_quotes(s);
        try {
            size_t consumed{0U};
            const auto value = std::stoll(clean, &consumed, 0);
            if ((require_full && (consumed != clean.size())) ||
                (value < std::numeric_limits<int32_t>::lowest()) ||
                (value > std::numeric_limits<int32_t>::max())) {
                return std::nullopt;
            }
            return static_cast<int32_t>(value);
        } catch (const std::invalid_argument&) {
            return std::nullopt;
        } catch (const std::out_of_range&) {
            return std::nullopt;
        }
    }

    int32_t parse_length(const std::string& raw_val, const std::string& scope) const {
        return parse_integer(raw_val, scope, false).value_or(-1);
    }

    void parse_array_dims(const std::string& dims_str, const std::string& scope, std::vector<uint32_t>& out) const {
        out.clear();
        size_t start = 0;
        while (start < dims_str.size()) {
            size_t comma = dims_str.find(',', start);
            std::string token = dims_str.substr(start, comma - start);
            int32_t len = parse_length(token, scope);
            if (len > 0) { out.push_back(static_cast<uint32_t>(len)); }
            if (comma == std::string::npos) { break; }
            start = comma + 1;
        }
    }

    void re_evaluate_member_bounds(MemberDescriptor& m, const std::string& scope) {
        if (!m.raw_string_max_length.empty() && m.string_max_length <= 0) {
            m.string_max_length = parse_length(m.raw_string_max_length, scope);
        }
        if (!m.raw_sequence_max_length.empty() && m.sequence_max_length <= 0 && m.raw_sequence_max_length != "-1") {
            m.sequence_max_length = parse_length(m.raw_sequence_max_length, scope);
        }
        if (!m.raw_array_dimensions.empty() && m.array_dimensions.empty()) {
            parse_array_dims(m.raw_array_dimensions, scope, m.array_dimensions);
        }
        if (!m.raw_case_discriminators.empty() && m.case_discriminators.empty()) {
            for (const auto& rc : m.raw_case_discriminators) {
                m.case_discriminators.push_back(resolve_enum_or_int(rc, scope));
            }
        }
    }

    static FieldKind map_primitive_type(const std::string& t) {
        if (t == "boolean" || t == "bool") { return FieldKind::BOOLEAN; }
        if (t == "byte" || t == "octet" || t == "uint8") { return FieldKind::BYTE; }
        if (t == "short" || t == "int16") { return FieldKind::INT16; }
        if (t == "unsignedShort" || t == "uint16") { return FieldKind::UINT16; }
        if (t == "long" || t == "int32") { return FieldKind::INT32; }
        if (t == "unsignedLong" || t == "uint32") { return FieldKind::UINT32; }
        if (t == "longLong" || t == "int64") { return FieldKind::INT64; }
        if (t == "unsignedLongLong" || t == "uint64") { return FieldKind::UINT64; }
        if (t == "float" || t == "float32") { return FieldKind::FLOAT32; }
        if (t == "double" || t == "float64") { return FieldKind::FLOAT64; }
        if (t == "char" || t == "char8" || t == "wchar") { return FieldKind::CHAR8; }
        if (t == "string" || t == "wstring") { return FieldKind::STRING; }
        return FieldKind::UNKNOWN;
    }

    static bool assign_member_ids(TypeDescriptor& td) {
        std::unordered_set<std::uint32_t> ids;
        std::unordered_set<std::string_view> names;
        std::uint32_t next{0U};
        for (auto& m : td.members) {
            if (m.member_id == invalid_member_id) { m.member_id = next; }
            if ((m.member_id > max_member_id) || m.name.empty() || (m.is_key && m.is_optional)) {
                return false;
            }
            const bool new_id = ids.insert(m.member_id).second;
            const bool new_name = names.insert(m.name).second;
            if (!new_id || !new_name) { return false; }
            next = m.member_id + 1U;
        }
        return true;
    }

    void resolve_inheritance_for(const std::string& fq_name, int depth = 0) {
        if (inheritance_resolved_.count(fq_name) != 0U) { return; }
        if (depth > 32) { members_valid_ = false; return; }
        if (is_type_frozen(fq_name)) {
            inheritance_resolved_.insert(fq_name);
            return;
        }

        auto it = types_.find(fq_name);
        if (it == types_.end()) { return; }
        TypeDescriptor& td = it->second;

        std::string scope;
        if (auto p = fq_name.rfind("::"); p != std::string::npos) { scope = fq_name.substr(0, p); }

        if (td.category == TypeDescriptor::Category::STRUCT) {
            // Keep the source declaration separate from the effective fields.
            const auto own = own_members_cache_.try_emplace(fq_name, td.members);
            if (!own.second) { td.members = own.first->second; }
        }
        for (auto& m : td.members) {
            re_evaluate_member_bounds(m, scope);
            if (!m.non_basic_type_name.empty()) {
                m.non_basic_type_name = resolve_type_fqn(m.non_basic_type_name, scope);
            }
        }
        if (td.category == TypeDescriptor::Category::UNION) {
            if (!td.union_discriminator.non_basic_type_name.empty()) {
                td.union_discriminator.non_basic_type_name = resolve_type_fqn(td.union_discriminator.non_basic_type_name, scope);
            }
        }
        if (td.category == TypeDescriptor::Category::TYPEDEF) {
            re_evaluate_member_bounds(td.typedef_target, scope);
            if (!td.typedef_target.non_basic_type_name.empty()) {
                td.typedef_target.non_basic_type_name = resolve_type_fqn(td.typedef_target.non_basic_type_name, scope);
            }
        }

        if (td.category == TypeDescriptor::Category::STRUCT) {
            if (!td.base_type.empty()) {
                td.base_type = resolve_type_fqn(td.base_type, scope);
                resolve_inheritance_for(td.base_type, depth + 1);
                if (!members_valid_) { return; }
                const TypeDescriptor* const parent = get_type(td.base_type);
                if ((parent == nullptr) || (parent->category != TypeDescriptor::Category::STRUCT)
                        || (parent == &td)) {
                    members_valid_ = false;
                    return;
                }
                td.members.insert(td.members.begin(), parent->members.begin(), parent->members.end());
            }
            if (!assign_member_ids(td)) {
                members_valid_ = false;
                return;
            }
            refresh_indices(td);
        }
        inheritance_resolved_.insert(fq_name);
    }

    // A typedef and its use can each have valid bounds, while their
    // combined extent does not fit the public 32-bit element count.
    bool valid_array_sizes() const {
        for (const auto& item : types_) {
            const auto& td = item.second;
            if (td.category == TypeDescriptor::Category::TYPEDEF) {
                if (!resolve_typedef(td.typedef_target).valid_array_size()) { return false; }
            }
            for (const auto& member : td.resolved_members) {
                if (!member.valid_array_size()) { return false; }
            }
        }
        return true;
    }

    void rebuild_resolved_member_cache() {
        for (auto& [fq, td] : types_) {
            if (is_type_frozen(fq)) { continue; }
            td.member_index_map.clear();
            td.resolved_members.resize(td.members.size());
            for (size_t i = 0; i < td.members.size(); ++i) {
                td.member_index_map[td.members[i].name] = i;
                MemberDescriptor res = resolve_typedef(td.members[i]);
                if (res.kind == FieldKind::UNKNOWN &&
                    res.non_basic_type_name.find("NumericGUID") != std::string::npos) {
                    res.kind = FieldKind::BYTE;
                    if (res.array_dimensions.empty()) { res.array_dimensions.push_back(16); }
                }
                td.resolved_members[i] = std::move(res);
            }
            if (td.category == TypeDescriptor::Category::UNION) {
                // Each arm needs its own slot. The dynamic API reserves _d for
                // the discriminator, even when the schema comes from a cache.
                if ((td.member_index_map.size() != td.members.size()) ||
                    (td.member_index_map.count("_d") != 0U)) {
                    members_valid_ = false;
                    return;
                }
                td.resolved_union_discriminator = resolve_typedef(td.union_discriminator);
            }
        }
    }

    void resolve_all_inheritance() {
        {
            const std::lock_guard<std::mutex> guard{freeze_mtx_};
            reset_hashes_locked();
        }
        members_valid_ = true;
        inheritance_resolved_.clear();
        std::vector<std::string> all_keys;
        all_keys.reserve(types_.size());
        for (const auto& [name, _] : types_) {
            all_keys.push_back(name);
        }
        for (const auto& name : all_keys) {
            resolve_inheritance_for(name);
            if (!members_valid_) { return; }
        }
        rebuild_resolved_member_cache();
    }

};

CTypeRegistry::CTypeRegistry(const fs::path& root_or_file_path,
                             bool use_binary_cache,
                             CacheValidationMode cache_mode)
    : impl_(std::make_unique<Impl>(root_or_file_path, use_binary_cache, cache_mode)) {}

CTypeRegistry::~CTypeRegistry() noexcept = default;
CTypeRegistry::CTypeRegistry(CTypeRegistry&& other) noexcept = default;
CTypeRegistry& CTypeRegistry::operator=(CTypeRegistry&& other) noexcept = default;

void CTypeRegistry::set_use_binary_cache(bool enable) {
    if (impl_) { impl_->set_use_binary_cache(enable); }
}
void CTypeRegistry::set_cache_validation_mode(CacheValidationMode mode) {
    if (impl_) { impl_->set_cache_validation_mode(mode); }
}
CacheValidationMode CTypeRegistry::get_cache_validation_mode() const noexcept {
    return impl_ ? impl_->get_cache_validation_mode() : CacheValidationMode::DISABLED;
}
void CTypeRegistry::set_cache_file_path(const fs::path& cache_path) {
    if (impl_) { impl_->set_cache_file_path(cache_path); }
}
const fs::path& CTypeRegistry::get_cache_file_path() const noexcept {
    static const fs::path kEmpty;
    return impl_ ? impl_->get_cache_file_path() : kEmpty;
}
size_t CTypeRegistry::load() {
    return impl_ ? impl_->load_checked([](Impl& stage) { return stage.load(); }) : 0;
}
size_t CTypeRegistry::load_from_path(const fs::path& target_path) {
    return impl_ ? impl_->load_checked([&](Impl& stage) { return stage.load_from_path(target_path); }) : 0;
}
size_t CTypeRegistry::load_all_from_directory() {
    return impl_ ? impl_->load_checked([](Impl& stage) { return stage.load_all_from_directory(); }) : 0;
}
bool CTypeRegistry::load_file(const fs::path& file_path) {
    return impl_ ? impl_->load_checked([&](Impl& stage) { return stage.load_file(file_path); }) : false;
}
bool CTypeRegistry::load_xml_file(const fs::path& xml_path) {
    return impl_ ? impl_->load_checked([&](Impl& stage) { return stage.load_xml_file(xml_path); }) : false;
}
bool CTypeRegistry::load_idl_file(const fs::path& idl_path) {
    return impl_ ? impl_->load_checked([&](Impl& stage) { return stage.load_idl_file(idl_path); }) : false;
}
bool CTypeRegistry::load_xml_string(std::string_view xml_content) {
    return impl_ ? impl_->load_checked([&](Impl& stage) { return stage.load_xml_string(xml_content); }) : false;
}
bool CTypeRegistry::load_idl_string(std::string_view idl_content, const fs::path& current_file_dir) {
    return impl_ ? impl_->load_checked([&](Impl& stage) { return stage.load_idl_string(idl_content, current_file_dir); }) : false;
}
const TypeDescriptor* CTypeRegistry::get_type(const std::string& fq_name) const {
    return impl_ ? impl_->get_type(fq_name) : nullptr;
}
std::string CTypeRegistry::resolve_type_fqn(const std::string& raw_name, const std::string& current_scope) const {
    return impl_ ? impl_->resolve_type_fqn(raw_name, current_scope) : std::string{};
}
MemberDescriptor CTypeRegistry::resolve_typedef(const MemberDescriptor& member) const {
    return impl_ ? impl_->resolve_typedef(member) : member;
}
int32_t CTypeRegistry::resolve_enum_or_int(const std::string& raw_expr, const std::string& scope) const {
    return impl_ ? impl_->resolve_enum_or_int(raw_expr, scope) : 0;
}
const std::unordered_map<std::string, TypeDescriptor>& CTypeRegistry::all_types() const {
    static const std::unordered_map<std::string, TypeDescriptor> kEmpty;
    return impl_ ? impl_->all_types() : kEmpty;
}
const std::unordered_map<std::string, std::string>& CTypeRegistry::all_constants() const {
    static const std::unordered_map<std::string, std::string> kEmpty;
    return impl_ ? impl_->all_constants() : kEmpty;
}
bool CTypeRegistry::save_binary_cache(const fs::path& cache_path, size_t file_count, uintmax_t fingerprint) const {
    return impl_ ? impl_->save_binary_cache(cache_path, file_count, fingerprint) : false;
}
bool CTypeRegistry::load_binary_cache(const fs::path& cache_path,
                                      size_t& out_file_count,
                                      uintmax_t expected_fingerprint,
                                      size_t expected_file_count)
{
    return impl_ ? impl_->load_binary_cache(cache_path, out_file_count, expected_fingerprint, expected_file_count) : false;
}

bool CTypeRegistry::create_struct(const std::string& fq_name, const std::string& base_type) {
    return impl_ ? impl_->create_struct(fq_name, base_type) : false;
}
bool CTypeRegistry::create_enum(const std::string& fq_name, const std::vector<EnumEnumerator>& enumerators) {
    return impl_ ? impl_->create_enum(fq_name, enumerators) : false;
}
bool CTypeRegistry::add_enumerator(const std::string& fq_enum_name, const std::string& enumerator_name, int32_t value) {
    return impl_ ? impl_->add_enumerator(fq_enum_name, enumerator_name, value) : false;
}
bool CTypeRegistry::create_typedef(const std::string& fq_name, const MemberDescriptor& target) {
    return impl_ ? impl_->create_typedef(fq_name, target) : false;
}
bool CTypeRegistry::remove_type(const std::string& fq_name) {
    return impl_ ? impl_->remove_type(fq_name) : false;
}
bool CTypeRegistry::add_member(const std::string& fq_type_name, const MemberDescriptor& member) {
    return impl_ ? impl_->add_member(fq_type_name, member) : false;
}
bool CTypeRegistry::add_member(const std::string& fq_type_name,
                               const std::string& member_name,
                               FieldKind kind,
                               bool is_key,
                               bool is_cond,
                               bool is_optional,
                               int32_t string_max_length,
                               int32_t sequence_max_length,
                               const std::vector<uint32_t>& array_dimensions,
                               const std::string& non_basic_type_name)
{
    if (!impl_) { return false; }
    MemberDescriptor m;
    m.name = member_name;
    m.kind = kind;
    m.is_key = is_key;
    m.is_cond = is_cond;
    m.is_optional = is_optional;
    m.string_max_length = string_max_length;
    m.sequence_max_length = sequence_max_length;
    m.array_dimensions = array_dimensions;
    m.non_basic_type_name = non_basic_type_name;
    return impl_->add_member(fq_type_name, m);
}
bool CTypeRegistry::update_member(const std::string& fq_type_name,
                                  const std::string& member_name,
                                  const MemberDescriptor& updated_member)
{
    return impl_ ? impl_->update_member(fq_type_name, member_name, updated_member) : false;
}
bool CTypeRegistry::remove_member(const std::string& fq_type_name, const std::string& member_name) {
    return impl_ ? impl_->remove_member(fq_type_name, member_name) : false;
}
bool CTypeRegistry::set_member_key(const std::string& fq_type_name, const std::string& member_name, bool is_key) {
    return impl_ ? impl_->set_member_flag(fq_type_name, member_name, 0, is_key) : false;
}
bool CTypeRegistry::set_member_cond(const std::string& fq_type_name, const std::string& member_name, bool is_cond) {
    return impl_ ? impl_->set_member_flag(fq_type_name, member_name, 1, is_cond) : false;
}
bool CTypeRegistry::set_member_optional(const std::string& fq_type_name, const std::string& member_name, bool is_optional) {
    return impl_ ? impl_->set_member_flag(fq_type_name, member_name, 2, is_optional) : false;
}
bool CTypeRegistry::freeze_type(const std::string& fq_type_name) const {
    return impl_ ? impl_->freeze_type(fq_type_name) : false;
}
bool CTypeRegistry::is_type_frozen(const std::string& fq_type_name) const noexcept {
    return impl_ ? impl_->is_type_frozen(fq_type_name) : false;
}
bool detail::RegistryAccess::match_and_freeze(const CTypeRegistry& types, const std::string& name,
                                              std::uint64_t expected) {
    if ((types.impl_ == nullptr) || (expected == 0U)) { return false; }
    return types.impl_->compute_type_hash(name, expected) == expected;
}

uint64_t CTypeRegistry::compute_type_hash(const std::string& fq_type_name) const {
    return impl_ ? impl_->compute_type_hash(fq_type_name) : 0;
}

} // namespace DSS
