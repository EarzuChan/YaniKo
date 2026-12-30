#ifndef YKRT_CORE_VM_BRIDGE_H
#define YKRT_CORE_VM_BRIDGE_H

#include "core/dev_bridge.h"
#include "core/concrete.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*YkRootVisitFn)(void* ctx, void* obj);

/* 已绑定到某模块实例或执行版本的原生函数：普通函数只有 fn，带载荷函数另持一份绑定引用 */
typedef struct YkNativeBinding YkNativeBinding;
typedef struct YkBoundNative {
    YkNativeFn fn;
    YkNativeBinding* binding;
    uint8_t is_internal_std;
} YkBoundNative;

void ykrt_call_bound_native(YkSpace* space, const YkBoundNative* bn, const char* module_name, const YkNativeReqDesc* req, void* args, void* ret);
void ykrt_release_bound_natives(YkBoundNative* natives, uint32_t count);
static inline int ykrt_bound_native_empty(const YkBoundNative* bn) {
    return bn->fn == NULL && bn->binding == NULL;
}
/* 执行版本可达性访问器：VM 版本传版本头指针，AOT 实例传实例号 */
typedef void (*YkVersionVisitFn)(void* ctx, void* vm_version, uint32_t aot_inst_id);

/* VM 执行版本头（YkVmLoadedModule 首成员）：可达性标记、退役与失败状态；failed 表示该版本永久失去执行资格（装载或候选失败） */
typedef struct YkVmVersionHeader {
    uint32_t gc_epoch;
    uint8_t retired;
    uint8_t failed;
    uint8_t reserved[2];
    const char* module_name;
} YkVmVersionHeader;

/* VM 闭包 vm_ctx 的公共前缀标识所属执行版本和实际入口 */
typedef struct YkVmClosureCtxHeader {
    YkVmVersionHeader* version;
    uint32_t func_idx;
} YkVmClosureCtxHeader;

/* 安全点只定位数据与入口，不执行读取或单例初始化 */
typedef struct YkCoroReadTarget {
    const void* slot;
    const YkSingletonSlot* singleton;
    uintptr_t init;
    YkImportFuncDesc imported;
} YkCoroReadTarget;

typedef struct YkHotSwapOverlayOps {
    void* ctx;
    int (*has_patched_module)(void* ctx, const char* module_name);
    const char* (*patched_witness)(void* ctx, uint64_t type_id);
    int (*find_export_func)(void* ctx, const char* module_name, const char* symbol_key, uint64_t* out_sig_hash, void** out_vm_module, uint32_t* out_vm_func_idx);
    int (*find_type_contract)(void* ctx, const char* module_name, const char* type_key, uint64_t* out_hash);
    int (*find_body_contract)(void* ctx, const char* module_name, const char* body_key, int* out_has_old, uint64_t* out_old_hash, uint64_t* out_new_hash);
    int (*find_host_type_contract)(void* ctx, const char* module_name, const char* qualified_name, const YkTypeContractDesc** out_desc);
    int (*find_host_export_funcs)(void* ctx, const char* module_name, const YkHostExportFuncDesc** out_funcs, uint32_t* out_count);
} YkHotSwapOverlayOps;

typedef struct YkDescMigrationPair {
    const YkTypeDesc* old_td;
    const YkTypeDesc* new_td;
} YkDescMigrationPair;

typedef void* (*YkClosureMigrateFn)(void* ctx, void* old_vm_ctx, const char** out_new_type_sig);
typedef struct YkHeapMigrationUndo YkHeapMigrationUndo;
typedef struct YkAotVmImportSnapshot YkAotVmImportSnapshot;

/* 首次进入前解析，模块指针只借用到该次调用返回，挂起后由续体保活版本 */
typedef struct YkMainEntry {
    YkStatus (*invoke)(YkSpace*, void* module, void* result);
    void* module;
    int is_suspend;
    int returns_int;
    int32_t exit_code;
} YkMainEntry;

/* 有宿主契约的顶层入口必须与专用入口一致，含非公开的 main */
int ykrt_main_contract_matches(const YkHostExportFuncDesc* fn, int present, int is_suspend, int returns_int);

