#ifndef YKRT_CORE_SPACE_INTERNAL_H
#define YKRT_CORE_SPACE_INTERNAL_H

#include "core/vm_bridge.h"

#include <setjmp.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct YkLoadedImage YkLoadedImage;
typedef struct YkAotModuleInstance YkAotModuleInstance;

typedef struct YkVmImportTarget {
    void* vm_module;
    uint32_t vm_func_idx;
} YkVmImportTarget;

typedef struct YkGcVersionWork {
    void* vm_version;
    uint32_t aot_inst_id;
} YkGcVersionWork;

typedef enum YkNativeValProvideKind {
    YK_PROVIDE_VALUE = 1,
    YK_PROVIDE_REF = 2,
    YK_PROVIDE_CONSTRUCT = 3
} YkNativeValProvideKind;

typedef struct YkStoredHostArg {
    YkHostArgKind kind;
    char* type_sig;
    uint8_t* val_bytes;
    size_t val_size;
    char* utf8_str;
    uint32_t utf8_len;
    void* ref_obj;
} YkStoredHostArg;

typedef struct YkNativeValProvider {
    char* name;
    YkNativeValProvideKind kind;
    char* type_sig;
    uint8_t* val_bytes;
    size_t val_size;
    void* ref_obj;
    char* ctor_qualified_type;
    uint32_t ctor_arg_count;
    YkStoredHostArg* ctor_args;
} YkNativeValProvider;

struct YkNativeBinding {
    YkSpace* space;
    YkNativeExFn fn;
    YkSuspendFn suspend_fn;
    char* suspend_result;
    void* user_data;
    YkHostCleanupFn cleanup;
    uint32_t refs;
    uint32_t suspend_size;
    uint32_t suspend_align;
};

/* 标准库原语由 core 提供，装载时同样核对声明的签名和挂起能力 */
typedef struct YkStdPrimitive {
    const char* name;
    YkNativeFn fn;
    uint8_t is_suspend;
    const char* return_type;
    uint32_t param_count;
    const char* const* param_types;
} YkStdPrimitive;

typedef struct YkNativeEntry {
    char* name;
    YkNativeFn fn;
    YkNativeBinding* binding;
    const YkStdPrimitive* primitive;
    uint8_t is_val;
    uint32_t param_count;
    char** param_types;
    char* return_type;
} YkNativeEntry;

typedef struct YkCallBuffer YkCallBuffer;

typedef struct YkUnwindEntry {
    jmp_buf buf;
    struct YkUnwindEntry* prev;
    YkFrame* frame_watermark;
    struct YkActiveCallbackCall* active_cb_watermark;
    size_t enter_depth;
    uint32_t native_depth_watermark;
    uint32_t singleton_init_watermark;
    uint32_t ctor_watermark;
    void* vm_frame_watermark;
    YkCallBuffer* buffer_watermark;
    void* entry_allocation;
} YkUnwindEntry;

#define YKRT_GC_NUM_SIZE_CLASSES 23u

typedef struct YkGcFreeSlot {
    uintptr_t zero_tag; /* 清扫阶段区分空闲槽（0）与存活对象（非 0 TypeDesc 指针） */
    struct YkGcFreeSlot* next;
} YkGcFreeSlot;

typedef struct YkGcSlabBlock {
    struct YkGcSlabBlock* next;
    struct YkGcSlabBlock* prev;
    YkGcFreeSlot* free_head;
    uint32_t class_idx;
    uint32_t slot_size;
    uint32_t slot_count;
    uint32_t live_count;
    uint32_t bump_idx;
    uint32_t pad;
    uint8_t data[1];
} YkGcSlabBlock;

typedef struct YkGcLargeBlock {
    struct YkGcLargeBlock* next;
    size_t payload_size;
    size_t alloc_bytes;
    YkObjHeader* payload;
} YkGcLargeBlock;

typedef struct YkHostContextSlot {
    const void* key;
    void* context;
    YkHostCleanupFn cleanup;
} YkHostContextSlot;

typedef struct YkExplicitRoot {
    void* obj;
    uint32_t ref_count;
} YkExplicitRoot;

