#ifndef DSS_PUBLIC_DSS_C_API_H
#define DSS_PUBLIC_DSS_C_API_H

#include <stddef.h>
#include <stdint.h>

#include "DssExport.h"

#ifdef __cplusplus
extern "C" {
#endif

// Destroy each non-null handle exactly once with its matching destroy function.
// A dependent handle retains the C++ objects it uses, so releasing a parent
// handle early does not invalidate a live instance, store or agent.
// Buffer lengths and array capacities must describe accessible caller storage.
typedef struct DssRegistryOpaque* DssRegistryHandle;
typedef struct DssInstanceOpaque* DssInstanceHandle;
typedef struct DssStoreOpaque*    DssStoreHandle;
typedef struct DssUdpOpaque*      DssUdpHandle;
typedef struct DssAgentOpaque*    DssAgentHandle;

// ============================================================================
// 1. DdsTypeRegistry C API
// ============================================================================
// use_binary_cache: 0 = DISABLED, 1 = FINGERPRINT (default), 2 = TRUST_CACHE (fastest for VM/shared folders)
DSS_API DssRegistryHandle dss_registry_create(const char* root_or_file_path, int use_binary_cache);
DSS_API void              dss_registry_destroy(DssRegistryHandle reg);
DSS_API void              dss_registry_set_cache_mode(DssRegistryHandle reg, int mode);
DSS_API void              dss_registry_set_cache_path(DssRegistryHandle reg, const char* cache_file_path);
DSS_API size_t            dss_registry_load(DssRegistryHandle reg);
DSS_API size_t            dss_registry_load_from_path(DssRegistryHandle reg, const char* target_path);
DSS_API int               dss_registry_load_file(DssRegistryHandle reg, const char* file_path);
DSS_API int               dss_registry_load_xml_string(DssRegistryHandle reg, const char* xml_content);
DSS_API int               dss_registry_load_idl_string(DssRegistryHandle reg, const char* idl_content, const char* base_dir);
DSS_API size_t            dss_registry_get_type_count(DssRegistryHandle reg);
DSS_API int               dss_registry_has_type(DssRegistryHandle reg, const char* fq_type_name);

// ============================================================================
// 2. DynamicInstance C API
// ============================================================================
DSS_API DssInstanceHandle dss_instance_create(DssRegistryHandle reg, const char* fq_type_name);
DSS_API DssInstanceHandle dss_instance_clone(DssInstanceHandle inst);
DSS_API void              dss_instance_destroy(DssInstanceHandle inst);
DSS_API void              dss_instance_clear(DssInstanceHandle inst);

// Setters (Return 1 on success, 0 on Policy A validation failure or invalid path)
DSS_API int dss_instance_set_bool(DssInstanceHandle inst, const char* path, int val);
DSS_API int dss_instance_set_int64(DssInstanceHandle inst, const char* path, int64_t val);
DSS_API int dss_instance_set_uint64(DssInstanceHandle inst, const char* path, uint64_t val);
DSS_API int dss_instance_set_double(DssInstanceHandle inst, const char* path, double val);
DSS_API int dss_instance_set_string(DssInstanceHandle inst, const char* path, const char* val);
DSS_API int dss_instance_set_bytes(DssInstanceHandle inst, const char* path, const uint8_t* data, size_t len);

// Getters
DSS_API int     dss_instance_get_bool(DssInstanceHandle inst, const char* path);
DSS_API int64_t dss_instance_get_int64(DssInstanceHandle inst, const char* path);
DSS_API uint64_t dss_instance_get_uint64(DssInstanceHandle inst, const char* path);
DSS_API double  dss_instance_get_double(DssInstanceHandle inst, const char* path);

// If out_buf == NULL, returns required string length (excluding null terminator).
// If out_buf != NULL and buf_cap > 0, copies null-terminated UTF-8 string and returns length.
DSS_API size_t  dss_instance_get_string(DssInstanceHandle inst, const char* path, char* out_buf, size_t buf_cap);

// If out_buf == NULL, returns byte count.
// If out_buf != NULL, copies up to buf_cap bytes and returns total byte count.
DSS_API size_t  dss_instance_get_bytes(DssInstanceHandle inst, const char* path, uint8_t* out_buf, size_t buf_cap);

// Sequence & Array management
DSS_API size_t  dss_instance_get_element_count(DssInstanceHandle inst, const char* path);
DSS_API void    dss_instance_clear_sequence(DssInstanceHandle inst, const char* path);
DSS_API int     dss_instance_resize_sequence(DssInstanceHandle inst, const char* path, size_t count);

// @optional field management
DSS_API int     dss_instance_is_optional_present(DssInstanceHandle inst, const char* field_name);
DSS_API void    dss_instance_reset_optional(DssInstanceHandle inst, const char* field_name);

// Schema & Type reflection helpers
DSS_API int     dss_instance_get_field_kind(DssInstanceHandle inst, const char* path);
DSS_API size_t  dss_instance_get_field_type_name(DssInstanceHandle inst, const char* path, char* out_buf, size_t buf_cap);
DSS_API size_t  dss_instance_dump_values(DssInstanceHandle inst, char* out_buf, size_t buf_cap);
DSS_API size_t  dss_instance_dump_field_names(DssInstanceHandle inst, int recursive, char* out_buf, size_t buf_cap);
DSS_API size_t  dss_instance_dump_field_info(DssInstanceHandle inst, const char* path, char* out_buf, size_t buf_cap);

// OMG XCDR1 Serialization & Deserialization
DSS_API size_t  dss_instance_calculate_cdr_size(DssInstanceHandle inst);
DSS_API size_t  dss_instance_to_cdr(DssInstanceHandle inst, uint8_t* out_buf, size_t buf_cap);
DSS_API int     dss_instance_from_cdr(DssInstanceHandle inst, const uint8_t* data, size_t len);
DSS_API size_t  dss_instance_extract_key_bytes(DssInstanceHandle inst, uint8_t* out_buf, size_t buf_cap);

// ============================================================================
// 3. DssDomainShmStore C API (Shared Memory Multi-Index Container)
// ============================================================================
DSS_API DssStoreHandle    dss_store_create(int domain_id, size_t shm_size, DssRegistryHandle reg);
DSS_API void              dss_store_destroy(DssStoreHandle store);
DSS_API void              dss_store_remove_segment(int domain_id);

// Upserts instance into shared memory. Returns serialized CDR byte size (0 on failure).
// If out_cdr_buf != NULL, copies up to cdr_buf_cap bytes into out_cdr_buf.
DSS_API size_t            dss_store_upsert(DssStoreHandle store, const char* topic_name, DssInstanceHandle inst,
                                           uint8_t* out_cdr_buf, size_t cdr_buf_cap);

// Primary key (@key) hash lookup. Caller must destroy returned handle with dss_instance_destroy().
DSS_API DssInstanceHandle dss_store_find_by_key(DssStoreHandle store, const char* topic_name, DssInstanceHandle key_probe);
DSS_API int               dss_store_find_by_key_into(DssStoreHandle store, const char* topic_name, DssInstanceHandle key_probe, DssInstanceHandle reusable_out);
DSS_API int               dss_store_find_first_by_cond_str_into(DssStoreHandle store, const char* topic_name, const char* fq_type_name,
                                                                const char* cond_field_name, const char* target_value_str, DssInstanceHandle reusable_out);
DSS_API int               dss_store_find_first_by_cond_int_into(DssStoreHandle store, const char* topic_name, const char* fq_type_name,
                                                                const char* cond_field_name, int64_t target_value_int, DssInstanceHandle reusable_out);

// Secondary Index (@cond) lookup by string/enum/numeric value.
// If out_handles == NULL, returns total matched count.
// A successful lookup returns the total match count and fills at most
// max_handles entries. Destroy each returned handle with dss_instance_destroy.
// Failure returns zero without publishing a partial array of handles.
DSS_API size_t            dss_store_find_by_cond_str(DssStoreHandle store,
                                                     const char* topic_name,
                                                     const char* fq_type_name,
                                                     const char* cond_field_name,
                                                     const char* target_value_str,
                                                     DssInstanceHandle* out_handles,
                                                     size_t max_handles);

DSS_API size_t            dss_store_find_by_cond_int(DssStoreHandle store,
                                                     const char* topic_name,
                                                     const char* fq_type_name,
                                                     const char* cond_field_name,
                                                     int64_t target_value_int,
                                                     DssInstanceHandle* out_handles,
                                                     size_t max_handles);

// Delete all matching rows and remove their secondary index entries.
// Returns the deleted count, or zero on invalid input, failure or no match.
DSS_API size_t dss_store_erase_by_key(DssStoreHandle store, const char* topic_name,
        DssInstanceHandle probe);
DSS_API size_t dss_store_erase_by_cond_int(DssStoreHandle store, const char* topic_name,
        const char* type, const char* field, int64_t value);
DSS_API size_t dss_store_erase_by_cond_str(DssStoreHandle store, const char* topic_name,
        const char* type, const char* field, const char* value);

// Retrieve all instances using the same capacity and ownership rules as condition lookups.
DSS_API size_t            dss_store_get_all(DssStoreHandle store,
                                            const char* topic_name,
                                            const char* fq_type_name,
                                            DssInstanceHandle* out_handles,
                                            size_t max_handles);

DSS_API size_t            dss_store_count(DssStoreHandle store, const char* topic_name);
DSS_API size_t            dss_store_free_shm_bytes(DssStoreHandle store);

// ============================================================================
// 4. UDP IPC & DSSAGENT Broker C API
// ============================================================================
DSS_API DssUdpHandle      dss_udp_create(uint16_t listen_port);
DSS_API void              dss_udp_destroy(DssUdpHandle udp);
DSS_API uint16_t          dss_udp_port(DssUdpHandle udp);
DSS_API int               dss_udp_send_notification(DssUdpHandle udp, uint16_t target_port,
                                                    const char* topic_name, DssInstanceHandle inst,
                                                    int include_cdr_payload);

DSS_API DssAgentHandle    dss_agent_create(uint16_t agent_port, DssStoreHandle store, DssRegistryHandle reg);
DSS_API void              dss_agent_destroy(DssAgentHandle agent);
DSS_API int               dss_agent_process_once(DssAgentHandle agent);


// ============================================================================
// 5. Runtime Programmatic Type Editing, Freeze & SHM Topic Schema Verification
// ============================================================================
DSS_API int      dss_registry_create_struct(DssRegistryHandle reg, const char* fq_name, const char* base_type);
DSS_API int      dss_registry_add_member(DssRegistryHandle reg,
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
                                         const char* non_basic_type_name);
DSS_API int      dss_registry_remove_member(DssRegistryHandle reg, const char* fq_type_name, const char* member_name);
DSS_API int      dss_registry_set_member_flags(DssRegistryHandle reg, const char* fq_type_name, const char* member_name,
                                               int is_key, int is_cond, int is_optional);
DSS_API int      dss_registry_freeze_type(DssRegistryHandle reg, const char* fq_type_name);
DSS_API int      dss_registry_is_type_frozen(DssRegistryHandle reg, const char* fq_type_name);
DSS_API uint64_t dss_registry_compute_type_hash(DssRegistryHandle reg, const char* fq_type_name);

DSS_API int      dss_store_register_topic_type(DssStoreHandle store, const char* topic_name, const char* fq_type_name);
DSS_API uint64_t dss_store_get_registered_topic_hash(DssStoreHandle store, const char* topic_name);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // DSS_PUBLIC_DSS_C_API_H