typedef struct YkVmHooks {
    void (*destroy_space)(void* vm_state);
    YkStatus (*load_bytecode)(YkSpace* space, void** vm_state_slot, const uint8_t* data, size_t size, char* out_module_name, size_t out_name_cap);
    int (*has_module)(void* vm_state, const char* module_name);
    YkStatus (*find_main)(YkSpace* space, void* vm_state, const char* module_name, YkMainEntry* entry);
    YkStatus (*call_test_entry)(YkSpace* space, void* vm_state, const char* module_name, const char* entry_symbol);
    int (*find_host_export_funcs)(void* vm_state, const char* module_name, const YkHostExportFuncDesc** out_funcs, uint32_t* out_count);
    void (*scan_vm_roots)(void* vm_state, YkRootVisitFn visitor, YkVersionVisitFn ver_visitor, void* ctx);
    void (*trace_retired_version)(void* vm_state, void* version, YkRootVisitFn visitor, YkVersionVisitFn ver_visitor, void* ctx);
    void (*release_unmarked_versions)(void* vm_state, uint32_t epoch);
    void* (*get_frame_watermark)(void* vm_state);
    void (*restore_frame_watermark)(YkSpace* space, void* vm_state, void* watermark);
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
    uint32_t (*retired_version_count)(void* vm_state);
    const YkCoroEntryReads* (*coro_entry_reads)(const YkVmVersionHeader* owner, uint32_t index);
    int (*coro_read)(const YkVmVersionHeader* owner, const YkCoroRead* read, YkCoroReadTarget* target);
    YkStatus (*coro_resume)(YkSpace* space, void* vm_state, YkVmVersionHeader* owner, const YkCoroFrameDesc* desc, const void* payload, YkCoroSignal mode, void* ret);
} YkVmHooks;

/* 对象头低位：bit 0 为 GC 标记，bit 1 / bit 2 为对象状态位（见 aot.h），改写描述符或标记时须保留其余位 */
#define YKRT_GC_MARK_MASK ((uintptr_t)0x1u)
#define YKRT_OBJ_FLAG_MASK (YK_OBJ_FLAG_CTOR_FAILED | YK_OBJ_FLAG_SOURCE_FAILED)
#define YKRT_GC_DESC_MASK YK_OBJ_DESC_MASK

static inline int ykrt_is_ref_kind(YkTypeKind k) {
    return k == YK_TYPE_STRING || k == YK_TYPE_CLASS || k == YK_TYPE_INTERFACE || k == YK_TYPE_ANYREF || k == YK_TYPE_NATIVE_WRAPPER || k == YK_TYPE_CLOSURE || k == YK_TYPE_RAW_ARRAY || k == YK_TYPE_CALLBACK_HANDLE;
}

static inline const YkTypeDesc* ykrt_obj_type_desc(const YkObjHeader* hdr) {
    const YkConcreteBinding* binding = ykrt_obj_binding(hdr);
    if (binding)
        return binding->layout;
    return (hdr != NULL) ? (const YkTypeDesc*)(hdr->desc_and_mark & YKRT_GC_DESC_MASK) : NULL;
}

static inline void ykrt_obj_set_desc(YkObjHeader* hdr, const YkTypeDesc* td) {
    hdr->gc_link &= ~YKRT_CONCRETE_BIT;
    hdr->desc_and_mark = ((uintptr_t)td & YKRT_GC_DESC_MASK) | (hdr->desc_and_mark & ~YKRT_GC_DESC_MASK);
}

void ykrt_register_vm(const YkVmHooks* hooks);
YkCoroSignal ykrt_coro_checkpoint(YkSpace* space, YkVmVersionHeader* owner, const YkCoroFrameDesc* desc, void** payload);
YkCoroSignal ykrt_coro_signal(const YkSpace* space);

/*
 * 执行资格与构造边界（D9、D12，core/exec_eligibility.c）：
 * 失败来源的标记按对象类型的声明模块判定；闭包按创建它的实例或版本判定
 */
typedef int (*YkFailedDescPredFn)(void* ctx, const YkTypeDesc* td);
void ykrt_mark_failed_source_objects(YkSpace* space, YkFailedDescPredFn pred, void* ctx);
void ykrt_mark_txn_born_failed(YkSpace* space, const char* const* module_names, size_t module_count);
void ykrt_closure_check_eligible(YkSpace* space, const YkClosure* closure);

/*
 * 空间内名义类型的表示契约（D11，core/type_rep.c）：预检时按批暂存，进入初始化前一次性确定，失败时丢弃暂存
 */