typedef struct YkHostClosureEnv {
    YkObjHeader header;
    YkHostClosureFn fn;
    void* user_data;
    YkHostCleanupFn cleanup;
    char* owned_type_sig;
    uint32_t captured_ref_count;
    uint16_t ret_offset;
    uint16_t ret_len;
    void* captured_refs[1];
} YkHostClosureEnv;

typedef struct YkPendingHostCleanup {
    YkHostCleanupFn cleanup;
    void* user_data;
} YkPendingHostCleanup;

#define YKRT_CALLBACK_POOL_CAPACITY 512u

typedef struct YkCallbackHandle {
    YkObjHeader header;
    YkClosure* closure;
    int32_t slot_id;
    uint8_t closed;
    uint8_t pad[3];
} YkCallbackHandle;

typedef struct YkActiveCallbackCall {
    struct YkActiveCallbackCall* prev;
    YkCallbackHandle* handle;
    YkClosure* closure;
} YkActiveCallbackCall;

typedef struct YkSynthArrayDescEntry {
    char* elem_type_sig;
    char* runtime_name;
    YkTypeDesc desc;
} YkSynthArrayDescEntry;

typedef struct YkProvenBodyOverride {
    char* importer_module;
    char* provider_module;
    char* body_key;
    uint64_t effective_hash;
} YkProvenBodyOverride;

typedef struct YkSigAbiLayout {
    uint32_t size;
    uint32_t align;
    uint8_t is_ref;
    uint8_t allows_null;
    uint64_t ref_type_id;
} YkSigAbiLayout;

typedef struct YkImplicitCallBinding YkImplicitCallBinding;

/* 热替换候选视图撤销日志项：存量对象或闭包、复合值根描述符及其旧值 */
typedef struct YkHeapUndoEntry {
    YkObjHeader* obj;
    YkValueRoot* value_root;
    YkTypeDesc* owned_desc;
    const YkTypeDesc* old_desc;
    void* old_vm_ctx;
    const char* old_type_sig;
    YkConcreteBinding* old_binding;
} YkHeapUndoEntry;

struct YkHeapMigrationUndo {
    YkHeapUndoEntry* entries;
    size_t count;
};

struct YkValueRoot {
    YkSpace* space;
    struct YkValueRoot* prev;
    struct YkValueRoot* next;
    char* type_sig;
    size_t value_size;
    size_t value_align;
    uint8_t* data;
    void* data_alloc;
    const YkTypeDesc* gc_desc;
    YkTypeDesc* owned_descs;
    uint32_t owned_desc_count;
};

struct YkSpace {
    char last_error[512];
    YkFrame* top_frame;
    volatile int64_t thread_state;
    struct YkCoroScheduler* scheduler;
    YkConcreteNode** concrete_nodes;
    size_t concrete_capacity;
    size_t concrete_count;
    uint32_t enter_depth;
    uint32_t native_depth;
    uint32_t vm_max_frames;
    uintptr_t stack_low_limit;
    uintptr_t stack_high_limit;
    void* vm_state;

    /* AOT 装载实例表（按实例号索引，0 号保留，实例物理释放后实例号才可复用）与活跃实例列表 */
    YkAotModuleInstance** aot_instances;
    uint32_t aot_instance_cap;
    uint32_t aot_next_id_hint;
    YkAotModuleInstance** aot_active;
    uint32_t aot_active_count;
    uint32_t aot_active_cap;
    YkUnwindEntry* unwind_top;
    YkCallBuffer* call_buffers;
    YkActiveCallbackCall* active_callbacks;

    /* 空间级宿主上下文槽 */
    YkHostContextSlot* host_contexts;
    uint32_t host_context_count;
    uint32_t host_context_cap;

    /* 原生函数、@Native val 提供项与宿主类型契约按空间注册表 */
    YkNativeEntry* natives;
    uint32_t native_count;
    uint32_t native_cap;
    YkNativeValProvider* val_providers;
    uint32_t val_provider_count;
    uint32_t val_provider_cap;
    YkHostTypeSpec* host_types;
    uint32_t host_type_count;
    uint32_t host_type_cap;

