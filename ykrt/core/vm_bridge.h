#ifndef YKRT_CORE_VM_BRIDGE_H
#define YKRT_CORE_VM_BRIDGE_H

#include "yaniko/aot.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*YkRootVisitFn)(void* ctx, void* obj);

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
int ykrt_space_external_enabled(const YkSpace* space);
YkStatus ykrt_space_resolve_external(YkSpace* space, const char* dll_name, const char* symbol_name, void** out_fn);
uint32_t ykrt_space_vm_max_frames(const YkSpace* space);
void ykrt_singleton_push_init(YkSpace* space, YkSingletonSlot* slot);
void ykrt_singleton_finish_init(YkSpace* space, YkSingletonSlot* slot, void* instance);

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