YkStatus ykrt_type_rep_stage(YkSpace* space, const char* module_name, const YkTypeRepDesc* reps, uint32_t count);
void ykrt_type_rep_commit_staged(YkSpace* space);
void ykrt_type_rep_discard_staged(YkSpace* space);
YkClosure* ykrt_vm_closure_new(YkSpace* space, void* env, void* vm_ctx, uint32_t param_count, const char* type_sig);
YkStatus ykrt_check_native_return(YkSpace* space, const char* module_name, const char* func_label, const char* ret_sig, size_t ret_sig_len, const void* ret_ptr, char* err_buf, size_t err_cap);
YkStatus ykrt_host_verify_hot_swap_contracts(YkSpace* space, const YkHotSwapOverlayOps* overlay);
void ykrt_host_bindings_fail_load(YkSpace* space, const char* module_name);
void ykrt_gc_scan_value(const void* base, const YkTypeDesc* td, YkRootVisitFn visitor, void* ctx);
void ykrt_space_set_error(YkSpace* space, const char* message);
void ykrt_space_format_error(YkSpace* space, const char* fmt, ...);
int ykrt_space_has_active_frames(const YkSpace* space);
int ykrt_space_has_aot_module(const YkSpace* space, const char* module_name);
int ykrt_space_has_module(const YkSpace* space, const char* module_name);
YkStatus ykrt_space_resolve_import_func(YkSpace* space, const char* importer_name, const char* target_module, const char* symbol_key, uint64_t expected_sig_hash, int for_bytecode, int* out_is_aot, YkAotFuncFn* out_aot_frame_entry,
                                        void** out_aot_native_entry, uint32_t* out_aot_inst_id, void** out_vm_module, uint32_t* out_vm_func_idx);
YkStatus ykrt_space_verify_type_contract(YkSpace* space, const char* importer_name, const char* target_module, const char* type_key, uint64_t expected_hash, int for_bytecode);
YkStatus ykrt_space_verify_body_contract(YkSpace* space, const char* importer_name, const char* target_module, const char* body_key, uint64_t expected_hash, int for_bytecode);
YkStatus ykrt_space_validate_and_bind_host_contracts(YkSpace* space, const char* module_name, uint32_t mod_type_count, const YkTypeContractDesc* mod_types, uint32_t native_req_count, const YkNativeReqDesc* native_reqs,
                                                     YkBoundNative* out_bound_natives);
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
                                                YkAotFuncFn* out_aot_frame_entry, void** out_aot_native_entry, uint32_t* out_aot_inst_id, void** out_vm_module, uint32_t* out_vm_func_idx);
YkStatus ykrt_space_verify_aot_importers_for_hot_swap(YkSpace* space, const YkHotSwapOverlayOps* overlay, const YkProvenBodyTransition* transitions, size_t transition_count);
int ykrt_space_prepare_proven_body_overrides(YkSpace* space, const YkProvenBodyTransition* transitions, size_t transition_count);
void ykrt_space_discard_proven_body_overrides(YkSpace* space);
void ykrt_space_commit_proven_body_overrides(YkSpace* space, const YkHotSwapOverlayOps* overlay);
void ykrt_space_rebind_aot_vm_imports(YkSpace* space);
int ykrt_space_has_live_instances_of_desc(const YkSpace* space, const YkTypeDesc* td);
int ykrt_space_has_live_implementor_of_iface(const YkSpace* space, uint64_t iface_id);
/* 候选视图：存量对象、兼容闭包与复合值根切换到候选描述符并记录撤销日志（日志在结束前是 GC 临时根） */
YkStatus ykrt_space_begin_candidate_migrations(YkSpace* space, const YkDescMigrationPair* td_pairs, size_t td_pair_count, YkClosureMigrateFn clo_fn, void* clo_ctx, YkHeapMigrationUndo** out_undo);
void ykrt_space_end_candidate_migrations(YkSpace* space, YkHeapMigrationUndo* undo, int rollback);
YkStatus ykrt_space_begin_candidate_aot_vm_imports(YkSpace* space, YkAotVmImportSnapshot** out_snap);
void ykrt_space_end_candidate_aot_vm_imports(YkSpace* space, YkAotVmImportSnapshot* snap, int rollback);
YkStatus ykrt_space_run_protected(YkSpace* space, YkStatus (*init_cb)(YkSpace* space, void* ctx), void* ctx);
/* 调用桥的临时缓冲区，正常离开时显式释放，panic 时回卷到当前入口的水位 */
void* ykrt_call_buffer_alloc(YkSpace* space, size_t bytes);
void ykrt_call_buffer_free(void* buffer);
/* 核心侧热替换事务记录：进入候选视图前开启，提交或回滚后结束（见 core/hot_swap_txn.h） */
void ykrt_hot_swap_txn_begin(YkSpace* space);
void ykrt_hot_swap_txn_end(YkSpace* space, int commit);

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