    /* 空间级 @External 权限、搜索目录与已加载外部 DLL 句柄（新建空间默认禁用） */
    int external_enabled;
    wchar_t** external_search_dirs;
    uint32_t external_search_dir_count;
    uint32_t external_search_dir_cap;
    void** external_dlls;
    uint32_t external_dll_count;
    uint32_t external_dll_cap;

    /* 宿主 panic 钩子 */
    YkPanicHookFn panic_hook;
    void* panic_hook_user_data;

    /* 非移动标记-清除 GC 与分档块分配器状态 */
    YkGcSlabBlock* gc_partial_slabs[YKRT_GC_NUM_SIZE_CLASSES];
    YkGcSlabBlock* gc_full_slabs[YKRT_GC_NUM_SIZE_CLASSES];
    YkGcLargeBlock* gc_large_blocks;
    YkObjHeader* gc_objects;
    YkObjHeader** gc_mark_stack;
    size_t gc_mark_cap;
    size_t gc_mark_top;
    YkGcVersionWork* gc_version_stack;
    size_t gc_version_cap;
    size_t gc_version_top;
    uint32_t gc_version_epoch;
    /* 本空间 NativeHandle 的类型描述符副本：句柄头部指向它，借此在常数时间内确认句柄所属空间 */
    YkTypeDesc native_handle_desc;
    YkExplicitRoot* explicit_roots;
    uint32_t explicit_root_count;
    uint32_t explicit_root_cap;
    size_t gc_live_objects;
    size_t gc_live_bytes;
    size_t gc_total_alloc_bytes;
    size_t gc_total_freed_bytes;
    size_t gc_count;
    size_t gc_threshold_bytes;
    size_t gc_heap_blocks_bytes;
    int gc_stress;
    int in_finalizer;
    int in_host_cleanup;
    YkValueRoot* value_roots;
    YkPendingHostCleanup* pending_host_cleanups;
    uint32_t pending_host_cleanup_count;
    uint32_t pending_host_cleanup_cap;
    YkSynthArrayDescEntry** synth_array_descs;
    uint32_t synth_array_desc_count;
    uint32_t synth_array_desc_cap;

    /* 单例初始化状态栈（panic 回卷时标记为永久失败）、热替换临时视图与空间确定性身份哈希状态 */
    YkSingletonSlot** singleton_init_stack;
    uint32_t singleton_init_len;
    uint32_t singleton_init_cap;
    /* 未完成的构造调用（D12）：回卷越过登记时对象标记为构造失败；栈中对象同时是 GC 根 */
    YkObjHeader** ctor_stack;
    uint32_t ctor_len;
    uint32_t ctor_cap;
    /* 空间内名义类型的表示契约（D11）：按 TypeId 开放寻址的已确定表，以及本次装载或热替换暂存的新表示 */
    struct YkTypeRepEntry* type_reps;
    uint32_t type_rep_count;
    uint32_t type_rep_cap;
    struct YkTypeRepEntry* type_reps_staged;
    uint32_t type_rep_staged_count;
    uint32_t type_rep_staged_cap;
    uint64_t identity_rng_state;
    const YkHotSwapOverlayOps* hot_swap_overlay;
    const YkHeapMigrationUndo* hot_swap_undo;
    uint64_t hot_swap_generation;
    /* 进行中的热替换事务号（0 表示无事务）、事务序号与事务期间销毁、待事务结束释放的复合值根 */
    uint64_t hot_swap_txn_id;
    uint64_t hot_swap_txn_serial;
    YkValueRoot* txn_deferred_roots;
    YkProvenBodyOverride* proven_body_overrides;
    uint32_t proven_body_override_count;
    uint32_t proven_body_override_cap;
    YkProvenBodyOverride* pending_body_overrides;
    uint32_t pending_body_override_count;

    /* 显式导出函数调用句柄与一次性调用隐式契约保护表（B8-7） */
    YkFuncHandle** func_handles;
    uint32_t func_handle_count;
    uint32_t func_handle_cap;
    YkImplicitCallBinding* implicit_call_bindings;
    uint32_t implicit_call_binding_count;
    uint32_t implicit_call_binding_cap;
};

static inline uint8_t ykrt_obj_mark(const YkObjHeader* hdr) {
    return (hdr != NULL) ? (uint8_t)(hdr->desc_and_mark & YKRT_GC_MARK_MASK) : 0u;
}

