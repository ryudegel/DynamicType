#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#ifndef DSS_CORE_EXPORTS
#define DSS_CORE_EXPORTS
#endif
#include "dss_c_api.h"
#include "CTypeRegistry.h"
#include "CDynamicInstance.h"
#include "DssShmDataStore.h"
#include "DssUdpIpcAndAgent.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <limits>
#include <utility>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

struct DssRegistryOpaque {
    std::shared_ptr<DSS::CTypeRegistry> impl;
};

// The C++ core borrows registry and store references. A C handle must keep
// those dependencies alive even after its caller releases a parent handle.
// Members are destroyed in reverse declaration order.
struct DssInstanceOpaque {
    std::shared_ptr<DSS::CTypeRegistry> registry;
    std::shared_ptr<DSS::CDynamicInstance> ptr;
};

struct DssStoreOpaque {
    std::shared_ptr<DSS::CTypeRegistry> registry;
    std::shared_ptr<DSS::DssDomainShmStore> impl;
};

struct DssUdpOpaque {
    std::unique_ptr<DSS::DssUdpNode> impl;
};

struct DssAgentOpaque {
    std::shared_ptr<DSS::CTypeRegistry> registry;
    DssStoreOpaque store;
    std::unique_ptr<DSS::DssAgentBroker> impl;
};

namespace {
using Instance = std::shared_ptr<DSS::CDynamicInstance>;
using Registry = std::shared_ptr<DSS::CTypeRegistry>;

std::unique_ptr<DssInstanceOpaque> make_instance(const Registry& registry, Instance row) {
    auto handle = std::make_unique<DssInstanceOpaque>();
    handle->registry = registry;
    handle->ptr = std::move(row);
    return handle;
}

size_t export_rows(const Registry& registry, std::vector<Instance> rows,
                   DssInstanceHandle* const output, const size_t capacity) {
    // Only transfer ownership after every handle has been allocated. A failed
    // allocation leaves the caller's array untouched and frees all staged rows.
    if ((output != nullptr) && (capacity > 0U)) {
        const size_t count = std::min(rows.size(), capacity);
        std::vector<std::unique_ptr<DssInstanceOpaque>> pending{};
        pending.reserve(count);
        for (size_t i = 0U; i < count; ++i) {
            pending.push_back(make_instance(registry, std::move(rows.at(i))));
        }
        size_t i = 0U;
        for (auto& handle : pending) {
            output[i] = handle.release();
            ++i;
        }
    }
    return rows.size();
}

bool valid_dimensions(const uint32_t* const dims, const size_t count) noexcept {
    constexpr auto limit = std::numeric_limits<uint32_t>::max();
    bool valid = (count == 0U) || ((dims != nullptr) && (count <= limit));
    uint32_t product = 1U;
    for (size_t i = 0U; valid && (i < count); ++i) {
        const uint32_t extent = dims[i];
        valid = (extent > 0U) && (product <= (limit / extent));
        if (valid) {
            product *= extent;
        }
    }
    return valid;
}

size_t copy_str_to_c_buf(const std::string& s, char* out_buf, size_t buf_cap) {
    if ((out_buf != nullptr) && (buf_cap > 0U)) {
        const size_t copy_len = std::min(s.size(), buf_cap - 1U);
        if (copy_len > 0U) {
            static_cast<void>(std::memcpy(out_buf, s.data(), copy_len));
        }
        out_buf[copy_len] = '\0';
    }
    return s.size();
}

size_t copy_bytes_to_c_buf(const std::vector<uint8_t>& b, uint8_t* out_buf, size_t buf_cap) {
    if ((out_buf != nullptr) && (buf_cap > 0U) && (!b.empty())) {
        const size_t copy_len = std::min(b.size(), buf_cap);
        static_cast<void>(std::memcpy(out_buf, b.data(), copy_len));
    }
    return b.size();
}
} // namespace

