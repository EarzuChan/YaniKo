#ifndef YKRT_VM_VM_INTERNAL_H
#define YKRT_VM_VM_INTERNAL_H

#include "core/vm_bridge.h"
#include "vm/ykb_internal.h"

#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* yk_tests 以 YK_FAULT_TEST 再编译一份解释器与热替换模块，内部非 static 符号须改名以免与 ykrt_vm 库重复 */
#ifdef YK_FAULT_TEST
#define ykvm_free_loaded_module ykvm_fault_free_loaded_module
#define ykvm_retire_loaded_module ykvm_fault_retire_loaded_module
#define ykvm_invoke_entry ykvm_fault_invoke_entry
#define ykvm_materialize_native_global ykvm_fault_materialize_native_global
#define ykvm_hot_replace_modules ykvm_fault_hot_replace_modules
#endif

typedef union YkVmValue {
    int8_t i8;
    int16_t i16;
    int32_t i32;
    int64_t i64;
    uint8_t u8;
    uint16_t u16;
    uint32_t u32;
    uint64_t u64;
    float f32;
    double f64;
    uint8_t b;
    void* ptr;
} YkVmValue;

typedef struct YkVmLoadedModule YkVmLoadedModule;

typedef struct YkVmTrampolineTarget {
    YkVmLoadedModule* lm;
    uint32_t func_idx;
    uint8_t prepend_env;
} YkVmTrampolineTarget;

typedef struct YkVmBoundImport {
    uint8_t is_aot;
    uint32_t aot_inst_id;
    YkAotFuncFn aot_frame_entry;
    YkVmLoadedModule* vm_mod;
    uint32_t vm_func_idx;
} YkVmBoundImport;

/* 热替换转发目标：直接指向最终解析到的版本与槽位，避免旧版本经中间死版本链式挂住 */
typedef struct YkVmForward {
    YkVmLoadedModule* lm;
    uint32_t idx;
} YkVmForward;

struct YkVmLoadedModule {
    YkVmVersionHeader ver;
    YkVmModule* module;
    YkVmValue* globals;
    uint8_t* global_states;
    uint8_t* global_agg_mem;
    uint8_t* global_agg_alloc;
    YkString** const_strings;
    YkBoundNative* natives;
    void** externals;
    YkVmBoundImport* imports;
    YkSingletonSlot* singletons;
    YkVmTrampolineTarget* closure_targets;
    uint8_t initializing;
    uint8_t failed;
    uint8_t retired_hot_swap;
    uint8_t forwarded;
    YkVmForward* global_fwd;
    YkVmForward* singleton_fwd;
    YkVmForward* func_fwd;
};

#define YKVM_FRAME_CHUNK_CAP 64u

typedef struct YkVmExecFrame {
    struct YkVmExecFrame* prev;
    YkFrame yk_frame;
    const YkVmModule* module;
    const YkVmFunction* fn;
    YkVmLoadedModule* loaded_mod;
    YkSingletonSlot* init_singleton_slot;
    uint32_t pc;
    size_t fp;
    size_t agg_base;
    size_t callee_top;
    size_t next_agg_base;
    size_t saved_reg_top;
    size_t saved_agg_top;
    uint16_t ret_reg;
    uint8_t has_ret_agg;
    size_t ret_agg_off;
    uint32_t chunk_idx;
    uint32_t slot_idx;
} YkVmExecFrame;

typedef struct YkVmFrameChunk {
    YkVmExecFrame frames[YKVM_FRAME_CHUNK_CAP];
} YkVmFrameChunk;

typedef struct YkVmSpaceState {
    YkVmLoadedModule** modules;
    uint32_t module_count;
    uint32_t module_cap;
    YkVmLoadedModule** retired_modules;
    uint32_t retired_count;
    uint32_t retired_cap;
    YkVmLoadedModule** pending_old_modules;
    uint32_t pending_old_count;
    YkVmValue* reg_stack;
    size_t reg_cap;
    size_t reg_top;
    uint8_t* agg_stack;
    uint8_t* agg_stack_alloc;
    size_t agg_cap;
    size_t agg_top;
    YkVmFrameChunk** frame_chunks;
    uint32_t frame_chunk_count;
    uint32_t frame_chunk_cap;
    uint32_t frame_depth;
    YkVmExecFrame* exec_frame_top;
} YkVmSpaceState;

static inline size_t align_up_sz(size_t v, size_t a) {
    if (a <= 1u) {
        return v;
    }
    return (v + a - 1u) & ~(a - 1u);
}

static inline int is_agg_kind(YkTypeKind k) {
    return k == YK_TYPE_STRUCT || k == YK_TYPE_ARRAY || k == YK_TYPE_RANGE || k == YK_TYPE_ENUM || k == YK_TYPE_NULLABLE_VALUE;
}

static inline int is_ref_kind(YkTypeKind k) {
    return k == YK_TYPE_STRING || k == YK_TYPE_CLASS || k == YK_TYPE_INTERFACE || k == YK_TYPE_ANYREF || k == YK_TYPE_NATIVE_WRAPPER || k == YK_TYPE_CLOSURE || k == YK_TYPE_RAW_ARRAY || k == YK_TYPE_CALLBACK_HANDLE;
}

static inline uint64_t vm_expected_ref_type_id(const YkTypeDesc* td) {
    if (td == NULL) {
        return 0ULL;
    }
    if (td->kind == YK_TYPE_STRING) {
        return YK_STRING_TYPE_ID;
    }
    if (td->kind == YK_TYPE_ANYREF) {
        return YK_ANYREF_TYPE_ID;
    }
    if (td->kind == YK_TYPE_NATIVE_WRAPPER) {
        return YK_NATIVE_HANDLE_TYPE_ID;
    }
    if (td->kind == YK_TYPE_CLOSURE) {
        return YK_CLOSURE_TYPE_ID;
    }
    return td->type_id;
}

void ykvm_free_loaded_module(YkVmLoadedModule* lm);
void ykvm_retire_loaded_module(YkVmSpaceState* st, YkVmLoadedModule* lm);
YkStatus ykvm_invoke_entry(YkSpace* space, YkVmSpaceState* st, YkVmLoadedModule* lm, uint32_t fn_idx, void* args, void* ret, int32_t* out_int_ret);
/* 物化单个 @Native val 槽并维护就绪状态（首次装载与热替换新增项共用） */
YkStatus ykvm_materialize_native_global(YkSpace* space, YkVmLoadedModule* lm, uint32_t gi);
YkStatus ykvm_hot_replace_modules(YkSpace* space, void* vm_state, const YkBytecodePatch* patches, size_t patch_count, const YkProvenBodyTransition* transitions, size_t transition_count);

#ifdef __cplusplus
}
#endif

#endif