static inline void ykrt_obj_set_mark(YkObjHeader* hdr, uint8_t mark) {
    if (hdr != NULL) {
        hdr->desc_and_mark = (hdr->desc_and_mark & ~YKRT_GC_MARK_MASK) | ((uintptr_t)mark & YKRT_GC_MARK_MASK);
    }
}

#define YKRT_COMPARABLE_ANYREF_TYPE_HASH 0x3FDEBAA1CABDD136ULL

/* 类对象身份哈希字的最高位：热替换事务期间分配的对象（身份哈希只用低 31 位） */
#define YKRT_OBJ_ID_TXN_BORN 0x80000000u
#define YKRT_OBJ_ID_HASH_MASK 0x7FFFFFFFu

void ykrt_ctor_unwind_to(YkSpace* space, uint32_t watermark);
void ykrt_ctor_visit_roots(YkSpace* space, YkRootVisitFn visitor, void* ctx);
void ykrt_eligibility_destroy_space(YkSpace* space);
void ykrt_txn_born_note_alloc(YkSpace* space, YkObjHeader* hdr, const YkTypeDesc* td);
void ykrt_txn_born_clear_all(YkSpace* space);
void ykrt_type_rep_destroy_space(YkSpace* space);

int32_t ykrt_string_cmp(const YkString* a, const YkString* b);
void ykrt_space_enter(YkSpace* space);
void ykrt_space_leave(YkSpace* space);
YkStatus ykrt_space_check_thread_access(YkSpace* space);
/* 当前线程是否允许改写空间状态（含 last_error），供参数错误诊断前判断 */
int ykrt_space_thread_owns(const YkSpace* space);
uint32_t ykrt_space_bound_thread(const YkSpace* space);
int ykrt_space_bind_tasks(YkSpace* space, int enable);
const YkVmHooks* ykrt_vm_hooks(void);
void ykrt_gc_scan_object(const YkObjHeader* hdr, YkRootVisitFn visitor, YkVersionVisitFn version, void* ctx);
/* 仅核对线程归属（固定线程不符返回拒绝，其他线程正在执行时终止进程），不涉及 Finalizer 状态 */
YkStatus ykrt_space_check_thread_affinity(YkSpace* space);
/* 释放类入口（解除显式根、销毁复合值根、释放调用句柄）的门禁：宿主 cleanup 中允许，Finalizer 中拒绝 */
YkStatus ykrt_space_check_release_access(YkSpace* space);
/* 在宿主清理上下文中调用 cleanup：期间修改类入口一律被门禁拒绝 */
void ykrt_run_host_cleanup(YkSpace* space, YkHostCleanupFn cleanup, void* user_data);
/* 公开入口的线程门禁：被固定到其他线程时返回拒绝且不改写 last_error 与任何空间状态 */
#define YKRT_GATE_OR_RETURN(space)                                                                                                                                                                                                             \
    do {                                                                                                                                                                                                                                       \
        YkStatus ykrt_gate_st_ = ykrt_space_check_thread_access(space);                                                                                                                                                                        \
        if (ykrt_gate_st_ != YK_OK) {                                                                                                                                                                                                          \
            return ykrt_gate_st_;                                                                                                                                                                                                              \
        }                                                                                                                                                                                                                                      \
    } while (0)