// ============================================================================
// 1. CTypeRegistry C API Implementation
// ============================================================================
DSS_API DssRegistryHandle dss_registry_create(const char* root_or_file_path, int use_binary_cache) {
    try {
        auto h = std::make_unique<DssRegistryOpaque>();
        const std::string p = (root_or_file_path != nullptr) ? root_or_file_path : ".";
        DSS::CacheValidationMode mode = DSS::CacheValidationMode::DISABLED;
        if (use_binary_cache == 2) {
            mode = DSS::CacheValidationMode::TRUST_CACHE;
        } else if (use_binary_cache != 0) {
            mode = DSS::CacheValidationMode::FINGERPRINT;
        } else {
            // Keep the default cache mode.
        }
        h->impl = std::make_shared<DSS::CTypeRegistry>(p, mode != DSS::CacheValidationMode::DISABLED, mode);
        return h.release();
    } catch (...) {
        return nullptr;
    }
}

DSS_API void dss_registry_destroy(DssRegistryHandle reg) {
    const std::unique_ptr<DssRegistryOpaque> owner{reg};
}

DSS_API void dss_registry_set_cache_mode(DssRegistryHandle reg, int mode) {
    if ((reg == nullptr) || (reg->impl == nullptr)) {
        return;
    }
    DSS::CacheValidationMode m = DSS::CacheValidationMode::FINGERPRINT;
    if (mode == 0) {
        m = DSS::CacheValidationMode::DISABLED;
    } else if (mode == 2) {
        m = DSS::CacheValidationMode::TRUST_CACHE;
    } else {
        // Keep the default cache mode.
    }
    try {
        reg->impl->set_cache_validation_mode(m);
    } catch (...) {
        // This legacy void API cannot report an exception across the C ABI.
    }
}

DSS_API void dss_registry_set_cache_path(DssRegistryHandle reg, const char* cache_file_path) {
    if ((reg == nullptr) || (reg->impl == nullptr)) {
        return;
    }
    try {
        const auto path = (cache_file_path != nullptr)
            ? std::filesystem::path{cache_file_path} : std::filesystem::path{};
        reg->impl->set_cache_file_path(path);
    } catch (...) {
        // Conversion of the native path can fail, particularly on Windows.
    }
}

