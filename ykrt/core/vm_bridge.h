#ifndef YKRT_CORE_VM_BRIDGE_H
#define YKRT_CORE_VM_BRIDGE_H

#include "core/dev_bridge.h"
#include "yaniko/aot.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*YkRootVisitFn)(void* ctx, void* obj);

typedef struct YkHotSwapOverlayOps {
    void* ctx;
    int (*has_patched_module)(void* ctx, const char* module_name);
    int (*find_export_func)(void* ctx, const char* module_name, const char* symbol_key, uint64_t* out_sig_hash, void** out_vm_module, uint32_t* out_vm_func_idx);
    int (*find_type_contract)(void* ctx, const char* module_name, const char* type_key, uint64_t* out_hash);
    int (*find_body_contract)(void* ctx, const char* module_name, const char* body_key, int* out_has_old, uint64_t* out_old_hash, uint64_t* out_new_hash);
    int (*find_host_type_contract)(void* ctx, const char* module_name, const char* qualified_name, const YkTypeContractDesc** out_desc);
} YkHotSwapOverlayOps;

typedef struct YkDescMigrationPair {
    const YkTypeDesc* old_td;
    const YkTypeDesc* new_td;
} YkDescMigrationPair;

typedef void* (*YkClosureMigrateFn)(void* ctx, void* old_vm_ctx);

typedef struct YkVmHooks {
    void (*destroy_space)(void* vm_state);
    YkStatus (*load_bytecode)(YkSpace* space, void** vm_state_slot, const uint8_t* data, size_t size, char* out_module_name, size_t out_name_cap);
    int (*has_module)(void* vm_state, const char* module_name);
    YkStatus (*call_main)(YkSpace* space, void* vm_state, const char* module_name, int32_t* out_exit_code);
    YkStatus (*call_func)(YkSpace* space, void* vm_state, const char* module_name, const char* func_name, void* args, void* ret);
    void (*scan_vm_roots)(void* vm_state, YkRootVisitFn visitor, void* ctx);
    void* (*get_frame_watermark)(void* vm_state);
    void (*restore_frame_watermark)(void* vm_state, void* watermark);
    void (*invoke_trampoline)(YkSpace* space, void* vm_state, void* vm_ctx, void* env, const void* args, void* ret);
    void (*call_vm_vmethod)(YkSpace* space, void* vm_state, void* vm_module, uint32_t vm_func_idx, void* args, void* ret);
    int (*find_export_func)(void* vm_state, const char* module_name, const char* symbol_key, uint64_t* out_sig_hash, void** out_vm_module, uint32_t* out_vm_func_idx);
    int (*find_type_contract)(void* vm_state, const char* module_name, const char* type_key, uint64_t* out_hash);
    int (*find_body_contract)(void* vm_state, const char* module_name, const char* body_key, uint64_t* out_hash);
    int (*find_host_type_contract)(void* vm_state, const char* module_name, const char* qualified_name, const YkTypeContractDesc** out_desc);
    int (*find_any_host_type_contract)(void* vm_state, const char* qualified_name, const char** out_module_name, const YkTypeContractDesc** out_desc);
    int (*find_value_array_desc)(void* vm_state, const char* elem_type_sig, const YkTypeDesc** out_desc);
    YkStatus (*call_export_by_key)(YkSpace* space, void* vm_state, const char* module_name, const char* symbol_key, void* args, void* ret);
    YkStatus (*hot_replace_modules)(YkSpace* space, void* vm_state, const YkBytecodePatch* patches, size_t patch_count, const YkProvenBodyTransition* transitions, size_t transition_count);
} YkVmHooks;

#define YKRT_GC_MARK_MASK ((uintptr_t)0x3u)
#define YKRT_GC_DESC_MASK (~YKRT_GC_MARK_MASK)

static inline const YkTypeDesc* ykrt_obj_type_desc(const YkObjHeader* hdr) {
    return (hdr != NULL) ? (const YkTypeDesc*)(hdr->desc_and_mark & YKRT_GC_DESC_MASK) : NULL;
}

void ykrt_register_vm(const YkVmHooks* hooks);
YkClosure* ykrt_vm_closure_new(YkSpace* space, void* env, void* vm_ctx, uint32_t param_count);
void ykrt_gc_scan_value(const void* base, const YkTypeDesc* td, YkRootVisitFn visitor, void* ctx);
void ykrt_space_set_error(YkSpace* space, const char* message);
int ykrt_space_has_active_frames(const YkSpace* space);
int ykrt_space_has_aot_module(const YkSpace* space, const char* module_name);
int ykrt_space_has_module(const YkSpace* space, const char* module_name);
YkStatus ykrt_space_resolve_import_func(YkSpace* space, const char* importer_name, const char* target_module, const char* symbol_key, uint64_t expected_sig_hash, int for_bytecode, int* out_is_aot, YkAotFuncFn* out_aot_frame_entry,
                                        void** out_aot_native_entry, void** out_vm_module, uint32_t* out_vm_func_idx);