void ykrt_space_format_error(YkSpace* space, const char* fmt, ...);
YkStatus ykrt_register_primitives(YkSpace* space, const YkStdPrimitive* entries, size_t count);
void ykrt_gc_init_space(YkSpace* space);
void ykrt_gc_destroy_space(YkSpace* space);
void ykrt_gc_destroy_roots(YkSpace* space);
int ykrt_gc_reserve_host_cleanup(YkSpace* space);
void ykrt_value_root_free_node(YkValueRoot* root);
YkStatus ykrt_value_root_new(YkSpace* space, const char* type_sig, const void* initial_value, YkValueRoot** out_root);
void ykrt_native_binding_release(YkNativeBinding* binding);
YkStatus ykrt_invoke_export(YkSpace* space, int is_aot, const YkModuleDesc* aot_desc, const char* vm_mod_name, const char* symbol_key, void* args, void* ret);
extern const YkVMethodEntry g_yk_default_base_vtable[YK_BASE_VTABLE_COUNT];
extern const YkTypeDesc g_yk_anyref_slot_type_desc;
extern const YkTypeDesc g_yk_host_closure_env_type_desc;
extern const YkTypeDesc g_yk_callback_handle_type_desc;
int ykrt_space_external_enabled(const YkSpace* space);
int64_t ykrt_callback_address(YkSpace* space, YkCallbackHandle* handle);
uint8_t ykrt_callback_is_closed(const YkCallbackHandle* handle);
void ykrt_callback_close(YkSpace* space, YkCallbackHandle* handle);
void ykrt_callback_sweep_orphan(YkSpace* space, YkCallbackHandle* handle);
void ykrt_callback_destroy_space(YkSpace* space);
void ykrt_scan_vm_roots(YkSpace* space, YkRootVisitFn visitor, YkVersionVisitFn ver_visitor, void* ctx);
void ykrt_trace_retired_vm_version(YkSpace* space, void* version, YkRootVisitFn visitor, YkVersionVisitFn ver_visitor, void* ctx);
void ykrt_release_unmarked_vm_versions(YkSpace* space, uint32_t epoch);
void ykrt_vm_closure_trampoline(YkSpace* space, void* env, void* vm_ctx, const void* args, void* ret);
void ykrt_call_vm_vmethod(YkSpace* space, void* vm_module, uint32_t vm_func_idx, void* args, void* ret);

YkStatus ykrt_image_acquire_from_memory(YkSpace* space, const uint8_t* data, size_t size, YkLoadedImage** out_image);
YkStatus ykrt_image_acquire_from_file(YkSpace* space, const wchar_t* full_path, YkLoadedImage** out_image);
void ykrt_image_release(YkLoadedImage* image);
const YkModuleDesc* ykrt_image_desc(const YkLoadedImage* image);
YkStatus ykrt_yklib_select_runtime_payload(const uint8_t* yklib_data, size_t yklib_size, int prefer_aot, int allow_fallback, int vm_available, const uint8_t** out_payload, size_t* out_payload_size, char* err_buf, size_t err_cap);

uint64_t ykrt_compute_array_class_type_id(const char* elem_sig, size_t elem_len);
static inline int ykrt_valid_unicode_scalar(int64_t code) {
    return code >= 0 && code <= 0x10FFFF && (code < 0xD800 || code > 0xDFFF);
}
int ykrt_resolve_sig_abi_layout(const YkSpace* space, const char* loading_mod, uint32_t loading_type_count, const YkTypeContractDesc* loading_types, const char* sig, size_t sig_len, uint32_t depth, YkSigAbiLayout* out);
const YkTypeContractDesc* ykrt_find_type_contract_in_space_or_loading(const YkSpace* space, const char* loading_mod, uint32_t loading_type_count, const YkTypeContractDesc* loading_types, const char* qname, size_t qname_len);
const YkModuleDesc* ykrt_find_loaded_aot_module(const YkSpace* space, const char* module_name);
int ykrt_find_loaded_host_export_funcs(const YkSpace* space, const char* module_name, int* out_is_aot, const YkModuleDesc** out_aot_desc, const YkHostExportFuncDesc** out_funcs, uint32_t* out_count);
YkStatus ykrt_run_protected_export_call(YkSpace* space, int is_aot, const YkModuleDesc* aot_desc, const char* vm_mod_name, const char* symbol_key, void* args, void* ret, void* heap_args_to_free);
YkStatus ykrt_run_protected_aot_fn(YkSpace* space, YkAotFuncFn fn, uint32_t inst_id, void* args, void* ret);
void ykrt_space_debug_version_stats(const YkSpace* space, uint32_t* out_active_aot, uint32_t* out_retired_aot, uint32_t* out_retired_vm);
YkStatus ykrt_run_protected_vm_test_entry(YkSpace* space, const char* module_name, const char* entry_symbol);
YkStatus ykrt_run_protected_closure_entry(YkSpace* space, YkClosure* closure, void* args, void* ret);

#ifdef __cplusplus
}
#endif

#endif