DSS_API size_t dss_registry_load(DssRegistryHandle reg) {
    if ((reg == nullptr) || (reg->impl == nullptr)) {
        return 0;
    }
    try {
        return reg->impl->load();
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_registry_load_from_path(DssRegistryHandle reg, const char* target_path) {
    if ((reg == nullptr) || (reg->impl == nullptr) || (target_path == nullptr)) {
        return 0;
    }
    try {
        return reg->impl->load_from_path(target_path);
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_registry_load_file(DssRegistryHandle reg, const char* file_path) {
    if ((reg == nullptr) || (reg->impl == nullptr) || (file_path == nullptr)) {
        return 0;
    }
    try {
        return reg->impl->load_file(file_path) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_registry_load_xml_string(DssRegistryHandle reg, const char* xml_content) {
    if ((reg == nullptr) || (reg->impl == nullptr) || (xml_content == nullptr)) {
        return 0;
    }
    try {
        return reg->impl->load_xml_string(xml_content) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_registry_load_idl_string(DssRegistryHandle reg, const char* idl_content, const char* base_dir) {
    if ((reg == nullptr) || (reg->impl == nullptr) || (idl_content == nullptr)) {
        return 0;
    }
    try {
        const std::string dir = ((base_dir != nullptr) && base_dir[0] != '\0') ? base_dir : ".";
        return reg->impl->load_idl_string(idl_content, dir) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_registry_get_type_count(DssRegistryHandle reg) {
    if ((reg == nullptr) || (reg->impl == nullptr)) {
        return 0;
    }
    try {
        return reg->impl->all_types().size();
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_registry_has_type(DssRegistryHandle reg, const char* fq_type_name) {
    if ((reg == nullptr) || (reg->impl == nullptr) || (fq_type_name == nullptr)) {
        return 0;
    }
    try {
        return (reg->impl->get_type(fq_type_name) != nullptr) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

// ============================================================================
// 2. CDynamicInstance C API Implementation
// ============================================================================
DSS_API DssInstanceHandle dss_instance_create(DssRegistryHandle reg, const char* fq_type_name) {
    if ((reg == nullptr) || (reg->impl == nullptr) || (fq_type_name == nullptr)) {
        return nullptr;
    }
    try {
        auto sp = DSS::CDynamicInstance::create(*(reg->impl), fq_type_name);
        if (sp == nullptr) {
            return nullptr;
        }
        return make_instance(reg->impl, std::move(sp)).release();
    } catch (...) {
        return nullptr;
    }
}

DSS_API DssInstanceHandle dss_instance_clone(DssInstanceHandle inst) {
    if ((inst == nullptr) || (inst->ptr == nullptr)) {
        return nullptr;
    }
    try {
        auto copy_sp = std::make_shared<DSS::CDynamicInstance>(*(inst->ptr));
        return make_instance(inst->registry, std::move(copy_sp)).release();
    } catch (...) {
        return nullptr;
    }
}

DSS_API void dss_instance_destroy(DssInstanceHandle inst) {
    const std::unique_ptr<DssInstanceOpaque> owner{inst};
}

DSS_API void dss_instance_clear(DssInstanceHandle inst) {
    if ((inst == nullptr) || (inst->ptr == nullptr)) {
        return;
    }
    try { inst->ptr->clear(); } catch (...) {
        // Preserve the existing void C ABI on internal failure.
    }
}

DSS_API int dss_instance_set_bool(DssInstanceHandle inst, const char* path, int val) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0;
    }
    try {
        return inst->ptr->set(path, val != 0) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_instance_set_int64(DssInstanceHandle inst, const char* path, int64_t val) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0;
    }
    try {
        return inst->ptr->set(path, val) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_instance_set_uint64(DssInstanceHandle inst, const char* path, uint64_t val) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0;
    }
    try {
        return inst->ptr->set(path, val) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_instance_set_double(DssInstanceHandle inst, const char* path, double val) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0;
    }
    try {
        return inst->ptr->set(path, val) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_instance_set_string(DssInstanceHandle inst, const char* path, const char* val) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr) || (val == nullptr)) {
        return 0;
    }
    try {
        return inst->ptr->set_from_string(path, std::string(val)) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_instance_set_bytes(DssInstanceHandle inst, const char* path, const uint8_t* data, size_t len) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0;
    }
    if (((data == nullptr) && (len != 0U)) || (len > static_cast<size_t>(std::numeric_limits<std::ptrdiff_t>::max()))) {
        return 0;
    }
    try {
        return inst->ptr->set_raw_bytes(path, data, len) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_instance_get_bool(DssInstanceHandle inst, const char* path) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0;
    }
    try {
        return inst->ptr->get_as<bool>(path) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int64_t dss_instance_get_int64(DssInstanceHandle inst, const char* path) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0;
    }
    try {
        return inst->ptr->get_as<int64_t>(path);
    } catch (...) {
        return 0;
    }
}

DSS_API uint64_t dss_instance_get_uint64(DssInstanceHandle inst, const char* path) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0;
    }
    try {
        return inst->ptr->get_as<uint64_t>(path);
    } catch (...) {
        return 0;
    }
}

DSS_API double dss_instance_get_double(DssInstanceHandle inst, const char* path) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0.0;
    }
    try {
        return inst->ptr->get_as<double>(path);
    } catch (...) {
        return 0.0;
    }
}

DSS_API size_t dss_instance_get_string(DssInstanceHandle inst, const char* path, char* out_buf, size_t buf_cap) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0;
    }
    try {
        std::string s = inst->ptr->get_as_string(path);
        return copy_str_to_c_buf(s, out_buf, buf_cap);
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_instance_get_bytes(DssInstanceHandle inst, const char* path, uint8_t* out_buf, size_t buf_cap) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0;
    }
    try {
        std::vector<uint8_t> b = inst->ptr->get_as_bytes(path);
        return copy_bytes_to_c_buf(b, out_buf, buf_cap);
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_instance_get_element_count(DssInstanceHandle inst, const char* path) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0;
    }
    try {
        return inst->ptr->get_element_count(path);
    } catch (...) {
        return 0;
    }
}

DSS_API void dss_instance_clear_sequence(DssInstanceHandle inst, const char* path) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return;
    }
    try { inst->ptr->clear_sequence(path); } catch (...) {
        // Preserve the existing void C ABI on internal failure.
    }
}

DSS_API int dss_instance_resize_sequence(DssInstanceHandle inst, const char* path, size_t count) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0;
    }
    // CDR sequence lengths are encoded as unsigned 32-bit values.
    if (count > std::numeric_limits<uint32_t>::max()) {
        return 0;
    }
    try {
        return inst->ptr->resize_sequence(path, count) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_instance_is_optional_present(DssInstanceHandle inst, const char* field_name) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (field_name == nullptr)) {
        return 0;
    }
    try {
        return inst->ptr->is_optional_present(field_name) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API void dss_instance_reset_optional(DssInstanceHandle inst, const char* field_name) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (field_name == nullptr)) {
        return;
    }
    try { inst->ptr->reset_optional(field_name); } catch (...) {
        // Preserve the existing void C ABI on internal failure.
    }
}

DSS_API int dss_instance_get_field_kind(DssInstanceHandle inst, const char* path) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return static_cast<int>(DSS::FieldKind::UNKNOWN);
    }
    try {
        return static_cast<int>(inst->ptr->get_field_kind(path));
    } catch (...) {
        return static_cast<int>(DSS::FieldKind::UNKNOWN);
    }
}