YkStatus ykrt_space_verify_type_contract(YkSpace* space, const char* importer_name, const char* target_module, const char* type_key, uint64_t expected_hash, int for_bytecode);
YkStatus ykrt_space_verify_body_contract(YkSpace* space, const char* importer_name, const char* target_module, const char* body_key, uint64_t expected_hash, int for_bytecode);
YkStatus ykrt_space_validate_and_bind_host_contracts(YkSpace* space, const char* module_name, uint32_t mod_type_count, const YkTypeContractDesc* mod_types, uint32_t native_req_count, const YkNativeReqDesc* native_reqs,
                                                     YkNativeFn* out_bound_natives);
int ykrt_gc_owns_object(const YkSpace* space, const void* ptr);
void ykrt_space_upgrade_array_descs(YkSpace* space);
YkStatus ykrt_space_validate_native_val_slot(YkSpace* space, const char* module_name, const char* native_name, const char* type_sig, uint32_t expected_size, uint8_t is_ref, uint8_t allows_null, uint64_t expected_ref_type_id,
                                             uint32_t self_type_count, const YkTypeContractDesc* self_types);
YkStatus ykrt_space_materialize_native_val(YkSpace* space, const char* module_name, const char* native_name, const char* type_sig, uint32_t expected_size, uint8_t is_ref, uint8_t allows_null, uint64_t expected_ref_type_id,
                                           void* out_storage);
int ykrt_space_external_enabled(const YkSpace* space);
YkStatus ykrt_space_resolve_external(YkSpace* space, const char* dll_name, const char* symbol_name, void** out_fn);
uint32_t ykrt_space_vm_max_frames(const YkSpace* space);
void ykrt_singleton_push_init(YkSpace* space, YkSingletonSlot* slot);
void ykrt_singleton_finish_init(YkSpace* space, YkSingletonSlot* slot, void* instance);
void ykrt_space_set_hot_swap_overlay(YkSpace* space, const YkHotSwapOverlayOps* overlay);
YkStatus ykrt_space_verify_type_contract_overlay(YkSpace* space, const char* importer_name, const char* target_module, const char* type_key, uint64_t expected_hash, const YkHotSwapOverlayOps* overlay);
YkStatus ykrt_space_verify_body_contract_overlay(YkSpace* space, const char* importer_name, int importer_is_patched, const char* target_module, const char* body_key, uint64_t static_expected_hash, const YkHotSwapOverlayOps* overlay,
                                                 const YkProvenBodyTransition* transitions, size_t transition_count);
YkStatus ykrt_space_resolve_import_func_overlay(YkSpace* space, const char* importer_name, const char* target_module, const char* symbol_key, uint64_t expected_sig_hash, const YkHotSwapOverlayOps* overlay, int* out_is_aot,
                                                YkAotFuncFn* out_aot_frame_entry, void** out_aot_native_entry, void** out_vm_module, uint32_t* out_vm_func_idx);
YkStatus ykrt_space_verify_aot_importers_for_hot_swap(YkSpace* space, const YkHotSwapOverlayOps* overlay, const YkProvenBodyTransition* transitions, size_t transition_count);
int ykrt_space_prepare_proven_body_overrides(YkSpace* space, const YkProvenBodyTransition* transitions, size_t transition_count);
void ykrt_space_discard_proven_body_overrides(YkSpace* space);
void ykrt_space_commit_proven_body_overrides(YkSpace* space, const YkHotSwapOverlayOps* overlay);
void ykrt_space_rebind_aot_vm_imports(YkSpace* space);
int ykrt_space_has_live_instances_of_desc(const YkSpace* space, const YkTypeDesc* td);
int ykrt_space_has_live_implementor_of_iface(const YkSpace* space, uint64_t iface_id);
void ykrt_space_commit_object_and_closure_migrations(YkSpace* space, const YkDescMigrationPair* td_pairs, size_t td_pair_count, YkClosureMigrateFn clo_fn, void* clo_ctx);
YkStatus ykrt_space_run_protected_hot_swap_init(YkSpace* space, YkStatus (*init_cb)(YkSpace* space, void* ctx), void* ctx);

#if defined(__cplusplus)
[[noreturn]]
#else
_Noreturn
#endif
void ykrt_singleton_panic_state(YkSpace* space, const YkSingletonSlot* slot);

#ifdef __cplusplus
}
#endif

#endif