DSS_API size_t dss_instance_get_field_type_name(DssInstanceHandle inst, const char* path, char* out_buf, size_t buf_cap) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0;
    }
    try {
        std::string s = inst->ptr->get_field_type_name(path);
        return copy_str_to_c_buf(s, out_buf, buf_cap);
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_instance_dump_values(DssInstanceHandle inst, char* out_buf, size_t buf_cap) {
    if ((inst == nullptr) || (inst->ptr == nullptr)) {
        return 0;
    }
    try {
        std::ostringstream oss;
        inst->ptr->print_all_values(oss);
        return copy_str_to_c_buf(oss.str(), out_buf, buf_cap);
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_instance_dump_field_names(DssInstanceHandle inst, int recursive, char* out_buf, size_t buf_cap) {
    if ((inst == nullptr) || (inst->ptr == nullptr)) {
        return 0;
    }
    try {
        std::ostringstream oss;
        inst->ptr->print_field_names(oss, recursive != 0);
        return copy_str_to_c_buf(oss.str(), out_buf, buf_cap);
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_instance_dump_field_info(DssInstanceHandle inst, const char* path, char* out_buf, size_t buf_cap) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (path == nullptr)) {
        return 0;
    }
    try {
        std::ostringstream oss;
        inst->ptr->print_field_type_info(path, oss);
        return copy_str_to_c_buf(oss.str(), out_buf, buf_cap);
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_instance_calculate_cdr_size(DssInstanceHandle inst) {
    if ((inst == nullptr) || (inst->ptr == nullptr)) {
        return 0;
    }
    try {
        return inst->ptr->calculate_cdr_size();
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_instance_to_cdr(DssInstanceHandle inst, uint8_t* out_buf, size_t buf_cap) {
    if ((inst == nullptr) || (inst->ptr == nullptr)) {
        return 0;
    }
    try {
        std::vector<uint8_t> cdr = inst->ptr->to_cdr_buffer();
        return copy_bytes_to_c_buf(cdr, out_buf, buf_cap);
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_instance_from_cdr(DssInstanceHandle inst, const uint8_t* data, size_t len) {
    if ((inst == nullptr) || (inst->ptr == nullptr) || (data == nullptr) || (len == 0U)) {
        return 0;
    }
    if (len > static_cast<size_t>(std::numeric_limits<std::ptrdiff_t>::max())) {
        return 0;
    }
    try {
        return inst->ptr->from_cdr_buffer(data, len) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_instance_extract_key_bytes(DssInstanceHandle inst, uint8_t* out_buf, size_t buf_cap) {
    if ((inst == nullptr) || (inst->ptr == nullptr)) {
        return 0;
    }
    try {
        std::vector<uint8_t> pk = inst->ptr->extract_composite_key_bytes();
        return copy_bytes_to_c_buf(pk, out_buf, buf_cap);
    } catch (...) {
        return 0;
    }
}

// ============================================================================
// 3. DssDomainShmStore C API Implementation
// ============================================================================
DSS_API DssStoreHandle dss_store_create(int domain_id, size_t shm_size, DssRegistryHandle reg) {
    if ((reg == nullptr) || (reg->impl == nullptr)) {
        return nullptr;
    }
    try {
        auto h = std::make_unique<DssStoreOpaque>();
        h->registry = reg->impl;
        h->impl = std::make_shared<DSS::DssDomainShmStore>(domain_id, shm_size, *(reg->impl));
        return h.release();
    } catch (...) {
        return nullptr;
    }
}

DSS_API void dss_store_destroy(DssStoreHandle store) {
    const std::unique_ptr<DssStoreOpaque> owner{store};
}

DSS_API void dss_store_remove_segment(int domain_id) {
    try {
        static_cast<void>(DSS::DssDomainShmStore::remove_segment(domain_id));
    } catch (...) {
        // Preserve the existing void C ABI on internal failure.
    }
}

DSS_API size_t dss_store_upsert(DssStoreHandle store, const char* topic_name, DssInstanceHandle inst,
                                uint8_t* out_cdr_buf, size_t cdr_buf_cap) {
    if ((store == nullptr) || (store->impl == nullptr) || (topic_name == nullptr) || (inst == nullptr) || (inst->ptr == nullptr)) {
        return 0;
    }
    try {
        std::vector<uint8_t> cdr = store->impl->upsert(topic_name, *(inst->ptr));
        return copy_bytes_to_c_buf(cdr, out_cdr_buf, cdr_buf_cap);
    } catch (...) {
        return 0;
    }
}

DSS_API DssInstanceHandle dss_store_find_by_key(DssStoreHandle store, const char* topic_name, DssInstanceHandle key_probe) {
    if ((store == nullptr) || (store->impl == nullptr) || (topic_name == nullptr) || (key_probe == nullptr) || (key_probe->ptr == nullptr)) {
        return nullptr;
    }
    try {
        auto sp = store->impl->find_by_key(topic_name, *(key_probe->ptr));
        if (sp == nullptr) {
            return nullptr;
        }
        return make_instance(store->registry, std::move(sp)).release();
    } catch (...) {
        return nullptr;
    }
}

DSS_API int dss_store_find_by_key_into(DssStoreHandle store, const char* topic_name, DssInstanceHandle key_probe, DssInstanceHandle reusable_out) {
    if ((store == nullptr) || (store->impl == nullptr) || (topic_name == nullptr) || (key_probe == nullptr) || (key_probe->ptr == nullptr) || (reusable_out == nullptr) || (reusable_out->ptr == nullptr)) {
        return 0;
    }
    try {
        return store->impl->find_by_key(topic_name, *(key_probe->ptr), *(reusable_out->ptr)) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_store_find_first_by_cond_str_into(DssStoreHandle store, const char* topic_name, const char* fq_type_name,
                                                  const char* cond_field_name, const char* target_value_str, DssInstanceHandle reusable_out) {
    if ((store == nullptr) || (store->impl == nullptr) || (topic_name == nullptr) || (fq_type_name == nullptr) || (cond_field_name == nullptr) || (target_value_str == nullptr) || (reusable_out == nullptr) || (reusable_out->ptr == nullptr)) {
        return 0;
    }
    try {
        return store->impl->find_first_by_cond(topic_name, fq_type_name, cond_field_name, std::string(target_value_str), *(reusable_out->ptr)) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_store_find_first_by_cond_int_into(DssStoreHandle store, const char* topic_name, const char* fq_type_name,
                                                  const char* cond_field_name, int64_t target_value_int, DssInstanceHandle reusable_out) {
    if ((store == nullptr) || (store->impl == nullptr) || (topic_name == nullptr) || (fq_type_name == nullptr) || (cond_field_name == nullptr) || (reusable_out == nullptr) || (reusable_out->ptr == nullptr)) {
        return 0;
    }
    try {
        return store->impl->find_first_by_cond(topic_name, fq_type_name, cond_field_name, target_value_int, *(reusable_out->ptr)) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_store_erase_by_key(DssStoreHandle store, const char* topic_name,
        DssInstanceHandle probe) {
    if ((store == nullptr) || (store->impl == nullptr) || (topic_name == nullptr) || (probe == nullptr) || (probe->ptr == nullptr)) {
        return 0U;
    }
    try {
        return store->impl->erase_by_key(topic_name, *probe->ptr) ? 1U : 0U;
    } catch (...) {
        return 0U;
    }
}

DSS_API size_t dss_store_erase_by_cond_int(DssStoreHandle store, const char* topic_name,
        const char* type, const char* field, int64_t value) {
    if ((store == nullptr) || (store->impl == nullptr) || (topic_name == nullptr) || (type == nullptr) || (field == nullptr)) {
        return 0U;
    }
    try {
        return store->impl->erase_by_cond(topic_name, type, field, value);
    } catch (...) {
        return 0U;
    }
}

DSS_API size_t dss_store_erase_by_cond_str(DssStoreHandle store, const char* topic_name,
        const char* type, const char* field, const char* value) {
    if ((store == nullptr) || (store->impl == nullptr) || (topic_name == nullptr) || (type == nullptr) || (field == nullptr) || (value == nullptr)) {
        return 0U;
    }
    try {
        return store->impl->erase_by_cond(topic_name, type, field, std::string{value});
    } catch (...) {
        return 0U;
    }
}

DSS_API size_t dss_store_find_by_cond_str(DssStoreHandle store,
                                          const char* topic_name,
                                          const char* fq_type_name,
                                          const char* cond_field_name,
                                          const char* target_value_str,
                                          DssInstanceHandle* out_handles,
                                          size_t max_handles) {
    if ((store == nullptr) || (store->impl == nullptr) || (topic_name == nullptr) || (fq_type_name == nullptr) || (cond_field_name == nullptr) || (target_value_str == nullptr)) {
        return 0;
    }
    try {
        auto matches = store->impl->find_by_cond(topic_name, fq_type_name, cond_field_name, std::string(target_value_str));
        return export_rows(store->registry, std::move(matches), out_handles, max_handles);
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_store_find_by_cond_int(DssStoreHandle store,
                                          const char* topic_name,
                                          const char* fq_type_name,
                                          const char* cond_field_name,
                                          int64_t target_value_int,
                                          DssInstanceHandle* out_handles,
                                          size_t max_handles) {
    if ((store == nullptr) || (store->impl == nullptr) || (topic_name == nullptr) || (fq_type_name == nullptr) || (cond_field_name == nullptr)) {
        return 0;
    }
    try {
        auto matches = store->impl->find_by_cond(topic_name, fq_type_name, cond_field_name, target_value_int);
        return export_rows(store->registry, std::move(matches), out_handles, max_handles);
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_store_get_all(DssStoreHandle store,
                                 const char* topic_name,
                                 const char* fq_type_name,
                                 DssInstanceHandle* out_handles,
                                 size_t max_handles) {
    if ((store == nullptr) || (store->impl == nullptr) || (topic_name == nullptr) || (fq_type_name == nullptr)) {
        return 0;
    }
    try {
        auto all = store->impl->get_all(topic_name, fq_type_name);
        return export_rows(store->registry, std::move(all), out_handles, max_handles);
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_store_count(DssStoreHandle store, const char* topic_name) {
    if ((store == nullptr) || (store->impl == nullptr) || (topic_name == nullptr)) {
        return 0;
    }
    try {
        return store->impl->count(topic_name);
    } catch (...) {
        return 0;
    }
}

DSS_API size_t dss_store_free_shm_bytes(DssStoreHandle store) {
    if ((store == nullptr) || (store->impl == nullptr)) {
        return 0;
    }
    try {
        return store->impl->free_shm_bytes();
    } catch (...) {
        return 0;
    }
}

// ============================================================================
// 4. UDP IPC & DSSAGENT Broker C API Implementation
// ============================================================================
DSS_API DssUdpHandle dss_udp_create(uint16_t listen_port) {
    try {
        auto h = std::make_unique<DssUdpOpaque>();
        h->impl = std::make_unique<DSS::DssUdpNode>(listen_port);
        return h.release();
    } catch (...) {
        return nullptr;
    }
}

DSS_API void dss_udp_destroy(DssUdpHandle udp) {
    const std::unique_ptr<DssUdpOpaque> owner{udp};
}

DSS_API uint16_t dss_udp_port(DssUdpHandle udp) {
    if ((udp == nullptr) || (udp->impl == nullptr)) {
        return 0;
    }
    return udp->impl->port();
}

DSS_API int dss_udp_send_notification(DssUdpHandle udp, uint16_t target_port,
                                      const char* topic_name, DssInstanceHandle inst,
                                      int include_cdr_payload) {
    if ((udp == nullptr) || (udp->impl == nullptr) || (topic_name == nullptr) || (inst == nullptr) || (inst->ptr == nullptr)) {
        return 0;
    }
    try {
        DSS::UdpIpcFrame frame;
        frame.topic_name = topic_name;
        frame.pk_bytes = inst->ptr->extract_composite_key_bytes();
        if (include_cdr_payload != 0) {
            frame.cdr_payload = inst->ptr->to_cdr_buffer();
        }
        return udp->impl->send_cdr_frame(target_port, frame) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API DssAgentHandle dss_agent_create(uint16_t agent_port, DssStoreHandle store, DssRegistryHandle reg) {
    if ((store == nullptr) || (store->impl == nullptr) || (reg == nullptr) || (reg->impl == nullptr)) {
        return nullptr;
    }
    try {
        auto h = std::make_unique<DssAgentOpaque>();
        h->registry = reg->impl;
        h->store = *store;
        h->impl = std::make_unique<DSS::DssAgentBroker>(agent_port, *(store->impl), *(reg->impl));
        return h.release();
    } catch (...) {
        return nullptr;
    }
}

DSS_API void dss_agent_destroy(DssAgentHandle agent) {
    const std::unique_ptr<DssAgentOpaque> owner{agent};
}

DSS_API int dss_agent_process_once(DssAgentHandle agent) {
    if ((agent == nullptr) || (agent->impl == nullptr)) {
        return 0;
    }
    try {
        return agent->impl->process_incoming_udp_and_publish_dds() ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

// ============================================================================
// 5. Runtime Programmatic Type Editing, Freeze & SHM Topic Schema Verification
// ============================================================================

DSS_API int dss_registry_create_struct(DssRegistryHandle reg, const char* fq_name, const char* base_type) {
    if ((reg == nullptr) || (reg->impl == nullptr) || (fq_name == nullptr)) {
        return 0;
    }
    try {
        return reg->impl->create_struct(fq_name, (base_type != nullptr) ? base_type : "") ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_registry_add_member(DssRegistryHandle reg,
                                    const char* fq_type_name,
                                    const char* member_name,
                                    int field_kind,
                                    int is_key,
                                    int is_cond,
                                    int is_optional,
                                    int32_t string_max_length,
                                    int32_t sequence_max_length,
                                    const uint32_t* array_dims,
                                    size_t num_dims,
                                    const char* non_basic_type_name)
{
    if ((reg == nullptr) || (reg->impl == nullptr) || (fq_type_name == nullptr) || (member_name == nullptr)) {
        return 0;
    }
    if ((field_kind < static_cast<int>(DSS::FieldKind::BOOLEAN)) ||
        (field_kind > static_cast<int>(DSS::FieldKind::UNKNOWN)) ||
        (!valid_dimensions(array_dims, num_dims))) {
        return 0;
    }
    try {
        std::vector<uint32_t> dims{};
        if (num_dims > 0U) {
            dims.resize(num_dims);
            std::copy_n(array_dims, num_dims, dims.begin());
        }
        return reg->impl->add_member(
            fq_type_name,
            member_name,
            static_cast<DSS::FieldKind>(field_kind),
            is_key != 0,
            is_cond != 0,
            is_optional != 0,
            string_max_length,
            sequence_max_length,
            dims,
            (non_basic_type_name != nullptr) ? non_basic_type_name : "") ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_registry_remove_member(DssRegistryHandle reg, const char* fq_type_name, const char* member_name) {
    if ((reg == nullptr) || (reg->impl == nullptr) || (fq_type_name == nullptr) || (member_name == nullptr)) {
        return 0;
    }
    try {
        return reg->impl->remove_member(fq_type_name, member_name) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_registry_set_member_flags(DssRegistryHandle reg, const char* fq_type_name, const char* member_name,
                                          int is_key, int is_cond, int is_optional)
{
    if ((reg == nullptr) || (reg->impl == nullptr) || (fq_type_name == nullptr) || (member_name == nullptr)) {
        return 0;
    }
    try {
        const auto* const type = reg->impl->get_type(fq_type_name);
        if (type == nullptr) { return 0; }
        const int index = type->find_member_index(member_name);
        if (index < 0) { return 0; }
        if ((is_key < 0) && (is_cond < 0) && (is_optional < 0)) { return 1; }

        // Validate the requested combination once. An intermediate @key +
        // @optional state is invalid even for a valid transition between them.
        auto next = type->members.at(static_cast<std::size_t>(index));
        if (is_key >= 0) { next.is_key = is_key != 0; }
        if (is_cond >= 0) { next.is_cond = is_cond != 0; }
        if (is_optional >= 0) { next.is_optional = is_optional != 0; }
        return reg->impl->update_member(fq_type_name, member_name, next) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_registry_freeze_type(DssRegistryHandle reg, const char* fq_type_name) {
    if ((reg == nullptr) || (reg->impl == nullptr) || (fq_type_name == nullptr)) {
        return 0;
    }
    try {
        return reg->impl->freeze_type(fq_type_name) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_registry_is_type_frozen(DssRegistryHandle reg, const char* fq_type_name) {
    if ((reg == nullptr) || (reg->impl == nullptr) || (fq_type_name == nullptr)) {
        return 0;
    }
    try {
        return reg->impl->is_type_frozen(fq_type_name) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API uint64_t dss_registry_compute_type_hash(DssRegistryHandle reg, const char* fq_type_name) {
    if ((reg == nullptr) || (reg->impl == nullptr) || (fq_type_name == nullptr)) {
        return 0;
    }
    try {
        return reg->impl->compute_type_hash(fq_type_name);
    } catch (...) {
        return 0;
    }
}

DSS_API int dss_store_register_topic_type(DssStoreHandle store, const char* topic_name, const char* fq_type_name) {
    if ((store == nullptr) || (store->impl == nullptr) || (topic_name == nullptr) || (fq_type_name == nullptr)) {
        return 0;
    }
    try {
        return store->impl->register_topic_type(topic_name, fq_type_name) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

DSS_API uint64_t dss_store_get_registered_topic_hash(DssStoreHandle store, const char* topic_name) {
    if ((store == nullptr) || (store->impl == nullptr) || (topic_name == nullptr)) {
        return 0;
    }
    try {
        std::string fq;
        uint64_t h = 0;
        return store->impl->get_registered_topic_schema(topic_name, fq, h) ? h : 0;
    } catch (...) {
        return 0;
    }
}
