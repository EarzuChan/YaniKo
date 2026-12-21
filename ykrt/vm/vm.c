#include "vm/vm_internal.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 提交后转发链已折叠为一跳；候选视图期间旧版本临时转发到候选版本，因此按链解析到第一个未转发槽位 */
static void vm_resolve_forwarded_global(YkVmLoadedModule* lm, uint32_t gi, YkVmLoadedModule** out_lm, uint32_t* out_gi) {
    while (lm->forwarded != 0u && lm->global_fwd != NULL && gi < lm->module->global_count && lm->global_fwd[gi].lm != NULL) {
        const YkVmForward* f = &lm->global_fwd[gi];
        lm = f->lm;
        gi = f->idx;
    }
    *out_lm = lm;
    *out_gi = gi;
}

static void vm_resolve_forwarded_singleton(YkVmLoadedModule* lm, uint32_t si, YkVmLoadedModule** out_lm, uint32_t* out_si) {
    while (lm->forwarded != 0u && lm->singleton_fwd != NULL && si < lm->module->singleton_count && lm->singleton_fwd[si].lm != NULL) {
        const YkVmForward* f = &lm->singleton_fwd[si];
        lm = f->lm;
        si = f->idx;
    }
    *out_lm = lm;
    *out_si = si;
}

static void vm_resolve_forwarded_func(YkVmLoadedModule* lm, uint32_t fi, YkVmLoadedModule** out_lm, uint32_t* out_fi) {
    while (lm->forwarded != 0u && lm->func_fwd != NULL && fi < lm->module->func_count && lm->func_fwd[fi].lm != NULL) {
        const YkVmForward* f = &lm->func_fwd[fi];
        lm = f->lm;
        fi = f->idx;
    }
    *out_lm = lm;
    *out_fi = fi;
}

_Noreturn static void vm_panic_global_unready(YkSpace* space, const YkVmLoadedModule* lm, uint32_t gi) {
    char msg[256];
    const char* mod_name = (lm != NULL && lm->module != NULL && lm->module->name != NULL) ? lm->module->name : "<module>";
    if (lm == NULL || lm->failed != 0u) {
        snprintf(msg, sizeof(msg), "cannot access top-level state of failed module '%s'", mod_name);
        yk_panic(space, msg);
    }
    const char* gname = (lm->module != NULL && lm->module->global_descs != NULL && gi < lm->module->global_count && lm->module->global_descs[gi].name != NULL) ? lm->module->global_descs[gi].name : "<global>";
    if (lm->retired_hot_swap != 0u) {
        /* D3：旧代码访问新版本中已删除的顶层变量 */
        snprintf(msg, sizeof(msg), "top-level variable '%s' of module '%s' no longer exists after hot-replace", gname, mod_name);
        yk_panic(space, msg);
    }
    uint8_t state = (lm->global_states != NULL && lm->module != NULL && gi < lm->module->global_count) ? lm->global_states[gi] : (uint8_t)YK_GLOBAL_UNINIT;
    if (state == (uint8_t)YK_GLOBAL_INITIALIZING) {
        snprintf(msg, sizeof(msg), "top-level variable '%s' referenced during its own initialization", gname);
    } else {
        snprintf(msg, sizeof(msg), "top-level variable '%s' referenced before initialization", gname);
    }
    yk_panic(space, msg);
}

static int32_t lookup_line(const YkVmFunction* fn, uint32_t pc) {
    if (fn->line_count == 0 || fn->lines == NULL) {
        return 1;
    }
    uint32_t lo = 0;
    uint32_t hi = fn->line_count;
    while (lo + 1u < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (fn->lines[mid].pc <= pc) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return (int32_t)fn->lines[lo].line;
}

static int ensure_reg_stack(YkVmSpaceState* st, size_t needed) {
    if (needed <= st->reg_cap) {
        return 1;
    }
    size_t new_cap = st->reg_cap == 0 ? 4096u : st->reg_cap;
    while (new_cap < needed) {
        new_cap *= 2u;
    }
    YkVmValue* grown = (YkVmValue*)realloc(st->reg_stack, sizeof(YkVmValue) * new_cap);
    if (grown == NULL) {
        return 0;
    }
    memset(grown + st->reg_cap, 0, sizeof(YkVmValue) * (new_cap - st->reg_cap));
    st->reg_stack = grown;
    st->reg_cap = new_cap;
    return 1;
}

static int ensure_agg_stack(YkVmSpaceState* st, size_t needed) {
    if (needed <= st->agg_cap) {
        return 1;
    }
    size_t new_cap = st->agg_cap == 0 ? 65536u : st->agg_cap;
    while (new_cap < needed) {
        if (new_cap > (SIZE_MAX / 2u)) {
            return 0;
        }
        new_cap *= 2u;
    }
    const size_t kAlign = 4096u;
    if (new_cap > (SIZE_MAX - (kAlign - 1u))) {
        return 0;
    }
    uint8_t* raw = (uint8_t*)malloc(new_cap + (kAlign - 1u));
    if (raw == NULL) {
        return 0;
    }
    uint8_t* aligned = (uint8_t*)(((uintptr_t)raw + (uintptr_t)(kAlign - 1u)) & ~(uintptr_t)(kAlign - 1u));
    if (st->agg_stack != NULL && st->agg_cap > 0u) {
        memcpy(aligned, st->agg_stack, st->agg_cap);
    }
    memset(aligned + st->agg_cap, 0, new_cap - st->agg_cap);
    free(st->agg_stack_alloc);
    st->agg_stack_alloc = raw;
    st->agg_stack = aligned;
    st->agg_cap = new_cap;
    return 1;
}

static void write_mem_val(void* dst, uint8_t subop, YkVmValue val, uint32_t agg_size, const uint8_t* agg_base) {
    switch ((YkVmSubType)subop) {
    case YK_STY_BOOL:
    case YK_STY_I8:
    case YK_STY_U8:
        *(uint8_t*)dst = val.u8;
        break;
    case YK_STY_I16:
    case YK_STY_U16:
        memcpy(dst, &val.u16, 2u);
        break;
    case YK_STY_I32:
    case YK_STY_U32:
    case YK_STY_CHAR:
    case YK_STY_F32:
        memcpy(dst, &val.u32, 4u);
        break;
    case YK_STY_I64:
    case YK_STY_U64:
    case YK_STY_F64:
        memcpy(dst, &val.u64, 8u);
        break;
    case YK_STY_STR:
    case YK_STY_REF:
        memcpy(dst, &val.ptr, sizeof(void*));
        break;
    case YK_STY_UNIT:
        *(uint8_t*)dst = 0u;
        break;
    case YK_STY_AGG:
        if (agg_base != NULL && agg_size > 0) {
            memcpy(dst, agg_base + val.u64, agg_size);
        }
        break;
    default:
        break;
    }
}

static YkVmValue read_mem_val(const void* src, uint8_t subop) {
    YkVmValue v;
    v.u64 = 0;
    switch ((YkVmSubType)subop) {
    case YK_STY_BOOL:
    case YK_STY_I8:
    case YK_STY_U8:
        v.u8 = *(const uint8_t*)src;
        break;
    case YK_STY_I16:
    case YK_STY_U16:
        memcpy(&v.u16, src, 2u);
        break;
    case YK_STY_I32:
    case YK_STY_U32:
    case YK_STY_CHAR:
    case YK_STY_F32:
        memcpy(&v.u32, src, 4u);
        break;
    case YK_STY_I64:
    case YK_STY_U64:
    case YK_STY_F64:
        memcpy(&v.u64, src, 8u);
        break;
    case YK_STY_STR:
    case YK_STY_REF:
        memcpy(&v.ptr, src, sizeof(void*));
        break;
    case YK_STY_UNIT:
        v.u64 = 0u;
        break;
    default:
        break;
    }
    return v;
}

static uint8_t subtype_from_type_kind(YkTypeKind k) {
    switch (k) {
    case YK_TYPE_BOOL:
        return YK_STY_BOOL;
    case YK_TYPE_I8:
        return YK_STY_I8;
    case YK_TYPE_I16:
        return YK_STY_I16;
    case YK_TYPE_I32:
    case YK_TYPE_ENUM_TAG:
        return YK_STY_I32;
    case YK_TYPE_I64:
        return YK_STY_I64;
    case YK_TYPE_U8:
        return YK_STY_U8;
    case YK_TYPE_U16:
        return YK_STY_U16;
    case YK_TYPE_U32:
        return YK_STY_U32;
    case YK_TYPE_U64:
        return YK_STY_U64;
    case YK_TYPE_F32:
        return YK_STY_F32;
    case YK_TYPE_F64:
        return YK_STY_F64;
    case YK_TYPE_CHAR:
        return YK_STY_CHAR;
    case YK_TYPE_STRING:
        return YK_STY_STR;
    case YK_TYPE_CLASS:
    case YK_TYPE_INTERFACE:
    case YK_TYPE_ANYREF:
    case YK_TYPE_NATIVE_WRAPPER:
    case YK_TYPE_CLOSURE:
    case YK_TYPE_RAW_ARRAY:
        return YK_STY_REF;
    case YK_TYPE_STRUCT:
    case YK_TYPE_ARRAY:
    case YK_TYPE_RANGE:
    case YK_TYPE_ENUM:
    case YK_TYPE_NULLABLE_VALUE:
        return YK_STY_AGG;
    default:
        return YK_STY_UNIT;
    }
}

typedef struct YkVmAlignedBuf {
    uint8_t* ptr;
    void* heap_raw;
} YkVmAlignedBuf;

static void vm_free_aligned_buf(YkVmAlignedBuf* buf) {
    if (buf != NULL && buf->heap_raw != NULL) {
        free(buf->heap_raw);
        buf->heap_raw = NULL;
        buf->ptr = NULL;
    }
}

static YkVmAlignedBuf vm_alloc_aligned_buf(YkSpace* space, size_t size, size_t align, uint8_t* stack_buf, size_t stack_cap, YkVmAlignedBuf* cleanup_on_oom, const char* oom_msg) {
    YkVmAlignedBuf out = {NULL, NULL};
    if (align < 1u) {
        align = 1u;
    }
    if (size <= stack_cap && align <= 16u) {
        out.ptr = stack_buf;
        return out;
    }
    size_t slack = (align > 16u) ? (align - 1u) : 0u;
    if (size > (SIZE_MAX - slack)) {
        vm_free_aligned_buf(cleanup_on_oom);
        yk_panic(space, oom_msg);
    }
    size_t alloc_bytes = (size > 0u ? size : 1u) + slack;
    void* raw = malloc(alloc_bytes);
    if (raw == NULL) {
        vm_free_aligned_buf(cleanup_on_oom);
        yk_panic(space, oom_msg);
    }
    uintptr_t addr = (uintptr_t)raw;
    if (align > 16u) {
        addr = (addr + (uintptr_t)(align - 1u)) & ~(uintptr_t)(align - 1u);
    }
    out.ptr = (uint8_t*)addr;
    out.heap_raw = raw;
    return out;
}

static YkVmAlignedBuf vm_prepare_c_args_buf(YkSpace* space, const YkVmSpaceState* st, const YkVmModule* mod, const uint32_t* param_type_indices, uint16_t param_count, size_t arg_base_reg, uint8_t* stack_buf, size_t stack_cap,
                                            size_t* out_args_size) {
    size_t args_size = 0u;
    size_t max_align = 1u;
    for (uint16_t pi = 0u; pi < param_count; ++pi) {
        const YkTypeDesc* ptd = &mod->types[param_type_indices[pi]].desc;
        size_t al = ptd->align > 0 ? ptd->align : 1u;
        size_t sz = ptd->size > 0 ? ptd->size : 1u;
        if (al > max_align) {
            max_align = al;
        }
        args_size = align_up_sz(args_size, al) + sz;
    }
    if (args_size > 0u) {
        args_size = align_up_sz(args_size, max_align);
    }
    *out_args_size = args_size;
    if (args_size == 0u) {
        YkVmAlignedBuf empty = {NULL, NULL};
        return empty;
    }
    YkVmAlignedBuf buf = vm_alloc_aligned_buf(space, args_size, max_align, stack_buf, stack_cap, NULL, "out of memory preparing call args");
    memset(buf.ptr, 0, args_size);
    size_t off = 0u;
    for (uint16_t pi = 0u; pi < param_count; ++pi) {
        const YkTypeDesc* ptd = &mod->types[param_type_indices[pi]].desc;
        size_t al = ptd->align > 0 ? ptd->align : 1u;
        size_t sz = ptd->size > 0 ? ptd->size : 1u;
        off = align_up_sz(off, al);
        write_mem_val(buf.ptr + off, subtype_from_type_kind(ptd->kind), st->reg_stack[arg_base_reg + pi], (uint32_t)sz, st->agg_stack);
        off += sz;
    }
    return buf;
}

static YkVmAlignedBuf vm_prepare_c_ret_buf(YkSpace* space, const YkTypeDesc* rtd, uint8_t* ret_stack, size_t ret_cap, YkVmAlignedBuf* args_buf) {
    YkVmAlignedBuf out = {NULL, NULL};
    if (is_agg_kind(rtd->kind)) {
        size_t rsz = rtd->size > 0 ? rtd->size : 1u;
        size_t ral = rtd->align > 0 ? rtd->align : 1u;
        out = vm_alloc_aligned_buf(space, rsz, ral, ret_stack, ret_cap, args_buf, "out of memory preparing call return");
        memset(out.ptr, 0, rsz);
        return out;
    }
    if (rtd->kind != YK_TYPE_UNIT) {
        memset(ret_stack, 0, ret_cap);
        out.ptr = ret_stack;
        return out;
    }
    return out;
}

static void vm_store_c_ret_buf(YkVmSpaceState* st, size_t fp, uint16_t dst_reg, const YkTypeDesc* rtd, YkVmAlignedBuf* ret_buf) {
    if (is_agg_kind(rtd->kind)) {
        if (rtd->size > 0 && ret_buf->ptr != NULL) {
            memcpy(st->agg_stack + st->reg_stack[fp + dst_reg].u64, ret_buf->ptr, rtd->size);
        }
        vm_free_aligned_buf(ret_buf);
    } else if (ret_buf->ptr != NULL) {
        st->reg_stack[fp + dst_reg] = read_mem_val(ret_buf->ptr, subtype_from_type_kind(rtd->kind));
    }
}

/* ---- @External 固定形状纯 C 调用桩（Windows x64 / Windows ARM64） ---- */

static uint64_t vm_ext_scalar_to_u64(YkTypeKind kind, YkVmValue v) {
    switch (kind) {
    case YK_TYPE_BOOL:
        return (uint64_t)(v.b != 0u ? 1u : 0u);
    case YK_TYPE_I8:
        return (uint64_t)(int64_t)v.i8;
    case YK_TYPE_I16:
        return (uint64_t)(int64_t)v.i16;
    case YK_TYPE_I32:
        return (uint64_t)(int64_t)v.i32;
    case YK_TYPE_I64:
        return (uint64_t)v.i64;
    case YK_TYPE_U8:
        return (uint64_t)v.u8;
    case YK_TYPE_U16:
        return (uint64_t)v.u16;
    case YK_TYPE_U32:
    case YK_TYPE_CHAR:
        return (uint64_t)v.u32;
    case YK_TYPE_U64:
        return v.u64;
    default:
        return v.u64;
    }
}

#if defined(_M_AMD64) || defined(__x86_64__)

#define YKVM_X64_T0 uint64_t
#define YKVM_X64_T1 float
#define YKVM_X64_T2 double
#define YKVM_X64_A0(idx) u[idx]
#define YKVM_X64_A1(idx) f[idx]
#define YKVM_X64_A2(idx) d[idx]

#define YKVM_X64_TAIL_PARAMS uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t
#define YKVM_X64_TAIL_ARGS u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15], u[16], u[17], u[18], u[19], u[20], u[21], u[22], u[23], u[24]

#define YKVM_X64_CASE_VOID(k0, k1, k2, k3)                                                                                                                                                                                                     \
    case ((k0) * 27 + (k1) * 9 + (k2) * 3 + (k3)):                                                                                                                                                                                             \
        ((void (*)(YKVM_X64_T##k0, YKVM_X64_T##k1, YKVM_X64_T##k2, YKVM_X64_T##k3, YKVM_X64_TAIL_PARAMS))(uintptr_t)fn)(YKVM_X64_A##k0(0), YKVM_X64_A##k1(1), YKVM_X64_A##k2(2), YKVM_X64_A##k3(3), YKVM_X64_TAIL_ARGS);                       \
        return;

#define YKVM_X64_CASE_RET(RT, k0, k1, k2, k3)                                                                                                                                                                                                  \
    case ((k0) * 27 + (k1) * 9 + (k2) * 3 + (k3)):                                                                                                                                                                                             \
        return ((RT (*)(YKVM_X64_T##k0, YKVM_X64_T##k1, YKVM_X64_T##k2, YKVM_X64_T##k3, YKVM_X64_TAIL_PARAMS))(uintptr_t)fn)(YKVM_X64_A##k0(0), YKVM_X64_A##k1(1), YKVM_X64_A##k2(2), YKVM_X64_A##k3(3), YKVM_X64_TAIL_ARGS);

#define YKVM_X64_EXPAND_3(M, k0, k1, k2) M(k0, k1, k2, 0) M(k0, k1, k2, 1) M(k0, k1, k2, 2)
#define YKVM_X64_EXPAND_2(M, k0, k1) YKVM_X64_EXPAND_3(M, k0, k1, 0) YKVM_X64_EXPAND_3(M, k0, k1, 1) YKVM_X64_EXPAND_3(M, k0, k1, 2)
#define YKVM_X64_EXPAND_1(M, k0) YKVM_X64_EXPAND_2(M, k0, 0) YKVM_X64_EXPAND_2(M, k0, 1) YKVM_X64_EXPAND_2(M, k0, 2)
#define YKVM_X64_EXPAND_ALL(M) YKVM_X64_EXPAND_1(M, 0) YKVM_X64_EXPAND_1(M, 1) YKVM_X64_EXPAND_1(M, 2)

#define YKVM_X64_CASE_U64(k0, k1, k2, k3) YKVM_X64_CASE_RET(uint64_t, k0, k1, k2, k3)
#define YKVM_X64_CASE_F32(k0, k1, k2, k3) YKVM_X64_CASE_RET(float, k0, k1, k2, k3)
#define YKVM_X64_CASE_F64(k0, k1, k2, k3) YKVM_X64_CASE_RET(double, k0, k1, k2, k3)

static void vm_x64_invoke_void(void* fn, int shape, const uint64_t u[25], const float f[4], const double d[4]) {
    switch (shape) {
        YKVM_X64_EXPAND_ALL(YKVM_X64_CASE_VOID)
    default:
        break;
    }
}

static uint64_t vm_x64_invoke_u64(void* fn, int shape, const uint64_t u[25], const float f[4], const double d[4]) {
    switch (shape) {
        YKVM_X64_EXPAND_ALL(YKVM_X64_CASE_U64)
    default:
        return 0u;
    }
}

static float vm_x64_invoke_f32(void* fn, int shape, const uint64_t u[25], const float f[4], const double d[4]) {
    switch (shape) {
        YKVM_X64_EXPAND_ALL(YKVM_X64_CASE_F32)
    default:
        return 0.0f;
    }
}

static double vm_x64_invoke_f64(void* fn, int shape, const uint64_t u[25], const float f[4], const double d[4]) {
    switch (shape) {
        YKVM_X64_EXPAND_ALL(YKVM_X64_CASE_F64)
    default:
        return 0.0;
    }
}

static int vm_x64_is_reg_struct_size(uint32_t sz) {
    return sz == 1u || sz == 2u || sz == 4u || sz == 8u;
}

#elif defined(_M_ARM64) || defined(__aarch64__)

typedef struct YkVmArm64U64x2 {
    uint64_t a;
    uint64_t b;
} YkVmArm64U64x2;

typedef struct YkVmArm64F32x2 {
    float a;
    float b;
} YkVmArm64F32x2;

typedef struct YkVmArm64F32x3 {
    float a;
    float b;
    float c;
} YkVmArm64F32x3;

typedef struct YkVmArm64F32x4 {
    float a;
    float b;
    float c;
    float d;
} YkVmArm64F32x4;

typedef struct YkVmArm64F64x2 {
    double a;
    double b;
} YkVmArm64F64x2;

#define YKVM_ARM64_SIG_PARAMS                                                                                                                                                                                                                  \
    uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, double, double, double, double, double, double, double, double, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,  \
        uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,  \
        uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,  \
        uint64_t
#define YKVM_ARM64_SIG_ARGS                                                                                                                                                                                                                    \
    x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7], d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], stk[0], stk[1], stk[2], stk[3], stk[4], stk[5], stk[6], stk[7], stk[8], stk[9], stk[10], stk[11], stk[12], stk[13], stk[14], stk[15],      \
        stk[16], stk[17], stk[18], stk[19], stk[20], stk[21], stk[22], stk[23], stk[24], stk[25], stk[26], stk[27], stk[28], stk[29], stk[30], stk[31], stk[32], stk[33], stk[34], stk[35], stk[36], stk[37], stk[38], stk[39], stk[40],       \
        stk[41], stk[42], stk[43], stk[44], stk[45], stk[46], stk[47], stk[48], stk[49], stk[50], stk[51], stk[52], stk[53], stk[54], stk[55]

static void vm_arm64_put_f32_in_d(double* dst, float v) {
    uint64_t bits = 0u;
    memcpy(&bits, &v, sizeof(float));
    memcpy(dst, &bits, sizeof(double));
}

static int vm_arm64_collect_hfa_rec(const YkVmModule* mod, uint32_t type_idx, uint8_t* io_elem_kind, uint32_t* io_count) {
    if (type_idx >= mod->type_count) {
        return 0;
    }
    const YkVmTypeEntry* te = &mod->types[type_idx];
    YkTypeKind k = te->desc.kind;
    if (k == YK_TYPE_F32 || k == YK_TYPE_F64) {
        uint8_t ek = (k == YK_TYPE_F32) ? 1u : 2u;
        if (*io_elem_kind == 0u) {
            *io_elem_kind = ek;
        } else if (*io_elem_kind != ek) {
            return 0;
        }
        *io_count += 1u;
        return (*io_count <= 4u) ? 1 : 0;
    }
    if (k == YK_TYPE_ARRAY) {
        if (te->array_len == 0u || te->array_len > 4u) {
            return 0;
        }
        for (uint32_t i = 0u; i < te->array_len; ++i) {
            if (!vm_arm64_collect_hfa_rec(mod, te->elem_type_idx, io_elem_kind, io_count)) {
                return 0;
            }
        }
        return 1;
    }
    if (k == YK_TYPE_STRUCT) {
        if (te->field_count == 0u) {
            return 0;
        }
        for (uint32_t fi = 0u; fi < te->field_count; ++fi) {
            if (!vm_arm64_collect_hfa_rec(mod, te->fields[fi].type_idx, io_elem_kind, io_count)) {
                return 0;
            }
        }
        return 1;
    }
    return 0;
}

static uint8_t vm_arm64_classify_hfa(const YkVmModule* mod, uint32_t type_idx, uint32_t* out_count) {
    *out_count = 0u;
    if (type_idx >= mod->type_count || mod->types[type_idx].desc.kind != YK_TYPE_STRUCT) {
        return 0u;
    }
    uint8_t ek = 0u;
    uint32_t cnt = 0u;
    if (!vm_arm64_collect_hfa_rec(mod, type_idx, &ek, &cnt) || cnt == 0u) {
        return 0u;
    }
    uint32_t elem_sz = (ek == 1u) ? 4u : 8u;
    if ((ek == 1u && cnt <= 4u) || (ek == 2u && cnt <= 2u)) {
        if (mod->types[type_idx].desc.size == cnt * elem_sz) {
            *out_count = cnt;
            return ek;
        }
    }
    return 0u;
}

#endif

static uint64_t vm_ext_buffer_ptr(const YkTypeDesc* ptd, YkVmValue rv, uint8_t mode, const uint8_t* agg_stack) {
    if (mode == (uint8_t)YK_EXT_PARAM_PTR_ARRAY || mode == (uint8_t)YK_EXT_PARAM_MUT_PTR_ARRAY) {
        const YkRawArray* arr = (const YkRawArray*)rv.ptr;
        return (arr != NULL) ? (uint64_t)(uintptr_t)((const uint8_t*)arr + arr->data_offset) : 0ULL;
    }
    const uint8_t* slice_bytes = agg_stack + rv.u64;
    if (ptd->kind == YK_TYPE_NULLABLE_VALUE) {
        uint8_t has = *(slice_bytes + ptd->nullable_has_offset);
        if (has == 0u) {
            return 0ULL;
        }
    }
    const YkRawArray* buf = NULL;
    int32_t start_idx = 0;
    memcpy(&buf, slice_bytes, sizeof(buf));
    memcpy(&start_idx, slice_bytes + sizeof(void*), sizeof(start_idx));
    if (buf == NULL) {
        return 0ULL;
    }
    const YkTypeDesc* btd = ykrt_obj_type_desc(&buf->header);
    uint32_t stride = (btd != NULL) ? btd->elem_stride : 0u;
    return (uint64_t)(uintptr_t)((const uint8_t*)buf + buf->data_offset + (size_t)(uint32_t)start_idx * (size_t)stride);
}

static void vm_call_external(YkSpace* space, YkVmSpaceState* st, YkVmLoadedModule* lm, const YkVmModule* mod, const YkVmFunction* callee, size_t fp, uint16_t ret_reg, uint16_t arg_base_reg) {
    if (lm->externals == NULL || callee->external_index >= mod->external_count || lm->externals[callee->external_index] == NULL) {
        yk_panic(space, "invalid external function dispatch");
    }
    void* target_fn = lm->externals[callee->external_index];
    uint16_t argc = callee->param_count;
    if (argc > 24u) {
        yk_panic(space, "external function exceeds maximum of 24 parameters");
    }

    uint16_t wstr_pool[1024];
    uint32_t wstr_pool_used = 0u;
    uint16_t* wstr_heaps[24] = {NULL};
    uint64_t scalar_slots[24] = {0};
    uint8_t scalar_mut_mask[24] = {0};

#if defined(_M_AMD64) || defined(__x86_64__)
    const YkTypeDesc* rtd = &mod->types[callee->ret_type_idx].desc;
    int ret_is_hidden_ptr = (rtd->kind == YK_TYPE_STRUCT && !vm_x64_is_reg_struct_size(rtd->size));

    uint64_t u[25] = {0};
    float f[4] = {0.0f};
    double d[4] = {0.0};
    int k[4] = {0, 0, 0, 0};
    uint8_t agg_copies[24][16];

    size_t slot = 0u;
    if (ret_is_hidden_ptr) {
        u[0] = (uint64_t)(uintptr_t)(st->agg_stack + st->reg_stack[fp + ret_reg].u64);
        k[0] = 0;
        slot = 1u;
    }

    for (uint16_t pi = 0u; pi < argc; ++pi, ++slot) {
        uint32_t pty = callee->local_type_indices[pi];
        const YkTypeDesc* ptd = &mod->types[pty].desc;
        uint8_t mode = (callee->external_param_modes != NULL) ? callee->external_param_modes[pi] : (uint8_t)YK_EXT_PARAM_VALUE;
        YkVmValue rv = st->reg_stack[fp + arg_base_reg + pi];

        if (mode == (uint8_t)YK_EXT_PARAM_WSTR) {
            const YkString* s = (const YkString*)rv.ptr;
            uint32_t rem = (wstr_pool_used < 1024u) ? (1024u - wstr_pool_used) : 0u;
            const uint16_t* ws = yk_external_wstr_begin(space, s, rem > 0u ? (wstr_pool + wstr_pool_used) : NULL, rem, &wstr_heaps[pi]);
            if (ws != NULL && wstr_heaps[pi] == NULL) {
                uint32_t wl = 0u;
                while (ws[wl] != 0u) {
                    ++wl;
                }
                wstr_pool_used += wl + 1u;
            }
            u[slot] = (uint64_t)(uintptr_t)ws;
            if (slot < 4u) {
                k[slot] = 0;
            }
        } else if (mode == (uint8_t)YK_EXT_PARAM_CSTR) {
            const YkString* s = (const YkString*)rv.ptr;
            const char* cs = (s != NULL) ? yk_string_data(s) : NULL;
            u[slot] = (uint64_t)(uintptr_t)cs;
            if (slot < 4u) {
                k[slot] = 0;
            }
        } else if (mode == (uint8_t)YK_EXT_PARAM_PTR_ARRAY || mode == (uint8_t)YK_EXT_PARAM_MUT_PTR_ARRAY || mode == (uint8_t)YK_EXT_PARAM_PTR_SLICE || mode == (uint8_t)YK_EXT_PARAM_MUT_PTR_SLICE) {
            u[slot] = vm_ext_buffer_ptr(ptd, rv, mode, st->agg_stack);
            if (slot < 4u) {
                k[slot] = 0;
            }
        } else if (mode == (uint8_t)YK_EXT_PARAM_PTR) {
            if (ptd->kind == YK_TYPE_NULLABLE_VALUE) {
                const uint8_t* nptr = st->agg_stack + rv.u64;
                uint8_t has = *(nptr + ptd->nullable_has_offset);
                u[slot] = has ? (uint64_t)(uintptr_t)nptr : 0ULL;
            } else if (is_agg_kind(ptd->kind)) {
                u[slot] = (uint64_t)(uintptr_t)(st->agg_stack + rv.u64);
            } else {
                write_mem_val(&scalar_slots[pi], subtype_from_type_kind(ptd->kind), rv, ptd->size, st->agg_stack);
                u[slot] = (uint64_t)(uintptr_t)&scalar_slots[pi];
            }
            if (slot < 4u) {
                k[slot] = 0;
            }
        } else if (mode == (uint8_t)YK_EXT_PARAM_MUT_PTR) {
            if (is_agg_kind(ptd->kind)) {
                u[slot] = (uint64_t)(uintptr_t)(st->agg_stack + rv.u64);
            } else {
                write_mem_val(&scalar_slots[pi], subtype_from_type_kind(ptd->kind), rv, ptd->size, st->agg_stack);
                scalar_mut_mask[pi] = 1u;
                u[slot] = (uint64_t)(uintptr_t)&scalar_slots[pi];
            }
            if (slot < 4u) {
                k[slot] = 0;
            }
        } else {
            if (ptd->kind == YK_TYPE_F32) {
                if (slot < 4u) {
                    k[slot] = 1;
                    f[slot] = rv.f32;
                } else {
                    uint64_t bits = 0u;
                    memcpy(&bits, &rv.f32, sizeof(float));
                    u[slot] = bits;
                }
            } else if (ptd->kind == YK_TYPE_F64) {
                if (slot < 4u) {
                    k[slot] = 2;
                    d[slot] = rv.f64;
                } else {
                    uint64_t bits = 0u;
                    memcpy(&bits, &rv.f64, sizeof(double));
                    u[slot] = bits;
                }
            } else if (ptd->kind == YK_TYPE_STRUCT) {
                const uint8_t* src = st->agg_stack + rv.u64;
                if (vm_x64_is_reg_struct_size(ptd->size)) {
                    uint64_t bits = 0u;
                    memcpy(&bits, src, ptd->size);
                    u[slot] = bits;
                } else {
                    memset(agg_copies[pi], 0, sizeof(agg_copies[pi]));
                    memcpy(agg_copies[pi], src, ptd->size);
                    u[slot] = (uint64_t)(uintptr_t)agg_copies[pi];
                }
                if (slot < 4u) {
                    k[slot] = 0;
                }
            } else {
                u[slot] = vm_ext_scalar_to_u64(ptd->kind, rv);
                if (slot < 4u) {
                    k[slot] = 0;
                }
            }
        }
    }

    int shape = k[0] * 27 + k[1] * 9 + k[2] * 3 + k[3];
    uint64_t res_u64 = 0u;
    float res_f32 = 0.0f;
    double res_f64 = 0.0;

    yk_external_enter(space);
    if (rtd->kind == YK_TYPE_UNIT || ret_is_hidden_ptr) {
        vm_x64_invoke_void(target_fn, shape, u, f, d);
    } else if (rtd->kind == YK_TYPE_F32) {
        res_f32 = vm_x64_invoke_f32(target_fn, shape, u, f, d);
    } else if (rtd->kind == YK_TYPE_F64) {
        res_f64 = vm_x64_invoke_f64(target_fn, shape, u, f, d);
    } else {
        res_u64 = vm_x64_invoke_u64(target_fn, shape, u, f, d);
    }
    yk_external_leave(space);

    for (uint16_t pi = 0u; pi < argc; ++pi) {
        if (scalar_mut_mask[pi]) {
            const YkTypeDesc* ptd = &mod->types[callee->local_type_indices[pi]].desc;
            st->reg_stack[fp + arg_base_reg + pi] = read_mem_val(&scalar_slots[pi], subtype_from_type_kind(ptd->kind));
        }
    }

    if (rtd->kind == YK_TYPE_F32) {
        st->reg_stack[fp + ret_reg].u64 = 0u;
        st->reg_stack[fp + ret_reg].f32 = res_f32;
    } else if (rtd->kind == YK_TYPE_F64) {
        st->reg_stack[fp + ret_reg].f64 = res_f64;
    } else if (rtd->kind == YK_TYPE_STRUCT) {
        if (!ret_is_hidden_ptr && rtd->size > 0u) {
            memcpy(st->agg_stack + st->reg_stack[fp + ret_reg].u64, &res_u64, rtd->size);
        }
    } else if (rtd->kind != YK_TYPE_UNIT) {
        st->reg_stack[fp + ret_reg] = read_mem_val(&res_u64, subtype_from_type_kind(rtd->kind));
    }

#elif defined(_M_ARM64) || defined(__aarch64__)
    const YkTypeDesc* rtd = &mod->types[callee->ret_type_idx].desc;
    uint64_t x[8] = {0};
    double d[8] = {0.0};
    uint64_t stk[56] = {0};
    uint32_t nx = 0u;
    uint32_t nd = 0u;
    uint32_t nstk = 0u;

    for (uint16_t pi = 0u; pi < argc; ++pi) {
        uint32_t pty = callee->local_type_indices[pi];
        const YkTypeDesc* ptd = &mod->types[pty].desc;
        uint8_t mode = (callee->external_param_modes != NULL) ? callee->external_param_modes[pi] : (uint8_t)YK_EXT_PARAM_VALUE;
        YkVmValue rv = st->reg_stack[fp + arg_base_reg + pi];

        if (mode == (uint8_t)YK_EXT_PARAM_WSTR) {
            const YkString* s = (const YkString*)rv.ptr;
            uint32_t rem = (wstr_pool_used < 1024u) ? (1024u - wstr_pool_used) : 0u;
            const uint16_t* ws = yk_external_wstr_begin(space, s, rem > 0u ? (wstr_pool + wstr_pool_used) : NULL, rem, &wstr_heaps[pi]);
            if (ws != NULL && wstr_heaps[pi] == NULL) {
                uint32_t wl = 0u;
                while (ws[wl] != 0u) {
                    ++wl;
                }
                wstr_pool_used += wl + 1u;
            }
            uint64_t pv = (uint64_t)(uintptr_t)ws;
            if (nx < 8u) {
                x[nx++] = pv;
            } else {
                stk[nstk++] = pv;
            }
        } else if (mode == (uint8_t)YK_EXT_PARAM_CSTR) {
            const YkString* s = (const YkString*)rv.ptr;
            uint64_t pv = (uint64_t)(uintptr_t)((s != NULL) ? yk_string_data(s) : NULL);
            if (nx < 8u) {
                x[nx++] = pv;
            } else {
                stk[nstk++] = pv;
            }
        } else if (mode == (uint8_t)YK_EXT_PARAM_PTR_ARRAY || mode == (uint8_t)YK_EXT_PARAM_MUT_PTR_ARRAY || mode == (uint8_t)YK_EXT_PARAM_PTR_SLICE || mode == (uint8_t)YK_EXT_PARAM_MUT_PTR_SLICE) {
            uint64_t pv = vm_ext_buffer_ptr(ptd, rv, mode, st->agg_stack);
            if (nx < 8u) {
                x[nx++] = pv;
            } else {
                stk[nstk++] = pv;
            }
        } else if (mode == (uint8_t)YK_EXT_PARAM_PTR) {
            uint64_t pv = 0u;
            if (ptd->kind == YK_TYPE_NULLABLE_VALUE) {
                const uint8_t* nptr = st->agg_stack + rv.u64;
                uint8_t has = *(nptr + ptd->nullable_has_offset);
                pv = has ? (uint64_t)(uintptr_t)nptr : 0ULL;
            } else if (is_agg_kind(ptd->kind)) {
                pv = (uint64_t)(uintptr_t)(st->agg_stack + rv.u64);
            } else {
                write_mem_val(&scalar_slots[pi], subtype_from_type_kind(ptd->kind), rv, ptd->size, st->agg_stack);
                pv = (uint64_t)(uintptr_t)&scalar_slots[pi];
            }
            if (nx < 8u) {
                x[nx++] = pv;
            } else {
                stk[nstk++] = pv;
            }
        } else if (mode == (uint8_t)YK_EXT_PARAM_MUT_PTR) {
            uint64_t pv = 0u;
            if (is_agg_kind(ptd->kind)) {
                pv = (uint64_t)(uintptr_t)(st->agg_stack + rv.u64);
            } else {
                write_mem_val(&scalar_slots[pi], subtype_from_type_kind(ptd->kind), rv, ptd->size, st->agg_stack);
                scalar_mut_mask[pi] = 1u;
                pv = (uint64_t)(uintptr_t)&scalar_slots[pi];
            }
            if (nx < 8u) {
                x[nx++] = pv;
            } else {
                stk[nstk++] = pv;
            }
        } else if (ptd->kind == YK_TYPE_F32) {
            if (nd < 8u) {
                vm_arm64_put_f32_in_d(&d[nd++], rv.f32);
            } else {
                uint64_t bits = 0u;
                memcpy(&bits, &rv.f32, sizeof(float));
                stk[nstk++] = bits;
            }
        } else if (ptd->kind == YK_TYPE_F64) {
            if (nd < 8u) {
                d[nd++] = rv.f64;
            } else {
                memcpy(&stk[nstk++], &rv.f64, sizeof(double));
            }
        } else if (ptd->kind == YK_TYPE_STRUCT) {
            const uint8_t* src = st->agg_stack + rv.u64;
            uint32_t hfa_cnt = 0u;
            uint8_t hfa_kind = vm_arm64_classify_hfa(mod, pty, &hfa_cnt);
            if (hfa_kind == 1u) {
                if (nd + hfa_cnt <= 8u) {
                    for (uint32_t hi = 0u; hi < hfa_cnt; ++hi) {
                        float fv = 0.0f;
                        memcpy(&fv, src + hi * 4u, sizeof(float));
                        vm_arm64_put_f32_in_d(&d[nd++], fv);
                    }
                } else {
                    nd = 8u;
                    uint32_t slots = (hfa_cnt + 1u) / 2u;
                    memcpy(&stk[nstk], src, hfa_cnt * 4u);
                    nstk += slots;
                }
            } else if (hfa_kind == 2u) {
                if (nd + hfa_cnt <= 8u) {
                    for (uint32_t hi = 0u; hi < hfa_cnt; ++hi) {
                        double dv = 0.0;
                        memcpy(&dv, src + hi * 8u, sizeof(double));
                        d[nd++] = dv;
                    }
                } else {
                    nd = 8u;
                    memcpy(&stk[nstk], src, hfa_cnt * 8u);
                    nstk += hfa_cnt;
                }
            } else {
                uint32_t nwords = (ptd->size <= 8u) ? 1u : 2u;
                uint64_t w[2] = {0u, 0u};
                memcpy(w, src, ptd->size);
                if (nx + nwords <= 8u) {
                    for (uint32_t wi = 0u; wi < nwords; ++wi) {
                        x[nx++] = w[wi];
                    }
                } else {
                    nx = 8u;
                    if (ptd->align >= 16u && (nstk & 1u) != 0u) {
                        ++nstk;
                    }
                    for (uint32_t wi = 0u; wi < nwords; ++wi) {
                        stk[nstk++] = w[wi];
                    }
                }
            }
        } else {
            uint64_t uv = vm_ext_scalar_to_u64(ptd->kind, rv);
            if (nx < 8u) {
                x[nx++] = uv;
            } else {
                stk[nstk++] = uv;
            }
        }
    }

    uint8_t ret_buf_bytes[16] = {0};
    uint64_t res_u64 = 0u;
    float res_f32 = 0.0f;
    double res_f64 = 0.0;
    int ret_struct_written = 0;

    yk_external_enter(space);
    if (rtd->kind == YK_TYPE_UNIT) {
        ((void (*)(YKVM_ARM64_SIG_PARAMS))(uintptr_t)target_fn)(YKVM_ARM64_SIG_ARGS);
    } else if (rtd->kind == YK_TYPE_F32) {
        res_f32 = ((float (*)(YKVM_ARM64_SIG_PARAMS))(uintptr_t)target_fn)(YKVM_ARM64_SIG_ARGS);
    } else if (rtd->kind == YK_TYPE_F64) {
        res_f64 = ((double (*)(YKVM_ARM64_SIG_PARAMS))(uintptr_t)target_fn)(YKVM_ARM64_SIG_ARGS);
    } else if (rtd->kind == YK_TYPE_STRUCT) {
        uint32_t hfa_cnt = 0u;
        uint8_t hfa_kind = vm_arm64_classify_hfa(mod, callee->ret_type_idx, &hfa_cnt);
        if (hfa_kind == 1u && hfa_cnt == 1u) {
            float r = ((float (*)(YKVM_ARM64_SIG_PARAMS))(uintptr_t)target_fn)(YKVM_ARM64_SIG_ARGS);
            memcpy(ret_buf_bytes, &r, sizeof(r));
        } else if (hfa_kind == 1u && hfa_cnt == 2u) {
            YkVmArm64F32x2 r = ((YkVmArm64F32x2 (*)(YKVM_ARM64_SIG_PARAMS))(uintptr_t)target_fn)(YKVM_ARM64_SIG_ARGS);
            memcpy(ret_buf_bytes, &r, sizeof(r));
        } else if (hfa_kind == 1u && hfa_cnt == 3u) {
            YkVmArm64F32x3 r = ((YkVmArm64F32x3 (*)(YKVM_ARM64_SIG_PARAMS))(uintptr_t)target_fn)(YKVM_ARM64_SIG_ARGS);
            memcpy(ret_buf_bytes, &r, sizeof(r));
        } else if (hfa_kind == 1u && hfa_cnt == 4u) {
            YkVmArm64F32x4 r = ((YkVmArm64F32x4 (*)(YKVM_ARM64_SIG_PARAMS))(uintptr_t)target_fn)(YKVM_ARM64_SIG_ARGS);
            memcpy(ret_buf_bytes, &r, sizeof(r));
        } else if (hfa_kind == 2u && hfa_cnt == 1u) {
            double r = ((double (*)(YKVM_ARM64_SIG_PARAMS))(uintptr_t)target_fn)(YKVM_ARM64_SIG_ARGS);
            memcpy(ret_buf_bytes, &r, sizeof(r));
        } else if (hfa_kind == 2u && hfa_cnt == 2u) {
            YkVmArm64F64x2 r = ((YkVmArm64F64x2 (*)(YKVM_ARM64_SIG_PARAMS))(uintptr_t)target_fn)(YKVM_ARM64_SIG_ARGS);
            memcpy(ret_buf_bytes, &r, sizeof(r));
        } else if (rtd->size <= 8u) {
            uint64_t r = ((uint64_t (*)(YKVM_ARM64_SIG_PARAMS))(uintptr_t)target_fn)(YKVM_ARM64_SIG_ARGS);
            memcpy(ret_buf_bytes, &r, rtd->size);
        } else {
            YkVmArm64U64x2 r = ((YkVmArm64U64x2 (*)(YKVM_ARM64_SIG_PARAMS))(uintptr_t)target_fn)(YKVM_ARM64_SIG_ARGS);
            memcpy(ret_buf_bytes, &r, rtd->size);
        }
        ret_struct_written = 1;
    } else {
        res_u64 = ((uint64_t (*)(YKVM_ARM64_SIG_PARAMS))(uintptr_t)target_fn)(YKVM_ARM64_SIG_ARGS);
    }
    yk_external_leave(space);

    for (uint16_t pi = 0u; pi < argc; ++pi) {
        if (scalar_mut_mask[pi]) {
            const YkTypeDesc* ptd = &mod->types[callee->local_type_indices[pi]].desc;
            st->reg_stack[fp + arg_base_reg + pi] = read_mem_val(&scalar_slots[pi], subtype_from_type_kind(ptd->kind));
        }
    }

    if (rtd->kind == YK_TYPE_F32) {
        st->reg_stack[fp + ret_reg].u64 = 0u;
        st->reg_stack[fp + ret_reg].f32 = res_f32;
    } else if (rtd->kind == YK_TYPE_F64) {
        st->reg_stack[fp + ret_reg].f64 = res_f64;
    } else if (ret_struct_written && rtd->size > 0u) {
        memcpy(st->agg_stack + st->reg_stack[fp + ret_reg].u64, ret_buf_bytes, rtd->size);
    } else if (rtd->kind != YK_TYPE_UNIT) {
        st->reg_stack[fp + ret_reg] = read_mem_val(&res_u64, subtype_from_type_kind(rtd->kind));
    }
#else
    (void)target_fn;
    (void)ret_reg;
    (void)arg_base_reg;
    (void)scalar_slots;
    (void)scalar_mut_mask;
    (void)wstr_pool;
    (void)wstr_pool_used;
    yk_panic(space, "@External is unsupported on this architecture");
#endif

    for (uint16_t wi = argc; wi > 0u; --wi) {
        yk_external_wstr_end(wstr_heaps[wi - 1u]);
    }
}

typedef struct YkVmRangeOffs {
    size_t off_start;
    size_t off_end;
    size_t off_step;
    size_t off_down;
    size_t off_empty;
    uint8_t elem_sub;
    int is_signed;
} YkVmRangeOffs;

static YkVmRangeOffs get_range_offs(const YkVmModule* mod, uint32_t range_type_idx) {
    YkVmRangeOffs ro = {0};
    uint32_t elem_idx = mod->types[range_type_idx].elem_type_idx;
    const YkTypeDesc* ed = &mod->types[elem_idx].desc;
    ro.elem_sub = subtype_from_type_kind(ed->kind);
    ro.is_signed = (ed->kind == YK_TYPE_I8 || ed->kind == YK_TYPE_I16 || ed->kind == YK_TYPE_I32 || ed->kind == YK_TYPE_I64);
    size_t ea = ed->align > 0 ? ed->align : 1u;
    size_t es = ed->size > 0 ? ed->size : 1u;
    ro.off_start = 0;
    ro.off_end = align_up_sz(es, ea);
    ro.off_step = align_up_sz(ro.off_end + es, 8u);
    ro.off_down = ro.off_step + 8u;
    ro.off_empty = ro.off_down + 1u;
    return ro;
}

static int64_t read_signed_elem(YkVmValue v, uint8_t sub) {
    switch ((YkVmSubType)sub) {
    case YK_STY_I8:
        return (int64_t)v.i8;
    case YK_STY_I16:
        return (int64_t)v.i16;
    case YK_STY_I32:
        return (int64_t)v.i32;
    case YK_STY_I64:
        return v.i64;
    default:
        return 0;
    }
}

static uint64_t read_unsigned_elem(YkVmValue v, uint8_t sub) {
    switch ((YkVmSubType)sub) {
    case YK_STY_U8:
        return (uint64_t)v.u8;
    case YK_STY_U16:
        return (uint64_t)v.u16;
    case YK_STY_U32:
    case YK_STY_CHAR:
        return (uint64_t)v.u32;
    case YK_STY_U64:
        return v.u64;
    default:
        return 0ULL;
    }
}

static YkVmValue pack_elem_i64(int64_t sv, uint8_t sub) {
    YkVmValue out;
    out.u64 = 0;
    switch ((YkVmSubType)sub) {
    case YK_STY_I8:
        out.i8 = (int8_t)(uint8_t)(uint64_t)sv;
        break;
    case YK_STY_I16:
        out.i16 = (int16_t)(uint16_t)(uint64_t)sv;
        break;
    case YK_STY_I32:
        out.i32 = (int32_t)(uint32_t)(uint64_t)sv;
        break;
    case YK_STY_I64:
        out.i64 = sv;
        break;
    default:
        break;
    }
    return out;
}

static YkVmValue pack_elem_u64(uint64_t uv, uint8_t sub) {
    YkVmValue out;
    out.u64 = 0;
    switch ((YkVmSubType)sub) {
    case YK_STY_U8:
        out.u8 = (uint8_t)uv;
        break;
    case YK_STY_U16:
        out.u16 = (uint16_t)uv;
        break;
    case YK_STY_U32:
    case YK_STY_CHAR:
        out.u32 = (uint32_t)uv;
        break;
    case YK_STY_U64:
        out.u64 = uv;
        break;
    default:
        break;
    }
    return out;
}

static YkVmExecFrame* push_vm_frame(YkSpace* space, YkVmSpaceState* st, YkVmLoadedModule* lm, uint32_t func_idx, size_t fp, size_t agg_base, size_t saved_reg_top, size_t saved_agg_top, uint16_t ret_reg, int has_ret_agg,
                                    size_t ret_agg_off) {
    uint32_t max_frames = ykrt_space_vm_max_frames(space);
    if (max_frames > 0u && st->frame_depth >= max_frames) {
        yk_panic(space, "stack overflow");
    }

    uint32_t idx = st->frame_depth;
    uint32_t chunk_idx = idx / YKVM_FRAME_CHUNK_CAP;
    uint32_t slot_idx = idx % YKVM_FRAME_CHUNK_CAP;
    if (chunk_idx >= st->frame_chunk_count) {
        if (st->frame_chunk_count >= st->frame_chunk_cap) {
            uint32_t new_cap = (st->frame_chunk_cap == 0u) ? 8u : (st->frame_chunk_cap * 2u);
            YkVmFrameChunk** grown = (YkVmFrameChunk**)realloc(st->frame_chunks, sizeof(YkVmFrameChunk*) * new_cap);
            if (grown == NULL) {
                yk_panic(space, "out of memory expanding VM frame chunks");
            }
            st->frame_chunks = grown;
            st->frame_chunk_cap = new_cap;
        }
        YkVmFrameChunk* chunk = (YkVmFrameChunk*)calloc(1, sizeof(YkVmFrameChunk));
        if (chunk == NULL) {
            yk_panic(space, "out of memory allocating VM frame chunk");
        }
        st->frame_chunks[st->frame_chunk_count++] = chunk;
    }

    const YkVmModule* mod = lm->module;
    const YkVmFunction* fn = &mod->funcs[func_idx];
    YkVmExecFrame* ef = &st->frame_chunks[chunk_idx]->frames[slot_idx];
    ef->prev = st->exec_frame_top;
    ef->yk_frame.prev = NULL;
    ef->yk_frame.fn = &fn->func_info;
    ef->yk_frame.line = lookup_line(fn, 0u);
    ef->yk_frame.nroots = 0u;
    ef->yk_frame.roots = NULL;
    ef->module = mod;
    ef->fn = fn;
    ef->loaded_mod = lm;
    ef->init_singleton_slot = NULL;
    ef->pc = 0u;
    ef->fp = fp;
    ef->agg_base = agg_base;
    ef->callee_top = fp + (size_t)fn->reg_count;
    ef->next_agg_base = agg_base + fn->agg_frame_size;
    ef->saved_reg_top = saved_reg_top;
    ef->saved_agg_top = saved_agg_top;
    ef->ret_reg = ret_reg;
    ef->has_ret_agg = (uint8_t)(has_ret_agg != 0);
    ef->ret_agg_off = ret_agg_off;
    ef->chunk_idx = chunk_idx;
    ef->slot_idx = slot_idx;

    yk_frame_push(space, &ef->yk_frame);

    st->exec_frame_top = ef;
    ++st->frame_depth;
    st->reg_top = ef->callee_top;
    st->agg_top = ef->next_agg_base;
    return ef;
}

/* ---- 成员实例路由（S01）：类成员按接收者对象所属的执行版本运行 ---- */

/* 在 owner 版本中定位同一成员：先看提示下标，再按成员路由键与调用签名查找 */
static int vm_find_member(const YkVmLoadedModule* owner, uint32_t hint_idx, uint64_t key_hash, uint64_t sig_hash, uint32_t* out_idx) {
    const YkVmModule* om = owner->module;
    if (om == NULL) {
        return 0;
    }
    if (hint_idx < om->func_count && om->funcs[hint_idx].recv_routed != 0u && om->funcs[hint_idx].mig_key_hash == key_hash && om->funcs[hint_idx].mig_call_sig_hash == sig_hash) {
        *out_idx = hint_idx;
        return 1;
    }
    for (uint32_t i = 0u; i < om->func_count; ++i) {
        const YkVmFunction* f = &om->funcs[i];
        if (f->recv_routed != 0u && f->mig_key_hash == key_hash && f->mig_call_sig_hash == sig_hash) {
            *out_idx = i;
            return 1;
        }
    }
    return 0;
}

static _Noreturn void vm_member_unavailable(YkSpace* space, const char* member, const YkTypeDesc* td) {
    char msg[384];
    snprintf(msg, sizeof(msg), "member '%s' is not available in the module instance that owns this '%s' object", member != NULL ? member : "<member>", (td != NULL && td->name != NULL) ? td->name : "<object>");
    yk_panic(space, msg);
}

/*
 * 按接收者确定成员的执行版本：VM 版本对象改指其所属版本中的同一成员（再按版本转发折叠），
 * AOT 实例对象返回其成员表项与实例号，由调用方经统一参数帧转入
 */
static const YkMemberEntry* vm_route_member(YkSpace* space, YkVmLoadedModule** io_lm, uint32_t* io_idx, const void* recv, uint32_t* out_aot_inst) {
    if (recv == NULL) {
        return NULL;
    }
    const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)recv);
    YkVmLoadedModule* owner = (YkVmLoadedModule*)td->vm_module;
    if (owner == *io_lm) {
        return NULL;
    }
    const YkVmFunction* fn = &(*io_lm)->module->funcs[*io_idx];
    if (owner == NULL) {
        if (td->aot_inst_id == 0u) {
            return NULL;
        }
        for (uint32_t i = 0u; td->members != NULL && i < td->member_count; ++i) {
            if (td->members[i].key_hash == fn->mig_key_hash && td->members[i].sig_hash == fn->mig_call_sig_hash && td->members[i].invoke != NULL) {
                *out_aot_inst = td->aot_inst_id;
                return &td->members[i];
            }
        }
        vm_member_unavailable(space, fn->name, td);
    }
    uint32_t idx = 0u;
    if (!vm_find_member(owner, *io_idx, fn->mig_key_hash, fn->mig_call_sig_hash, &idx)) {
        vm_member_unavailable(space, fn->name, td);
    }
    YkVmLoadedModule* target = owner;
    if (owner->forwarded != 0u) {
        vm_resolve_forwarded_func(owner, idx, &target, &idx);
    }
    *io_lm = target;
    *io_idx = idx;
    return NULL;
}

/* 以 AOT 实例拥有的对象为接收者：按被调成员的参数类型从寄存器打包统一参数帧并转入其成员入口 */
static void vm_invoke_aot_member(YkSpace* space, YkVmSpaceState* st, const YkVmModule* target_mod, const YkVmFunction* callee, const YkMemberEntry* entry, uint32_t inst_id, size_t fp, uint16_t a, uint16_t b) {
    _Alignas(16) uint8_t args_stack[256];
    size_t args_size = 0u;
    YkVmAlignedBuf args_buf = vm_prepare_c_args_buf(space, st, target_mod, callee->local_type_indices, callee->param_count, fp + b, args_stack, sizeof(args_stack), &args_size);
    const YkTypeDesc* rtd = &target_mod->types[callee->ret_type_idx].desc;
    _Alignas(16) uint8_t ret_stack[256];
    YkVmAlignedBuf ret_buf = vm_prepare_c_ret_buf(space, rtd, ret_stack, sizeof(ret_stack), &args_buf);
    entry->invoke(space, inst_id, args_size > 0u ? args_buf.ptr : NULL, ret_buf.ptr);
    vm_free_aligned_buf(&args_buf);
    vm_store_c_ret_buf(st, fp, a, rtd, &ret_buf);
}

static YkVmValue run_vm_loop(YkSpace* space, YkVmSpaceState* st, YkVmExecFrame* stop_frame) {
    YkVmExecFrame* ef = st->exec_frame_top;
    if (ef == stop_frame || ef == NULL) {
        YkVmValue z = {0};
        return z;
    }

    YkVmLoadedModule* lm = ef->loaded_mod;
    const YkVmModule* mod = ef->module;
    const YkVmFunction* fn = ef->fn;
    size_t fp = ef->fp;
    uint32_t pc = ef->pc;

    for (;;) {
        if (pc >= fn->insn_count) {
            YkVmValue ret_val = {0};
            YkVmExecFrame* prev = ef->prev;
            st->reg_top = ef->saved_reg_top;
            st->agg_top = ef->saved_agg_top;
            st->exec_frame_top = prev;
            --st->frame_depth;
            yk_frame_pop(space, &ef->yk_frame);
            if (prev == stop_frame) {
                return ret_val;
            }
            if (!ef->has_ret_agg) {
                st->reg_stack[prev->fp + ef->ret_reg] = ret_val;
            }
            ef = prev;
            lm = ef->loaded_mod;
            mod = ef->module;
            fn = ef->fn;
            fp = ef->fp;
            pc = ef->pc;
            continue;
        }

        uint64_t insn = fn->insns[pc];
        uint8_t op = yk_insn_op(insn);
        uint8_t subop = yk_insn_subop(insn);
        uint16_t a = yk_insn_a(insn);
        uint16_t b = yk_insn_b(insn);
        uint16_t c = yk_insn_c(insn);
        YkVmValue* regs = &st->reg_stack[fp];

        switch (op) {
        case YK_OP_NOP:
            ++pc;
            break;
        case YK_OP_CONST_IMM32: {
            uint32_t u = yk_insn_u32(insn);
            regs[a].u64 = 0;
            switch ((YkVmSubType)subop) {
            case YK_STY_BOOL:
                regs[a].b = (uint8_t)(u != 0u);
                break;
            case YK_STY_I8:
                regs[a].i8 = (int8_t)(uint8_t)u;
                break;
            case YK_STY_I16:
                regs[a].i16 = (int16_t)(uint16_t)u;
                break;
            case YK_STY_I32:
                regs[a].i32 = (int32_t)u;
                break;
            case YK_STY_U8:
                regs[a].u8 = (uint8_t)u;
                break;
            case YK_STY_U16:
                regs[a].u16 = (uint16_t)u;
                break;
            case YK_STY_U32:
            case YK_STY_CHAR:
            case YK_STY_F32:
                regs[a].u32 = u;
                break;
            default:
                regs[a].u32 = u;
                break;
            }
            ++pc;
            break;
        }
        case YK_OP_CONST_POOL: {
            uint32_t idx = yk_insn_u32(insn);
            if (subop == 1u) {
                YkString* s = (lm->const_strings != NULL) ? lm->const_strings[idx] : NULL;
                if (s == NULL) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    s = yk_string_new(space, mod->consts[idx].str_val, mod->consts[idx].str_len);
                    if (lm->failed == 0u && lm->const_strings != NULL) {
                        lm->const_strings[idx] = s;
                    }
                }
                regs[a].ptr = s;
            } else {
                regs[a].u64 = mod->consts[idx].u64_val;
            }
            ++pc;
            break;
        }
        case YK_OP_ZERO_AGG: {
            uint32_t tidx = yk_insn_u32(insn);
            uint32_t sz = mod->types[tidx].desc.size;
            if (sz > 0) {
                memset(st->agg_stack + regs[a].u64, 0, sz);
            }
            ++pc;
            break;
        }
        case YK_OP_MOV:
            if (subop == YK_STY_AGG) {
                uint32_t sz = mod->types[c].desc.size;
                if (sz > 0) {
                    memmove(st->agg_stack + regs[a].u64, st->agg_stack + regs[b].u64, sz);
                }
            } else {
                regs[a] = regs[b];
            }
            ++pc;
            break;
        case YK_OP_MOV_PTR:
            regs[a].u64 = regs[b].u64;
            ++pc;
            break;
        case YK_OP_LOAD_GLOBAL: {
            uint32_t gi = yk_insn_u32(insn);
            YkVmLoadedModule* eff_lm = lm;
            uint32_t eff_gi = gi;
            if (lm->forwarded != 0u) {
                vm_resolve_forwarded_global(lm, gi, &eff_lm, &eff_gi);
            }
            const YkVmModule* eff_mod = eff_lm->module;
            if (eff_lm->failed != 0u || eff_lm->global_states == NULL || eff_gi >= eff_mod->global_count || eff_lm->global_states[eff_gi] != (uint8_t)YK_GLOBAL_READY) {
                ef->yk_frame.line = lookup_line(fn, pc);
                vm_panic_global_unready(space, eff_lm, eff_gi);
            }
            if (subop == YK_STY_AGG) {
                uint32_t tidx = eff_mod->global_type_indices[eff_gi];
                uint32_t sz = eff_mod->types[tidx].desc.size;
                if (sz > 0) {
                    memcpy(st->agg_stack + regs[a].u64, eff_lm->global_agg_mem + eff_mod->global_agg_offsets[eff_gi], sz);
                }
            } else {
                regs[a] = eff_lm->globals[eff_gi];
            }
            ++pc;
            break;
        }
        case YK_OP_STORE_GLOBAL: {
            uint32_t gi = yk_insn_u32(insn);
            YkVmLoadedModule* eff_lm = lm;
            uint32_t eff_gi = gi;
            if (lm->forwarded != 0u) {
                vm_resolve_forwarded_global(lm, gi, &eff_lm, &eff_gi);
            }
            const YkVmModule* eff_mod = eff_lm->module;
            uint8_t is_init_store = (uint8_t)((subop & 0x80u) != 0u);
            uint8_t real_subop = (uint8_t)(subop & 0x7Fu);
            if (eff_lm->failed != 0u || eff_gi >= eff_mod->global_count || (!is_init_store && (eff_lm->global_states == NULL || eff_lm->global_states[eff_gi] != (uint8_t)YK_GLOBAL_READY))) {
                ef->yk_frame.line = lookup_line(fn, pc);
                vm_panic_global_unready(space, eff_lm, eff_gi);
            }
            if (real_subop == YK_STY_AGG) {
                uint32_t tidx = eff_mod->global_type_indices[eff_gi];
                uint32_t sz = eff_mod->types[tidx].desc.size;
                if (sz > 0) {
                    memcpy(eff_lm->global_agg_mem + eff_mod->global_agg_offsets[eff_gi], st->agg_stack + regs[a].u64, sz);
                }
            } else {
                eff_lm->globals[eff_gi] = regs[a];
            }
            ++pc;
            break;
        }
        case YK_OP_GLOBAL_BEGIN_INIT: {
            uint32_t gi = yk_insn_u32(insn);
            if (lm->failed != 0u) {
                ef->yk_frame.line = lookup_line(fn, pc);
                vm_panic_global_unready(space, lm, gi);
            }
            if (lm->global_states != NULL) {
                lm->global_states[gi] = (uint8_t)YK_GLOBAL_INITIALIZING;
            }
            ++pc;
            break;
        }
        case YK_OP_GLOBAL_FINISH_INIT: {
            uint32_t gi = yk_insn_u32(insn);
            if (lm->failed != 0u) {
                ef->yk_frame.line = lookup_line(fn, pc);
                vm_panic_global_unready(space, lm, gi);
            }
            if (lm->global_states != NULL) {
                lm->global_states[gi] = (uint8_t)YK_GLOBAL_READY;
            }
            ++pc;
            break;
        }
        case YK_OP_GLOBAL_IS_READY: {
            uint32_t gi = yk_insn_u32(insn);
            YkVmLoadedModule* eff_lm = lm;
            uint32_t eff_gi = gi;
            if (lm->forwarded != 0u) {
                vm_resolve_forwarded_global(lm, gi, &eff_lm, &eff_gi);
            }
            uint8_t rdy = (eff_lm->failed == 0u && eff_lm->global_states != NULL && eff_lm->module != NULL && eff_gi < eff_lm->module->global_count && eff_lm->global_states[eff_gi] == (uint8_t)YK_GLOBAL_READY) ? 1u : 0u;
            regs[a].u64 = 0ULL;
            regs[a].b = rdy;
            ++pc;
            break;
        }
        case YK_OP_NEG:
            regs[a].u64 = 0;
            switch ((YkVmSubType)subop) {
            case YK_STY_I8:
                regs[a].i8 = (int8_t)(uint8_t)(0u - (uint32_t)regs[b].u8);
                break;
            case YK_STY_I16:
                regs[a].i16 = (int16_t)(uint16_t)(0u - (uint32_t)regs[b].u16);
                break;
            case YK_STY_I32:
                regs[a].i32 = (int32_t)(0u - (uint32_t)regs[b].i32);
                break;
            case YK_STY_I64:
                regs[a].i64 = (int64_t)(0ULL - (uint64_t)regs[b].i64);
                break;
            case YK_STY_F32:
                regs[a].f32 = -regs[b].f32;
                break;
            case YK_STY_F64:
                regs[a].f64 = -regs[b].f64;
                break;
            default:
                break;
            }
            ++pc;
            break;
        case YK_OP_NOT:
            regs[a].u64 = 0;
            regs[a].b = (uint8_t)(regs[b].b == 0);
            ++pc;
            break;
        case YK_OP_INV:
            regs[a].u64 = 0;
            switch ((YkVmSubType)subop) {
            case YK_STY_I8:
            case YK_STY_U8:
                regs[a].u8 = (uint8_t)(~regs[b].u8);
                break;
            case YK_STY_I16:
            case YK_STY_U16:
                regs[a].u16 = (uint16_t)(~regs[b].u16);
                break;
            case YK_STY_I32:
            case YK_STY_U32:
                regs[a].u32 = ~regs[b].u32;
                break;
            case YK_STY_I64:
            case YK_STY_U64:
                regs[a].u64 = ~regs[b].u64;
                break;
            default:
                break;
            }
            ++pc;
            break;
        case YK_OP_ADD:
            regs[a].u64 = 0;
            switch ((YkVmSubType)subop) {
            case YK_STY_I8:
            case YK_STY_U8:
                regs[a].u8 = (uint8_t)((uint32_t)regs[b].u8 + (uint32_t)regs[c].u8);
                break;
            case YK_STY_I16:
            case YK_STY_U16:
                regs[a].u16 = (uint16_t)((uint32_t)regs[b].u16 + (uint32_t)regs[c].u16);
                break;
            case YK_STY_I32:
            case YK_STY_U32:
                regs[a].u32 = regs[b].u32 + regs[c].u32;
                break;
            case YK_STY_I64:
            case YK_STY_U64:
                regs[a].u64 = regs[b].u64 + regs[c].u64;
                break;
            case YK_STY_F32:
                regs[a].f32 = regs[b].f32 + regs[c].f32;
                break;
            case YK_STY_F64:
                regs[a].f64 = regs[b].f64 + regs[c].f64;
                break;
            default:
                break;
            }
            ++pc;
            break;
        case YK_OP_SUB:
            regs[a].u64 = 0;
            switch ((YkVmSubType)subop) {
            case YK_STY_I8:
            case YK_STY_U8:
                regs[a].u8 = (uint8_t)((uint32_t)regs[b].u8 - (uint32_t)regs[c].u8);
                break;
            case YK_STY_I16:
            case YK_STY_U16:
                regs[a].u16 = (uint16_t)((uint32_t)regs[b].u16 - (uint32_t)regs[c].u16);
                break;
            case YK_STY_I32:
            case YK_STY_U32:
                regs[a].u32 = regs[b].u32 - regs[c].u32;
                break;
            case YK_STY_I64:
            case YK_STY_U64:
                regs[a].u64 = regs[b].u64 - regs[c].u64;
                break;
            case YK_STY_F32:
                regs[a].f32 = regs[b].f32 - regs[c].f32;
                break;
            case YK_STY_F64:
                regs[a].f64 = regs[b].f64 - regs[c].f64;
                break;
            default:
                break;
            }
            ++pc;
            break;
        case YK_OP_MUL:
            regs[a].u64 = 0;
            switch ((YkVmSubType)subop) {
            case YK_STY_I8:
            case YK_STY_U8:
                regs[a].u8 = (uint8_t)((uint32_t)regs[b].u8 * (uint32_t)regs[c].u8);
                break;
            case YK_STY_I16:
            case YK_STY_U16:
                regs[a].u16 = (uint16_t)((uint32_t)regs[b].u16 * (uint32_t)regs[c].u16);
                break;
            case YK_STY_I32:
            case YK_STY_U32:
                regs[a].u32 = regs[b].u32 * regs[c].u32;
                break;
            case YK_STY_I64:
            case YK_STY_U64:
                regs[a].u64 = regs[b].u64 * regs[c].u64;
                break;
            case YK_STY_F32:
                regs[a].f32 = regs[b].f32 * regs[c].f32;
                break;
            case YK_STY_F64:
                regs[a].f64 = regs[b].f64 * regs[c].f64;
                break;
            default:
                break;
            }
            ++pc;
            break;
        case YK_OP_DIV:
            regs[a].u64 = 0;
            switch ((YkVmSubType)subop) {
            case YK_STY_I8:
                if (regs[c].i8 == 0) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].i8 = (regs[b].i8 == INT8_MIN && regs[c].i8 == -1) ? INT8_MIN : (int8_t)(regs[b].i8 / regs[c].i8);
                break;
            case YK_STY_I16:
                if (regs[c].i16 == 0) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].i16 = (regs[b].i16 == INT16_MIN && regs[c].i16 == -1) ? INT16_MIN : (int16_t)(regs[b].i16 / regs[c].i16);
                break;
            case YK_STY_I32:
                if (regs[c].i32 == 0) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].i32 = (regs[b].i32 == INT32_MIN && regs[c].i32 == -1) ? INT32_MIN : (regs[b].i32 / regs[c].i32);
                break;
            case YK_STY_I64:
                if (regs[c].i64 == 0) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].i64 = (regs[b].i64 == INT64_MIN && regs[c].i64 == -1) ? INT64_MIN : (regs[b].i64 / regs[c].i64);
                break;
            case YK_STY_U8:
                if (regs[c].u8 == 0u) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].u8 = (uint8_t)(regs[b].u8 / regs[c].u8);
                break;
            case YK_STY_U16:
                if (regs[c].u16 == 0u) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].u16 = (uint16_t)(regs[b].u16 / regs[c].u16);
                break;
            case YK_STY_U32:
                if (regs[c].u32 == 0u) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].u32 = regs[b].u32 / regs[c].u32;
                break;
            case YK_STY_U64:
                if (regs[c].u64 == 0ULL) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].u64 = regs[b].u64 / regs[c].u64;
                break;
            case YK_STY_F32:
                regs[a].f32 = regs[b].f32 / regs[c].f32;
                break;
            case YK_STY_F64:
                regs[a].f64 = regs[b].f64 / regs[c].f64;
                break;
            default:
                break;
            }
            ++pc;
            break;
        case YK_OP_REM:
            regs[a].u64 = 0;
            switch ((YkVmSubType)subop) {
            case YK_STY_I8:
                if (regs[c].i8 == 0) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].i8 = (regs[b].i8 == INT8_MIN && regs[c].i8 == -1) ? 0 : (int8_t)(regs[b].i8 % regs[c].i8);
                break;
            case YK_STY_I16:
                if (regs[c].i16 == 0) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].i16 = (regs[b].i16 == INT16_MIN && regs[c].i16 == -1) ? 0 : (int16_t)(regs[b].i16 % regs[c].i16);
                break;
            case YK_STY_I32:
                if (regs[c].i32 == 0) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].i32 = (regs[b].i32 == INT32_MIN && regs[c].i32 == -1) ? 0 : (regs[b].i32 % regs[c].i32);
                break;
            case YK_STY_I64:
                if (regs[c].i64 == 0) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].i64 = (regs[b].i64 == INT64_MIN && regs[c].i64 == -1) ? 0 : (regs[b].i64 % regs[c].i64);
                break;
            case YK_STY_U8:
                if (regs[c].u8 == 0u) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].u8 = (uint8_t)(regs[b].u8 % regs[c].u8);
                break;
            case YK_STY_U16:
                if (regs[c].u16 == 0u) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].u16 = (uint16_t)(regs[b].u16 % regs[c].u16);
                break;
            case YK_STY_U32:
                if (regs[c].u32 == 0u) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].u32 = regs[b].u32 % regs[c].u32;
                break;
            case YK_STY_U64:
                if (regs[c].u64 == 0ULL) {
                    ef->yk_frame.line = lookup_line(fn, pc);
                    yk_panic(space, "integer division by zero");
                }
                regs[a].u64 = regs[b].u64 % regs[c].u64;
                break;
            case YK_STY_F32:
                regs[a].f32 = fmodf(regs[b].f32, regs[c].f32);
                break;
            case YK_STY_F64:
                regs[a].f64 = fmod(regs[b].f64, regs[c].f64);
                break;
            default:
                break;
            }
            ++pc;
            break;
        case YK_OP_BAND:
            regs[a].u64 = 0;
            switch ((YkVmSubType)subop) {
            case YK_STY_I8:
            case YK_STY_U8:
                regs[a].u8 = (uint8_t)(regs[b].u8 & regs[c].u8);
                break;
            case YK_STY_I16:
            case YK_STY_U16:
                regs[a].u16 = (uint16_t)(regs[b].u16 & regs[c].u16);
                break;
            case YK_STY_I32:
            case YK_STY_U32:
                regs[a].u32 = regs[b].u32 & regs[c].u32;
                break;
            case YK_STY_I64:
            case YK_STY_U64:
                regs[a].u64 = regs[b].u64 & regs[c].u64;
                break;
            default:
                break;
            }
            ++pc;
            break;
        case YK_OP_BOR:
            regs[a].u64 = 0;
            switch ((YkVmSubType)subop) {
            case YK_STY_I8:
            case YK_STY_U8:
                regs[a].u8 = (uint8_t)(regs[b].u8 | regs[c].u8);
                break;
            case YK_STY_I16:
            case YK_STY_U16:
                regs[a].u16 = (uint16_t)(regs[b].u16 | regs[c].u16);
                break;
            case YK_STY_I32:
            case YK_STY_U32:
                regs[a].u32 = regs[b].u32 | regs[c].u32;
                break;
            case YK_STY_I64:
            case YK_STY_U64:
                regs[a].u64 = regs[b].u64 | regs[c].u64;
                break;
            default:
                break;
            }
            ++pc;
            break;
        case YK_OP_BXOR:
            regs[a].u64 = 0;
            switch ((YkVmSubType)subop) {
            case YK_STY_I8:
            case YK_STY_U8:
                regs[a].u8 = (uint8_t)(regs[b].u8 ^ regs[c].u8);
                break;
            case YK_STY_I16:
            case YK_STY_U16:
                regs[a].u16 = (uint16_t)(regs[b].u16 ^ regs[c].u16);
                break;
            case YK_STY_I32:
            case YK_STY_U32:
                regs[a].u32 = regs[b].u32 ^ regs[c].u32;
                break;
            case YK_STY_I64:
            case YK_STY_U64:
                regs[a].u64 = regs[b].u64 ^ regs[c].u64;
                break;
            default:
                break;
            }
            ++pc;
            break;
        case YK_OP_SHL: {
            regs[a].u64 = 0;
            uint32_t n = (uint32_t)regs[c].i32;
            switch ((YkVmSubType)subop) {
            case YK_STY_I8:
            case YK_STY_U8:
                regs[a].u8 = (uint8_t)((uint32_t)regs[b].u8 << (n & 7u));
                break;
            case YK_STY_I16:
            case YK_STY_U16:
                regs[a].u16 = (uint16_t)((uint32_t)regs[b].u16 << (n & 15u));
                break;
            case YK_STY_I32:
            case YK_STY_U32:
                regs[a].u32 = regs[b].u32 << (n & 31u);
                break;
            case YK_STY_I64:
            case YK_STY_U64:
                regs[a].u64 = regs[b].u64 << (n & 63u);
                break;
            default:
                break;
            }
            ++pc;
            break;
        }
        case YK_OP_SHR: {
            regs[a].u64 = 0;
            uint32_t n = (uint32_t)regs[c].i32;
            switch ((YkVmSubType)subop) {
            case YK_STY_I8: {
                uint32_t k = n & 7u;
                uint8_t u = regs[b].u8;
                uint8_t fill = (regs[b].i8 < 0 && k > 0u) ? (uint8_t)(0xFFu << (8u - k)) : 0u;
                regs[a].u8 = (uint8_t)((u >> k) | fill);
                break;
            }
            case YK_STY_I16: {
                uint32_t k = n & 15u;
                uint16_t u = regs[b].u16;
                uint16_t fill = (regs[b].i16 < 0 && k > 0u) ? (uint16_t)(0xFFFFu << (16u - k)) : 0u;
                regs[a].u16 = (uint16_t)((u >> k) | fill);
                break;
            }
            case YK_STY_I32: {
                uint32_t k = n & 31u;
                uint32_t u = regs[b].u32;
                uint32_t fill = (regs[b].i32 < 0 && k > 0u) ? (0xFFFFFFFFu << (32u - k)) : 0u;
                regs[a].u32 = (u >> k) | fill;
                break;
            }
            case YK_STY_I64: {
                uint32_t k = n & 63u;
                uint64_t u = regs[b].u64;
                uint64_t fill = (regs[b].i64 < 0 && k > 0u) ? (0xFFFFFFFFFFFFFFFFULL << (64u - k)) : 0ULL;
                regs[a].u64 = (u >> k) | fill;
                break;
            }
            case YK_STY_U8:
                regs[a].u8 = (uint8_t)(regs[b].u8 >> (n & 7u));
                break;
            case YK_STY_U16:
                regs[a].u16 = (uint16_t)(regs[b].u16 >> (n & 15u));
                break;
            case YK_STY_U32:
                regs[a].u32 = regs[b].u32 >> (n & 31u);
                break;
            case YK_STY_U64:
                regs[a].u64 = regs[b].u64 >> (n & 63u);
                break;
            default:
                break;
            }
            ++pc;
            break;
        }
        case YK_OP_USHR: {
            regs[a].u64 = 0;
            uint32_t n = (uint32_t)regs[c].i32;
            switch ((YkVmSubType)subop) {
            case YK_STY_I8:
            case YK_STY_U8:
                regs[a].u8 = (uint8_t)(regs[b].u8 >> (n & 7u));
                break;
            case YK_STY_I16:
            case YK_STY_U16:
                regs[a].u16 = (uint16_t)(regs[b].u16 >> (n & 15u));
                break;
            case YK_STY_I32:
            case YK_STY_U32:
                regs[a].u32 = regs[b].u32 >> (n & 31u);
                break;
            case YK_STY_I64:
            case YK_STY_U64:
                regs[a].u64 = regs[b].u64 >> (n & 63u);
                break;
            default:
                break;
            }
            ++pc;
            break;
        }
        case YK_OP_EQ:
        case YK_OP_NE:
        case YK_OP_LT:
        case YK_OP_LE:
        case YK_OP_GT:
        case YK_OP_GE: {
            uint8_t res = 0;
            switch ((YkVmSubType)subop) {
            case YK_STY_BOOL: {
                uint8_t lb = (uint8_t)(regs[b].b != 0);
                uint8_t rb = (uint8_t)(regs[c].b != 0);
                res = (op == YK_OP_EQ) ? (uint8_t)(lb == rb) : (uint8_t)(lb != rb);
                break;
            }
            case YK_STY_I8:
                res = (op == YK_OP_EQ) ? (regs[b].i8 == regs[c].i8)
                                       : ((op == YK_OP_NE) ? (regs[b].i8 != regs[c].i8)
                                                           : ((op == YK_OP_LT) ? (regs[b].i8 < regs[c].i8) : ((op == YK_OP_LE) ? (regs[b].i8 <= regs[c].i8) : ((op == YK_OP_GT) ? (regs[b].i8 > regs[c].i8) : (regs[b].i8 >= regs[c].i8)))));
                break;
            case YK_STY_I16:
                res = (op == YK_OP_EQ)
                          ? (regs[b].i16 == regs[c].i16)
                          : ((op == YK_OP_NE) ? (regs[b].i16 != regs[c].i16)
                                              : ((op == YK_OP_LT) ? (regs[b].i16 < regs[c].i16) : ((op == YK_OP_LE) ? (regs[b].i16 <= regs[c].i16) : ((op == YK_OP_GT) ? (regs[b].i16 > regs[c].i16) : (regs[b].i16 >= regs[c].i16)))));
                break;
            case YK_STY_I32:
                res = (op == YK_OP_EQ)
                          ? (regs[b].i32 == regs[c].i32)
                          : ((op == YK_OP_NE) ? (regs[b].i32 != regs[c].i32)
                                              : ((op == YK_OP_LT) ? (regs[b].i32 < regs[c].i32) : ((op == YK_OP_LE) ? (regs[b].i32 <= regs[c].i32) : ((op == YK_OP_GT) ? (regs[b].i32 > regs[c].i32) : (regs[b].i32 >= regs[c].i32)))));
                break;
            case YK_STY_I64:
                res = (op == YK_OP_EQ)
                          ? (regs[b].i64 == regs[c].i64)
                          : ((op == YK_OP_NE) ? (regs[b].i64 != regs[c].i64)
                                              : ((op == YK_OP_LT) ? (regs[b].i64 < regs[c].i64) : ((op == YK_OP_LE) ? (regs[b].i64 <= regs[c].i64) : ((op == YK_OP_GT) ? (regs[b].i64 > regs[c].i64) : (regs[b].i64 >= regs[c].i64)))));
                break;
            case YK_STY_U8:
                res = (op == YK_OP_EQ) ? (regs[b].u8 == regs[c].u8)
                                       : ((op == YK_OP_NE) ? (regs[b].u8 != regs[c].u8)
                                                           : ((op == YK_OP_LT) ? (regs[b].u8 < regs[c].u8) : ((op == YK_OP_LE) ? (regs[b].u8 <= regs[c].u8) : ((op == YK_OP_GT) ? (regs[b].u8 > regs[c].u8) : (regs[b].u8 >= regs[c].u8)))));
                break;
            case YK_STY_U16:
                res = (op == YK_OP_EQ)
                          ? (regs[b].u16 == regs[c].u16)
                          : ((op == YK_OP_NE) ? (regs[b].u16 != regs[c].u16)
                                              : ((op == YK_OP_LT) ? (regs[b].u16 < regs[c].u16) : ((op == YK_OP_LE) ? (regs[b].u16 <= regs[c].u16) : ((op == YK_OP_GT) ? (regs[b].u16 > regs[c].u16) : (regs[b].u16 >= regs[c].u16)))));
                break;
            case YK_STY_U32:
            case YK_STY_CHAR:
                res = (op == YK_OP_EQ)
                          ? (regs[b].u32 == regs[c].u32)
                          : ((op == YK_OP_NE) ? (regs[b].u32 != regs[c].u32)
                                              : ((op == YK_OP_LT) ? (regs[b].u32 < regs[c].u32) : ((op == YK_OP_LE) ? (regs[b].u32 <= regs[c].u32) : ((op == YK_OP_GT) ? (regs[b].u32 > regs[c].u32) : (regs[b].u32 >= regs[c].u32)))));
                break;
            case YK_STY_U64:
                res = (op == YK_OP_EQ)
                          ? (regs[b].u64 == regs[c].u64)
                          : ((op == YK_OP_NE) ? (regs[b].u64 != regs[c].u64)
                                              : ((op == YK_OP_LT) ? (regs[b].u64 < regs[c].u64) : ((op == YK_OP_LE) ? (regs[b].u64 <= regs[c].u64) : ((op == YK_OP_GT) ? (regs[b].u64 > regs[c].u64) : (regs[b].u64 >= regs[c].u64)))));
                break;
            case YK_STY_F32:
                res = (op == YK_OP_EQ)
                          ? (regs[b].f32 == regs[c].f32)
                          : ((op == YK_OP_NE) ? (regs[b].f32 != regs[c].f32)
                                              : ((op == YK_OP_LT) ? (regs[b].f32 < regs[c].f32) : ((op == YK_OP_LE) ? (regs[b].f32 <= regs[c].f32) : ((op == YK_OP_GT) ? (regs[b].f32 > regs[c].f32) : (regs[b].f32 >= regs[c].f32)))));
                break;
            case YK_STY_F64:
                res = (op == YK_OP_EQ)
                          ? (regs[b].f64 == regs[c].f64)
                          : ((op == YK_OP_NE) ? (regs[b].f64 != regs[c].f64)
                                              : ((op == YK_OP_LT) ? (regs[b].f64 < regs[c].f64) : ((op == YK_OP_LE) ? (regs[b].f64 <= regs[c].f64) : ((op == YK_OP_GT) ? (regs[b].f64 > regs[c].f64) : (regs[b].f64 >= regs[c].f64)))));
                break;
            case YK_STY_REF:
            case YK_STY_STR:
                res = (op == YK_OP_EQ) ? (uint8_t)(regs[b].ptr == regs[c].ptr) : (uint8_t)(regs[b].ptr != regs[c].ptr);
                break;
            case YK_STY_UNIT:
                res = (op == YK_OP_EQ) ? 1u : 0u;
                break;
            default:
                break;
            }
            regs[a].u64 = 0;
            regs[a].b = res;
            ++pc;
            break;
        }
        case YK_OP_NUM_CAST: {
            YkVmSubType src_ty = (YkVmSubType)subop;
            YkVmSubType dst_ty = (YkVmSubType)c;
            regs[a].u64 = 0;
            if (src_ty == YK_STY_F32 || src_ty == YK_STY_F64) {
                double dv = (src_ty == YK_STY_F32) ? (double)regs[b].f32 : regs[b].f64;
                switch (dst_ty) {
                case YK_STY_I8:
                    regs[a].i8 = yk_f64_to_i8(dv);
                    break;
                case YK_STY_I16:
                    regs[a].i16 = yk_f64_to_i16(dv);
                    break;
                case YK_STY_I32:
                    regs[a].i32 = yk_f64_to_i32(dv);
                    break;
                case YK_STY_I64:
                    regs[a].i64 = yk_f64_to_i64(dv);
                    break;
                case YK_STY_U8:
                    regs[a].u8 = yk_f64_to_u8(dv);
                    break;
                case YK_STY_U16:
                    regs[a].u16 = yk_f64_to_u16(dv);
                    break;
                case YK_STY_U32:
                    regs[a].u32 = yk_f64_to_u32(dv);
                    break;
                case YK_STY_U64:
                    regs[a].u64 = yk_f64_to_u64(dv);
                    break;
                case YK_STY_F32:
                    regs[a].f32 = (float)dv;
                    break;
                case YK_STY_F64:
                    regs[a].f64 = dv;
                    break;
                default:
                    break;
                }
            } else {
                int src_signed = (src_ty == YK_STY_I8 || src_ty == YK_STY_I16 || src_ty == YK_STY_I32 || src_ty == YK_STY_I64);
                int64_t sv = 0;
                uint64_t uv = 0;
                if (src_signed) {
                    sv = (src_ty == YK_STY_I8) ? (int64_t)regs[b].i8 : ((src_ty == YK_STY_I16) ? (int64_t)regs[b].i16 : ((src_ty == YK_STY_I32) ? (int64_t)regs[b].i32 : regs[b].i64));
                    uv = (uint64_t)sv;
                } else {
                    uv = (src_ty == YK_STY_U8) ? (uint64_t)regs[b].u8 : ((src_ty == YK_STY_U16) ? (uint64_t)regs[b].u16 : ((src_ty == YK_STY_U32) ? (uint64_t)regs[b].u32 : regs[b].u64));
                }
                switch (dst_ty) {
                case YK_STY_I8:
                    regs[a].i8 = (int8_t)(uint8_t)uv;
                    break;
                case YK_STY_I16:
                    regs[a].i16 = (int16_t)(uint16_t)uv;
                    break;
                case YK_STY_I32:
                    regs[a].i32 = (int32_t)(uint32_t)uv;
                    break;
                case YK_STY_I64:
                    regs[a].i64 = src_signed ? sv : (int64_t)uv;
                    break;
                case YK_STY_U8:
                    regs[a].u8 = (uint8_t)uv;
                    break;
                case YK_STY_U16:
                    regs[a].u16 = (uint16_t)uv;
                    break;
                case YK_STY_U32:
                    regs[a].u32 = (uint32_t)uv;
                    break;
                case YK_STY_U64:
                    regs[a].u64 = uv;
                    break;
                case YK_STY_F32:
                    regs[a].f32 = src_signed ? (float)sv : (float)uv;
                    break;
                case YK_STY_F64:
                    regs[a].f64 = src_signed ? (double)sv : (double)uv;
                    break;
                default:
                    break;
                }
            }
            ++pc;
            break;
        }
        case YK_OP_CHAR_FROM_INT:
            ef->yk_frame.line = lookup_line(fn, pc);
            regs[a].u64 = 0;
            regs[a].u32 = yk_char_from_i32(space, regs[b].i32);
            ++pc;
            break;
        case YK_OP_CHAR_CODE:
            regs[a].u64 = 0;
            regs[a].i32 = (int32_t)regs[b].u32;
            ++pc;
            break;
        case YK_OP_FLOAT_TO_BITS:
            regs[a].u64 = 0;
            if (subop == (uint8_t)YK_STY_F32) {
                int32_t bits = 0;
                memcpy(&bits, &regs[b].f32, sizeof(bits));
                regs[a].i32 = bits;
            } else {
                int64_t bits = 0;
                memcpy(&bits, &regs[b].f64, sizeof(bits));
                regs[a].i64 = bits;
            }
            ++pc;
            break;
        case YK_OP_FLOAT_FROM_BITS:
            regs[a].u64 = 0;
            if (subop == (uint8_t)YK_STY_F32) {
                float fv = 0.0f;
                int32_t bits = regs[b].i32;
                memcpy(&fv, &bits, sizeof(fv));
                regs[a].f32 = fv;
            } else {
                double dv = 0.0;
                int64_t bits = regs[b].i64;
                memcpy(&dv, &bits, sizeof(dv));
                regs[a].f64 = dv;
            }
            ++pc;
            break;
        case YK_OP_CHAR_ADD_INT:
            ef->yk_frame.line = lookup_line(fn, pc);
            regs[a].u64 = 0;
            regs[a].u32 = yk_char_add_i32(space, regs[b].u32, regs[c].i32);
            ++pc;
            break;
        case YK_OP_CHAR_SUB_INT:
            ef->yk_frame.line = lookup_line(fn, pc);
            regs[a].u64 = 0;
            regs[a].u32 = yk_char_sub_i32(space, regs[b].u32, regs[c].i32);
            ++pc;
            break;
        case YK_OP_CHAR_SUB_CHAR:
            regs[a].u64 = 0;
            regs[a].i32 = (int32_t)((int64_t)regs[b].u32 - (int64_t)regs[c].u32);
            ++pc;
            break;
        case YK_OP_STR_LEN:
            regs[a].u64 = 0;
            regs[a].i32 = (int32_t)yk_string_len((const YkString*)regs[b].ptr);
            ++pc;
            break;
        case YK_OP_STR_CONCAT:
            ef->yk_frame.line = lookup_line(fn, pc);
            regs[a].ptr = yk_string_concat(space, (const YkString*)regs[b].ptr, (const YkString*)regs[c].ptr);
            ++pc;
            break;
        case YK_OP_STR_EQ:
            regs[a].u64 = 0;
            regs[a].b = (uint8_t)yk_string_equals((const YkString*)regs[b].ptr, (const YkString*)regs[c].ptr);
            ++pc;
            break;
        case YK_OP_STR_HASH:
            regs[a].u64 = 0;
            regs[a].i32 = yk_string_hash((const YkString*)regs[b].ptr);
            ++pc;
            break;
        case YK_OP_STR_TRIM_INDENT:
            ef->yk_frame.line = lookup_line(fn, pc);
            regs[a].ptr = yk_string_trim_indent(space, (const YkString*)regs[b].ptr);
            ++pc;
            break;
        case YK_OP_STR_DECODE_NEXT: {
            uint32_t cur = (uint32_t)regs[c].i32;
            uint32_t cp = 0;
            int32_t has = yk_string_decode_next((const YkString*)regs[b].ptr, &cur, &cp);
            regs[c].i32 = (int32_t)cur;
            regs[c + 1u].u64 = 0;
            regs[c + 1u].u32 = cp;
            regs[a].u64 = 0;
            regs[a].b = (uint8_t)(has != 0);
            ++pc;
            break;
        }
        case YK_OP_FMT_SCALAR:
            ef->yk_frame.line = lookup_line(fn, pc);
            switch ((YkVmSubType)subop) {
            case YK_STY_BOOL:
                regs[a].ptr = yk_fmt_bool(space, regs[b].b);
                break;
            case YK_STY_I8:
                regs[a].ptr = yk_fmt_i32(space, (int32_t)regs[b].i8);
                break;
            case YK_STY_I16:
                regs[a].ptr = yk_fmt_i32(space, (int32_t)regs[b].i16);
                break;
            case YK_STY_I32:
                regs[a].ptr = yk_fmt_i32(space, regs[b].i32);
                break;
            case YK_STY_I64:
                regs[a].ptr = yk_fmt_i64(space, regs[b].i64);
                break;
            case YK_STY_U8:
                regs[a].ptr = yk_fmt_u32(space, (uint32_t)regs[b].u8);
                break;
            case YK_STY_U16:
                regs[a].ptr = yk_fmt_u32(space, (uint32_t)regs[b].u16);
                break;
            case YK_STY_U32:
                regs[a].ptr = yk_fmt_u32(space, regs[b].u32);
                break;
            case YK_STY_U64:
                regs[a].ptr = yk_fmt_u64(space, regs[b].u64);
                break;
            case YK_STY_F32:
                regs[a].ptr = yk_fmt_f32(space, regs[b].f32);
                break;
            case YK_STY_F64:
                regs[a].ptr = yk_fmt_f64(space, regs[b].f64);
                break;
            case YK_STY_CHAR:
                regs[a].ptr = yk_fmt_char(space, regs[b].u32);
                break;
            case YK_STY_UNIT:
                regs[a].ptr = yk_fmt_unit(space);
                break;
            case YK_STY_STR:
                regs[a].ptr = regs[b].ptr;
                break;
            default:
                regs[a].ptr = yk_string_new(space, "", 0u);
                break;
            }
            ++pc;
            break;
        case YK_OP_HASH_SCALAR:
            regs[a].u64 = 0;
            switch ((YkVmSubType)subop) {
            case YK_STY_BOOL:
                regs[a].i32 = (regs[b].b != 0) ? 1231 : 1237;
                break;
            case YK_STY_I8:
                regs[a].i32 = (int32_t)regs[b].i8;
                break;
            case YK_STY_I16:
                regs[a].i32 = (int32_t)regs[b].i16;
                break;
            case YK_STY_I32:
                regs[a].i32 = regs[b].i32;
                break;
            case YK_STY_U8:
                regs[a].i32 = (int32_t)regs[b].u8;
                break;
            case YK_STY_U16:
                regs[a].i32 = (int32_t)regs[b].u16;
                break;
            case YK_STY_U32:
            case YK_STY_CHAR:
                regs[a].i32 = (int32_t)regs[b].u32;
                break;
            case YK_STY_I64:
            case YK_STY_U64:
                regs[a].i32 = (int32_t)(uint32_t)(regs[b].u64 ^ (regs[b].u64 >> 32u));
                break;
            case YK_STY_F32:
                regs[a].i32 = yk_hash_f32(regs[b].f32);
                break;
            case YK_STY_F64:
                regs[a].i32 = yk_hash_f64(regs[b].f64);
                break;
            default:
                regs[a].i32 = 0;
                break;
            }
            ++pc;
            break;
        case YK_OP_FIELD_GET: {
            uint32_t sty = fn->local_type_indices[b];
            const YkVmStructField* fld = &mod->types[sty].fields[c];
            const uint8_t* src = st->agg_stack + regs[b].u64 + fld->offset;
            if (subop == YK_STY_AGG) {
                uint32_t fsz = mod->types[fld->type_idx].desc.size;
                if (fsz > 0) {
                    memcpy(st->agg_stack + regs[a].u64, src, fsz);
                }
            } else {
                regs[a] = read_mem_val(src, subop);
            }
            ++pc;
            break;
        }
        case YK_OP_FIELD_SET: {
            uint32_t sty = fn->local_type_indices[a];
            const YkVmStructField* fld = &mod->types[sty].fields[c];
            uint8_t* dst = st->agg_stack + regs[a].u64 + fld->offset;
            uint32_t fsz = mod->types[fld->type_idx].desc.size;
            write_mem_val(dst, subop, regs[b], fsz, st->agg_stack);
            ++pc;
            break;
        }
        case YK_OP_CLASS_ALLOC: {
            ef->yk_frame.line = lookup_line(fn, pc);
            uint32_t tidx = yk_insn_u32(insn);
            const YkTypeDesc* ctd = &mod->types[tidx].desc;
            size_t hsz = (ctd->heap_size > 0u) ? ctd->heap_size : 24u;
            regs[a].ptr = yk_alloc(space, ctd, hsz);
            ++pc;
            break;
        }
        case YK_OP_CLASS_FIELD_GET: {
            uint32_t sty = fn->local_type_indices[b];
            const YkVmStructField* fld = &mod->types[sty].fields[c];
            const uint8_t* src = (const uint8_t*)regs[b].ptr + fld->offset;
            if (subop == YK_STY_AGG) {
                uint32_t fsz = mod->types[fld->type_idx].desc.size;
                if (fsz > 0) {
                    memcpy(st->agg_stack + regs[a].u64, src, fsz);
                }
            } else {
                regs[a] = read_mem_val(src, subop);
            }
            ++pc;
            break;
        }
        case YK_OP_CLASS_FIELD_SET: {
            uint32_t sty = fn->local_type_indices[a];
            const YkVmStructField* fld = &mod->types[sty].fields[c];
            uint8_t* dst = (uint8_t*)regs[a].ptr + fld->offset;
            uint32_t fsz = mod->types[fld->type_idx].desc.size;
            write_mem_val(dst, subop, regs[b], fsz, st->agg_stack);
            ++pc;
            break;
        }
        case YK_OP_GET_SINGLETON: {
            ef->yk_frame.line = lookup_line(fn, pc);
            uint32_t sidx = yk_insn_u32(insn);
            YkVmLoadedModule* target_lm = lm;
            uint32_t target_sidx = sidx;
            if (lm->forwarded != 0u) {
                vm_resolve_forwarded_singleton(lm, sidx, &target_lm, &target_sidx);
            }
            const YkVmModule* target_mod = target_lm->module;
            if (target_lm->failed != 0u || target_sidx >= target_mod->singleton_count) {
                char msg[256];
                snprintf(msg, sizeof(msg), "cannot access singleton '%s' of failed module '%s'",
                         (target_sidx < target_mod->singleton_count && target_mod->singletons[target_sidx].name != NULL) ? target_mod->singletons[target_sidx].name : "<object>", target_mod->name != NULL ? target_mod->name : "<module>");
                yk_panic(space, msg);
            }
            if (target_lm->retired_hot_swap != 0u) {
                char msg[256];
                snprintf(msg, sizeof(msg), "singleton '%s' of module '%s' no longer exists after hot-replace", target_mod->singletons[target_sidx].name != NULL ? target_mod->singletons[target_sidx].name : "<object>",
                         target_mod->name != NULL ? target_mod->name : "<module>");
                yk_panic(space, msg);
            }
            YkSingletonSlot* sslot = &target_lm->singletons[target_sidx];
            if (sslot->state == YK_SINGLETON_READY) {
                regs[a].ptr = sslot->instance;
                ++pc;
                break;
            }
            if (sslot->state == YK_SINGLETON_FAILED || sslot->state == YK_SINGLETON_INITIALIZING) {
                ykrt_singleton_panic_state(space, sslot);
            }
            uint32_t init_idx = target_mod->singletons[target_sidx].init_func_idx;
            const YkVmFunction* callee = &target_mod->funcs[init_idx];
            size_t next_fp = ef->callee_top;
            size_t next_agg_base = align_up_sz(ef->next_agg_base, callee->agg_frame_align);
            size_t need_regs = next_fp + (size_t)callee->reg_count;
            size_t need_agg = next_agg_base + callee->agg_frame_size;
            if (!ensure_reg_stack(st, need_regs) || !ensure_agg_stack(st, need_agg)) {
                yk_panic(space, "VM stack overflow");
            }
            if (callee->reg_count > 0) {
                memset(&st->reg_stack[next_fp], 0, sizeof(YkVmValue) * (size_t)callee->reg_count);
            }
            if (callee->agg_frame_size > 0) {
                memset(st->agg_stack + next_agg_base, 0, callee->agg_frame_size);
                for (uint16_t ri = 0; ri < callee->reg_count; ++ri) {
                    const YkTypeDesc* td = &target_mod->types[callee->local_type_indices[ri]].desc;
                    if (is_agg_kind(td->kind) && !(ri == 0 && callee->first_param_mut_ref)) {
                        st->reg_stack[next_fp + ri].u64 = (uint64_t)(next_agg_base + callee->reg_agg_offsets[ri]);
                    }
                }
            }
            ykrt_singleton_push_init(space, sslot);
            ef->pc = pc + 1u;
            ef = push_vm_frame(space, st, target_lm, init_idx, next_fp, next_agg_base, ef->callee_top, ef->next_agg_base, a, 0, 0u);
            ef->init_singleton_slot = sslot;
            lm = ef->loaded_mod;
            mod = ef->module;
            fn = ef->fn;
            fp = ef->fp;
            pc = 0u;
            break;
        }
        case YK_OP_REF_EQ:
            regs[a].u64 = 0;
            regs[a].b = (uint8_t)(regs[b].ptr == regs[c].ptr);
            ++pc;
            break;
        case YK_OP_REF_NE:
            regs[a].u64 = 0;
            regs[a].b = (uint8_t)(regs[b].ptr != regs[c].ptr);
            ++pc;
            break;
        case YK_OP_DEFAULT_TO_STR:
            ef->yk_frame.line = lookup_line(fn, pc);
            regs[a].ptr = yk_default_to_string(space, regs[b].ptr);
            ++pc;
            break;
        case YK_OP_OBJ_ID_HASH:
            regs[a].u64 = 0;
            regs[a].i32 = yk_object_identity_hash(space, regs[b].ptr);
            ++pc;
            break;
        case YK_OP_ANY_TO_STR: {
            ef->yk_frame.line = lookup_line(fn, pc);
            void* obj = regs[b].ptr;
            if (obj == NULL) {
                regs[a].ptr = yk_string_new(space, "null", 4u);
                ++pc;
                break;
            }
            const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
            const YkVMethodEntry* entry = (td != NULL && td->base_vtable != NULL) ? &td->base_vtable[YK_BASE_VSLOT_TO_STRING] : NULL;
            if (entry != NULL && entry->aot_fn != NULL) {
                YkString* res_str = NULL;
                entry->aot_fn(space, td->aot_inst_id, &obj, &res_str);
                regs = &st->reg_stack[fp];
                regs[a].ptr = res_str;
                ++pc;
            } else if (entry != NULL && entry->vm_func_idx != UINT32_MAX && td != NULL && td->vm_module != NULL) {
                YkVmLoadedModule* target_lm = (YkVmLoadedModule*)td->vm_module;
                const YkVmModule* target_mod = target_lm->module;
                const YkVmFunction* callee = &target_mod->funcs[entry->vm_func_idx];
                size_t next_fp = ef->callee_top;
                size_t next_agg_base = align_up_sz(ef->next_agg_base, callee->agg_frame_align);
                if (!ensure_reg_stack(st, next_fp + (size_t)callee->reg_count) || !ensure_agg_stack(st, next_agg_base + callee->agg_frame_size)) {
                    yk_panic(space, "VM stack overflow");
                }
                if (callee->reg_count > 0) {
                    memset(&st->reg_stack[next_fp], 0, sizeof(YkVmValue) * (size_t)callee->reg_count);
                }
                if (callee->agg_frame_size > 0) {
                    memset(st->agg_stack + next_agg_base, 0, callee->agg_frame_size);
                    for (uint16_t ri = 0; ri < callee->reg_count; ++ri) {
                        const YkTypeDesc* ltd = &target_mod->types[callee->local_type_indices[ri]].desc;
                        if (is_agg_kind(ltd->kind)) {
                            st->reg_stack[next_fp + ri].u64 = (uint64_t)(next_agg_base + callee->reg_agg_offsets[ri]);
                        }
                    }
                }
                st->reg_stack[next_fp].ptr = obj;
                ef->pc = pc + 1u;
                ef = push_vm_frame(space, st, target_lm, entry->vm_func_idx, next_fp, next_agg_base, ef->callee_top, ef->next_agg_base, a, 0, 0u);
                lm = ef->loaded_mod;
                mod = ef->module;
                fn = ef->fn;
                fp = ef->fp;
                pc = 0u;
            } else {
                regs[a].ptr = yk_default_to_string(space, obj);
                ++pc;
            }
            break;
        }
        case YK_OP_ANY_HASH: {
            ef->yk_frame.line = lookup_line(fn, pc);
            void* obj = regs[b].ptr;
            if (obj == NULL) {
                regs[a].u64 = 0;
                regs[a].i32 = 0;
                ++pc;
                break;
            }
            const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
            const YkVMethodEntry* entry = (td != NULL && td->base_vtable != NULL) ? &td->base_vtable[YK_BASE_VSLOT_HASH_CODE] : NULL;
            if (entry != NULL && entry->aot_fn != NULL) {
                int32_t res_h = 0;
                entry->aot_fn(space, td->aot_inst_id, &obj, &res_h);
                regs = &st->reg_stack[fp];
                regs[a].u64 = 0;
                regs[a].i32 = res_h;
                ++pc;
            } else if (entry != NULL && entry->vm_func_idx != UINT32_MAX && td != NULL && td->vm_module != NULL) {
                YkVmLoadedModule* target_lm = (YkVmLoadedModule*)td->vm_module;
                const YkVmModule* target_mod = target_lm->module;
                const YkVmFunction* callee = &target_mod->funcs[entry->vm_func_idx];
                size_t next_fp = ef->callee_top;
                size_t next_agg_base = align_up_sz(ef->next_agg_base, callee->agg_frame_align);
                if (!ensure_reg_stack(st, next_fp + (size_t)callee->reg_count) || !ensure_agg_stack(st, next_agg_base + callee->agg_frame_size)) {
                    yk_panic(space, "VM stack overflow");
                }
                if (callee->reg_count > 0) {
                    memset(&st->reg_stack[next_fp], 0, sizeof(YkVmValue) * (size_t)callee->reg_count);
                }
                if (callee->agg_frame_size > 0) {
                    memset(st->agg_stack + next_agg_base, 0, callee->agg_frame_size);
                    for (uint16_t ri = 0; ri < callee->reg_count; ++ri) {
                        const YkTypeDesc* ltd = &target_mod->types[callee->local_type_indices[ri]].desc;
                        if (is_agg_kind(ltd->kind)) {
                            st->reg_stack[next_fp + ri].u64 = (uint64_t)(next_agg_base + callee->reg_agg_offsets[ri]);
                        }
                    }
                }
                st->reg_stack[next_fp].ptr = obj;
                ef->pc = pc + 1u;
                ef = push_vm_frame(space, st, target_lm, entry->vm_func_idx, next_fp, next_agg_base, ef->callee_top, ef->next_agg_base, a, 0, 0u);
                lm = ef->loaded_mod;
                mod = ef->module;
                fn = ef->fn;
                fp = ef->fp;
                pc = 0u;
            } else {
                regs[a].u64 = 0;
                regs[a].i32 = yk_object_identity_hash(space, obj);
                ++pc;
            }
            break;
        }
        case YK_OP_ANY_EQ: {
            ef->yk_frame.line = lookup_line(fn, pc);
            void* oa = regs[b].ptr;
            void* ob = regs[c].ptr;
            if (oa == NULL || ob == NULL) {
                regs[a].u64 = 0;
                regs[a].b = (uint8_t)(oa == ob);
                ++pc;
                break;
            }
            const YkTypeDesc* ta = ykrt_obj_type_desc((const YkObjHeader*)oa);
            const YkTypeDesc* tb = ykrt_obj_type_desc((const YkObjHeader*)ob);
            if (ta == NULL || tb == NULL || ta->type_id != tb->type_id || ta->equality_key != tb->equality_key) {
                regs[a].u64 = 0;
                regs[a].b = 0u;
                ++pc;
                break;
            }
            const YkVMethodEntry* entry = (ta->base_vtable != NULL) ? &ta->base_vtable[YK_BASE_VSLOT_EQUALS] : NULL;
            if (entry != NULL && entry->aot_fn != NULL) {
                struct {
                    void* a;
                    void* b;
                } eq_args = {oa, ob};
                uint8_t eq_res = 0u;
                entry->aot_fn(space, ta->aot_inst_id, &eq_args, &eq_res);
                regs = &st->reg_stack[fp];
                regs[a].u64 = 0;
                regs[a].b = eq_res;
                ++pc;
            } else if (entry != NULL && entry->vm_func_idx != UINT32_MAX && ta->vm_module != NULL) {
                YkVmLoadedModule* target_lm = (YkVmLoadedModule*)ta->vm_module;
                const YkVmModule* target_mod = target_lm->module;
                const YkVmFunction* callee = &target_mod->funcs[entry->vm_func_idx];
                size_t next_fp = ef->callee_top;
                size_t next_agg_base = align_up_sz(ef->next_agg_base, callee->agg_frame_align);
                if (!ensure_reg_stack(st, next_fp + (size_t)callee->reg_count) || !ensure_agg_stack(st, next_agg_base + callee->agg_frame_size)) {
                    yk_panic(space, "VM stack overflow");
                }
                if (callee->reg_count > 0) {
                    memset(&st->reg_stack[next_fp], 0, sizeof(YkVmValue) * (size_t)callee->reg_count);
                }
                if (callee->agg_frame_size > 0) {
                    memset(st->agg_stack + next_agg_base, 0, callee->agg_frame_size);
                    for (uint16_t ri = 0; ri < callee->reg_count; ++ri) {
                        const YkTypeDesc* ltd = &target_mod->types[callee->local_type_indices[ri]].desc;
                        if (is_agg_kind(ltd->kind)) {
                            st->reg_stack[next_fp + ri].u64 = (uint64_t)(next_agg_base + callee->reg_agg_offsets[ri]);
                        }
                    }
                }
                st->reg_stack[next_fp].ptr = oa;
                st->reg_stack[next_fp + 1u].ptr = ob;
                ef->pc = pc + 1u;
                ef = push_vm_frame(space, st, target_lm, entry->vm_func_idx, next_fp, next_agg_base, ef->callee_top, ef->next_agg_base, a, 0, 0u);
                lm = ef->loaded_mod;
                mod = ef->module;
                fn = ef->fn;
                fp = ef->fp;
                pc = 0u;
            } else {
                regs[a].u64 = 0;
                regs[a].b = (uint8_t)(oa == ob);
                ++pc;
            }
            break;
        }
        case YK_OP_BOUNDS_CHECK: {
            ef->yk_frame.line = lookup_line(fn, pc);
            yk_bounds_check(space, regs[a].i32, yk_insn_u32(insn));
            ++pc;
            break;
        }
        case YK_OP_ARRAY_GET: {
            uint32_t arr_ty = fn->local_type_indices[b];
            uint32_t elem_ty = mod->types[arr_ty].elem_type_idx;
            uint32_t elem_sz = mod->types[elem_ty].desc.size;
            if (elem_sz == 0) {
                elem_sz = 1u;
            }
            uint32_t idx = (uint32_t)regs[c].i32;
            const uint8_t* src = st->agg_stack + regs[b].u64 + (size_t)idx * (size_t)elem_sz;
            if (subop == YK_STY_AGG) {
                memcpy(st->agg_stack + regs[a].u64, src, elem_sz);
            } else {
                regs[a] = read_mem_val(src, subop);
            }
            ++pc;
            break;
        }
        case YK_OP_ARRAY_SET: {
            uint32_t arr_ty = fn->local_type_indices[a];
            uint32_t elem_ty = mod->types[arr_ty].elem_type_idx;
            uint32_t elem_sz = mod->types[elem_ty].desc.size;
            if (elem_sz == 0) {
                elem_sz = 1u;
            }
            uint32_t idx = (uint32_t)regs[b].i32;
            uint8_t* dst = st->agg_stack + regs[a].u64 + (size_t)idx * (size_t)elem_sz;
            write_mem_val(dst, subop, regs[c], elem_sz, st->agg_stack);
            ++pc;
            break;
        }
        case YK_OP_RAW_ARRAY_NEW: {
            ef->yk_frame.line = lookup_line(fn, pc);
            const YkTypeDesc* td = &mod->types[c].desc;
            YkRawArray* arr = yk_raw_array_new(space, td, regs[b].i32);
            regs[a].ptr = (void*)arr;
            ++pc;
            break;
        }
        case YK_OP_RAW_ARRAY_LEN: {
            const YkRawArray* arr = (const YkRawArray*)regs[b].ptr;
            regs[a].u64 = 0ULL;
            regs[a].i32 = yk_raw_array_len(arr);
            ++pc;
            break;
        }
        case YK_OP_RAW_ARRAY_GET: {
            ef->yk_frame.line = lookup_line(fn, pc);
            YkRawArray* arr = (YkRawArray*)regs[b].ptr;
            if (arr == NULL) {
                yk_panic(space, "null raw array dereference");
            }
            int32_t idx = regs[c].i32;
            if (idx < 0 || (uint32_t)idx >= arr->length) {
                yk_panic(space, "RawArray index out of bounds");
            }
            const YkTypeDesc* td = ykrt_obj_type_desc(&arr->header);
            uint32_t stride = td->elem_stride;
            const uint8_t* src = (const uint8_t*)arr + arr->data_offset + ((size_t)(uint32_t)idx * (size_t)stride);
            if (subop == YK_STY_UNIT) {
                regs[a].u64 = 0ULL;
            } else if (subop == YK_STY_AGG) {
                if (stride > 0u) {
                    memcpy(st->agg_stack + regs[a].u64, src, stride);
                }
            } else {
                regs[a] = read_mem_val(src, subop);
            }
            ++pc;
            break;
        }
        case YK_OP_RAW_ARRAY_SET: {
            ef->yk_frame.line = lookup_line(fn, pc);
            YkRawArray* arr = (YkRawArray*)regs[a].ptr;
            if (arr == NULL) {
                yk_panic(space, "null raw array dereference");
            }
            int32_t idx = regs[b].i32;
            if (idx < 0 || (uint32_t)idx >= arr->length) {
                yk_panic(space, "RawArray index out of bounds");
            }
            const YkTypeDesc* td = ykrt_obj_type_desc(&arr->header);
            uint32_t stride = td->elem_stride;
            uint8_t* dst = (uint8_t*)arr + arr->data_offset + ((size_t)(uint32_t)idx * (size_t)stride);
            if (subop != YK_STY_UNIT && stride > 0u) {
                write_mem_val(dst, subop, regs[c], stride, st->agg_stack);
            }
            ++pc;
            break;
        }
        case YK_OP_RAW_ARRAY_COPY: {
            ef->yk_frame.line = lookup_line(fn, pc);
            YkRawArray* dst = (YkRawArray*)regs[a].ptr;
            int32_t dst_off = regs[a + 1u].i32;
            const YkRawArray* src = (const YkRawArray*)regs[a + 2u].ptr;
            int32_t src_off = regs[a + 3u].i32;
            int32_t count = regs[a + 4u].i32;
            yk_raw_array_copy(space, dst, dst_off, src, src_off, count);
            ++pc;
            break;
        }
        case YK_OP_RAW_ARRAY_CLEAR: {
            ef->yk_frame.line = lookup_line(fn, pc);
            YkRawArray* arr = (YkRawArray*)regs[a].ptr;
            int32_t off = regs[b].i32;
            int32_t count = regs[c].i32;
            yk_raw_array_clear(space, arr, off, count);
            ++pc;
            break;
        }
        case YK_OP_HEAP_OFF_FIELD: {
            uint32_t imm = yk_insn_u32(insn);
            uint32_t sty = imm >> 16u;
            uint32_t fidx = imm & 0xFFFFu;
            uint32_t foff = mod->types[sty].fields[fidx].offset;
            if (subop == 1u) {
                regs[a].u64 = (uint64_t)foff;
            } else {
                regs[a].u64 += (uint64_t)foff;
            }
            ++pc;
            break;
        }
        case YK_OP_HEAP_OFF_INDEX: {
            ef->yk_frame.line = lookup_line(fn, pc);
            const YkVmTypeEntry* ate = &mod->types[c];
            int32_t idx = regs[b].i32;
            if (idx < 0 || (uint32_t)idx >= ate->array_len) {
                yk_panic(space, "array index out of bounds");
            }
            uint32_t elem_sz = ate->desc.elem_stride;
            if (elem_sz == 0u) {
                elem_sz = mod->types[ate->elem_type_idx].desc.size;
                if (elem_sz == 0u) {
                    elem_sz = 1u;
                }
            }
            regs[a].u64 += (uint64_t)(uint32_t)idx * (uint64_t)elem_sz;
            ++pc;
            break;
        }
        case YK_OP_HEAP_OFF_RAW_ELEM: {
            ef->yk_frame.line = lookup_line(fn, pc);
            const YkRawArray* arr = (const YkRawArray*)regs[b].ptr;
            if (arr == NULL) {
                yk_panic(space, "null raw array dereference");
            }
            int32_t idx = regs[c].i32;
            if (idx < 0 || (uint32_t)idx >= arr->length) {
                yk_panic(space, "RawArray index out of bounds");
            }
            const YkTypeDesc* td = ykrt_obj_type_desc(&arr->header);
            regs[a].u64 = (uint64_t)arr->data_offset + ((uint64_t)(uint32_t)idx * (uint64_t)td->elem_stride);
            ++pc;
            break;
        }
        case YK_OP_HEAP_OFF_GET: {
            ef->yk_frame.line = lookup_line(fn, pc);
            const uint8_t* base = (const uint8_t*)regs[b].ptr;
            if (base == NULL) {
                yk_panic(space, "null object dereference");
            }
            const uint8_t* src = base + regs[c].u64;
            if (subop == YK_STY_UNIT) {
                regs[a].u64 = 0ULL;
            } else if (subop == YK_STY_AGG) {
                uint32_t lsz = mod->types[fn->local_type_indices[a]].desc.size;
                if (lsz > 0u) {
                    memcpy(st->agg_stack + regs[a].u64, src, lsz);
                }
            } else {
                regs[a] = read_mem_val(src, subop);
            }
            ++pc;
            break;
        }
        case YK_OP_HEAP_OFF_SET: {
            ef->yk_frame.line = lookup_line(fn, pc);
            uint8_t* base = (uint8_t*)regs[a].ptr;
            if (base == NULL) {
                yk_panic(space, "null object dereference");
            }
            if (subop != YK_STY_UNIT) {
                uint8_t* dst = base + regs[b].u64;
                uint32_t vsz = (subop == YK_STY_AGG) ? mod->types[fn->local_type_indices[c]].desc.size : 0u;
                write_mem_val(dst, subop, regs[c], vsz, st->agg_stack);
            }
            ++pc;
            break;
        }
        case YK_OP_HEAP_OFF_ZERO: {
            ef->yk_frame.line = lookup_line(fn, pc);
            uint8_t* base = (uint8_t*)regs[a].ptr;
            if (base == NULL) {
                yk_panic(space, "null object dereference");
            }
            uint32_t zsz = mod->types[c].desc.size;
            if (subop != YK_STY_UNIT && zsz > 0u) {
                memset(base + regs[b].u64, 0, zsz);
            }
            ++pc;
            break;
        }
        case YK_OP_RANGE_MAKE: {
            uint32_t rty = fn->local_type_indices[a];
            YkVmRangeOffs ro = get_range_offs(mod, rty);
            uint8_t* rptr = st->agg_stack + regs[a].u64;
            uint8_t is_down = (subop == 2u) ? 1u : 0u;
            uint8_t is_empty = 0u;
            YkVmValue start_v = regs[b];
            YkVmValue end_v = regs[c];

            if (ro.is_signed) {
                int64_t sv = read_signed_elem(start_v, ro.elem_sub);
                int64_t ev = read_signed_elem(end_v, ro.elem_sub);
                if (subop == 0u) {
                    is_empty = (sv > ev) ? 1u : 0u;
                } else if (subop == 1u) {
                    if (sv >= ev) {
                        is_empty = 1u;
                        end_v = start_v;
                    } else {
                        end_v = pack_elem_i64(ev - 1, ro.elem_sub);
                    }
                } else {
                    is_empty = (sv < ev) ? 1u : 0u;
                }
            } else {
                uint64_t sv = read_unsigned_elem(start_v, ro.elem_sub);
                uint64_t ev = read_unsigned_elem(end_v, ro.elem_sub);
                if (subop == 0u) {
                    is_empty = (sv > ev) ? 1u : 0u;
                } else if (subop == 1u) {
                    if (sv >= ev) {
                        is_empty = 1u;
                        end_v = start_v;
                    } else {
                        end_v = pack_elem_u64(ev - 1ULL, ro.elem_sub);
                    }
                } else {
                    is_empty = (sv < ev) ? 1u : 0u;
                }
            }

            write_mem_val(rptr + ro.off_start, ro.elem_sub, start_v, 0u, NULL);
            write_mem_val(rptr + ro.off_end, ro.elem_sub, end_v, 0u, NULL);
            uint64_t step_one = 1ULL;
            memcpy(rptr + ro.off_step, &step_one, 8u);
            *(rptr + ro.off_down) = is_down;
            *(rptr + ro.off_empty) = is_empty;
            ++pc;
            break;
        }
        case YK_OP_RANGE_STEP: {
            ef->yk_frame.line = lookup_line(fn, pc);
            uint32_t rty = fn->local_type_indices[a];
            YkVmRangeOffs ro = get_range_offs(mod, rty);
            uint32_t rsz = mod->types[rty].desc.size;
            uint8_t* dst = st->agg_stack + regs[a].u64;
            const uint8_t* src = st->agg_stack + regs[b].u64;
            if (dst != src) {
                memcpy(dst, src, rsz);
            }
            int64_t step_sv = (subop == YK_STY_I64) ? regs[c].i64 : (int64_t)regs[c].i32;
            if (step_sv <= 0) {
                yk_panic(space, "range step must be positive");
            }
            uint64_t step_u = (uint64_t)step_sv;
            memcpy(dst + ro.off_step, &step_u, 8u);
            uint8_t is_empty = *(dst + ro.off_empty);
            uint8_t is_down = *(dst + ro.off_down);
            if (!is_empty) {
                YkVmValue s_v = read_mem_val(dst + ro.off_start, ro.elem_sub);
                YkVmValue e_v = read_mem_val(dst + ro.off_end, ro.elem_sub);
                if (ro.is_signed) {
                    uint64_t ss = (uint64_t)read_signed_elem(s_v, ro.elem_sub);
                    uint64_t ee = (uint64_t)read_signed_elem(e_v, ro.elem_sub);
                    uint64_t diff = is_down ? (ss - ee) : (ee - ss);
                    uint64_t adj = (diff / step_u) * step_u;
                    int64_t new_end = is_down ? (int64_t)(ss - adj) : (int64_t)(ss + adj);
                    e_v = pack_elem_i64(new_end, ro.elem_sub);
                } else {
                    uint64_t ss = read_unsigned_elem(s_v, ro.elem_sub);
                    uint64_t ee = read_unsigned_elem(e_v, ro.elem_sub);
                    uint64_t diff = is_down ? (ss - ee) : (ee - ss);
                    uint64_t adj = (diff / step_u) * step_u;
                    uint64_t new_end = is_down ? (ss - adj) : (ss + adj);
                    e_v = pack_elem_u64(new_end, ro.elem_sub);
                }
                write_mem_val(dst + ro.off_end, ro.elem_sub, e_v, 0u, NULL);
            }
            ++pc;
            break;
        }
        case YK_OP_RANGE_CONTAINS: {
            uint32_t rty = fn->local_type_indices[c];
            YkVmRangeOffs ro = get_range_offs(mod, rty);
            const uint8_t* rptr = st->agg_stack + regs[c].u64;
            uint8_t is_empty = *(rptr + ro.off_empty);
            uint8_t is_down = *(rptr + ro.off_down);
            uint64_t step_u = 1ULL;
            memcpy(&step_u, rptr + ro.off_step, 8u);
            uint8_t res = 0;
            if (!is_empty) {
                YkVmValue s_v = read_mem_val(rptr + ro.off_start, ro.elem_sub);
                YkVmValue e_v = read_mem_val(rptr + ro.off_end, ro.elem_sub);
                if (ro.is_signed) {
                    int64_t xv = read_signed_elem(regs[b], ro.elem_sub);
                    int64_t sv = read_signed_elem(s_v, ro.elem_sub);
                    int64_t ev = read_signed_elem(e_v, ro.elem_sub);
                    if (!is_down) {
                        if (xv >= sv && xv <= ev && (((uint64_t)xv - (uint64_t)sv) % step_u == 0ULL)) {
                            res = 1u;
                        }
                    } else {
                        if (xv <= sv && xv >= ev && (((uint64_t)sv - (uint64_t)xv) % step_u == 0ULL)) {
                            res = 1u;
                        }
                    }
                } else {
                    uint64_t xv = read_unsigned_elem(regs[b], ro.elem_sub);
                    uint64_t sv = read_unsigned_elem(s_v, ro.elem_sub);
                    uint64_t ev = read_unsigned_elem(e_v, ro.elem_sub);
                    if (!is_down) {
                        if (xv >= sv && xv <= ev && ((xv - sv) % step_u == 0ULL)) {
                            res = 1u;
                        }
                    } else {
                        if (xv <= sv && xv >= ev && ((sv - xv) % step_u == 0ULL)) {
                            res = 1u;
                        }
                    }
                }
            }
            regs[a].u64 = 0;
            regs[a].b = res;
            ++pc;
            break;
        }
        case YK_OP_RANGE_FIELD: {
            uint32_t rty = fn->local_type_indices[b];
            YkVmRangeOffs ro = get_range_offs(mod, rty);
            const uint8_t* rptr = st->agg_stack + regs[b].u64;
            if (subop == 0u) {
                regs[a] = read_mem_val(rptr + ro.off_start, ro.elem_sub);
            } else if (subop == 1u) {
                regs[a] = read_mem_val(rptr + ro.off_end, ro.elem_sub);
            } else if (subop == 2u) {
                memcpy(&regs[a].u64, rptr + ro.off_step, 8u);
            } else if (subop == 3u) {
                regs[a].u64 = 0;
                regs[a].b = *(rptr + ro.off_down);
            } else {
                regs[a].u64 = 0;
                regs[a].b = *(rptr + ro.off_empty);
            }
            ++pc;
            break;
        }
        case YK_OP_JMP:
            pc = yk_insn_u32(insn);
            break;
        case YK_OP_BR_FALSE:
            if (regs[a].b == 0) {
                pc = yk_insn_u32(insn);
            } else {
                ++pc;
            }
            break;
        case YK_OP_CALL: {
            ef->yk_frame.line = lookup_line(fn, pc);
            YkVmLoadedModule* target_lm = lm;
            uint32_t callee_idx = (uint32_t)c;
            if (lm->forwarded != 0u) {
                vm_resolve_forwarded_func(lm, callee_idx, &target_lm, &callee_idx);
            }
            if (target_lm->module->funcs[callee_idx].recv_routed != 0u) {
                uint32_t aot_inst = 0u;
                const YkMemberEntry* ae = vm_route_member(space, &target_lm, &callee_idx, st->reg_stack[fp + b].ptr, &aot_inst);
                if (ae != NULL) {
                    vm_invoke_aot_member(space, st, target_lm->module, &target_lm->module->funcs[callee_idx], ae, aot_inst, fp, a, b);
                    regs = &st->reg_stack[fp];
                    ++pc;
                    break;
                }
            }
            const YkVmModule* target_mod = target_lm->module;
            const YkVmFunction* callee = &target_mod->funcs[callee_idx];
            if (callee->is_native) {
                _Alignas(16) uint8_t args_stack[256];
                size_t args_size = 0u;
                YkVmAlignedBuf args_buf = vm_prepare_c_args_buf(space, st, target_mod, callee->local_type_indices, callee->param_count, fp + b, args_stack, sizeof(args_stack), &args_size);
                const YkTypeDesc* rtd = &target_mod->types[callee->ret_type_idx].desc;
                _Alignas(16) uint8_t ret_stack[256];
                YkVmAlignedBuf ret_buf = vm_prepare_c_ret_buf(space, rtd, ret_stack, sizeof(ret_stack), &args_buf);

                ykrt_call_bound_native(space, &target_lm->natives[callee->native_index], args_size > 0u ? args_buf.ptr : NULL, ret_buf.ptr);
                regs = &st->reg_stack[fp];

                vm_free_aligned_buf(&args_buf);
                if (callee->native_index < target_mod->native_count && target_mod->natives != NULL) {
                    const YkNativeReqDesc* req = &target_mod->natives[callee->native_index];
                    if (req->ret_type_sig != NULL) {
                        char err_buf[512];
                        if (ykrt_check_native_return(space, target_mod->name, req->name, req->ret_type_sig, strlen(req->ret_type_sig), ret_buf.ptr, err_buf, sizeof(err_buf)) != YK_OK) {
                            vm_free_aligned_buf(&ret_buf);
                            yk_panic(space, err_buf);
                        }
                    }
                }
                vm_store_c_ret_buf(st, fp, a, rtd, &ret_buf);
                ++pc;
                break;
            }
            if (callee->is_external) {
                vm_call_external(space, st, target_lm, target_mod, callee, fp, a, b);
                ++pc;
                break;
            }

            size_t next_fp = ef->callee_top;
            size_t next_agg_base = align_up_sz(ef->next_agg_base, callee->agg_frame_align);
            size_t need_regs = next_fp + (size_t)callee->reg_count;
            size_t need_agg = next_agg_base + callee->agg_frame_size;

            if (!ensure_reg_stack(st, need_regs) || !ensure_agg_stack(st, need_agg)) {
                yk_panic(space, "VM stack overflow");
            }
            if (callee->reg_count > 0) {
                memset(&st->reg_stack[next_fp], 0, sizeof(YkVmValue) * (size_t)callee->reg_count);
            }
            if (callee->agg_frame_size > 0) {
                memset(st->agg_stack + next_agg_base, 0, callee->agg_frame_size);
                for (uint16_t ri = 0; ri < callee->reg_count; ++ri) {
                    const YkTypeDesc* td = &target_mod->types[callee->local_type_indices[ri]].desc;
                    if (is_agg_kind(td->kind) && !(ri == 0 && callee->first_param_mut_ref)) {
                        st->reg_stack[next_fp + ri].u64 = (uint64_t)(next_agg_base + callee->reg_agg_offsets[ri]);
                    }
                }
            }

            for (uint16_t pi = 0; pi < callee->param_count; ++pi) {
                uint32_t pty = callee->local_type_indices[pi];
                const YkTypeDesc* ptd = &target_mod->types[pty].desc;
                if (pi == 0 && callee->first_param_mut_ref) {
                    st->reg_stack[next_fp + 0].u64 = st->reg_stack[fp + b + 0].u64;
                } else if (is_agg_kind(ptd->kind)) {
                    if (ptd->size > 0) {
                        memcpy(st->agg_stack + st->reg_stack[next_fp + pi].u64, st->agg_stack + st->reg_stack[fp + b + pi].u64, ptd->size);
                    }
                } else {
                    st->reg_stack[next_fp + pi] = st->reg_stack[fp + b + pi];
                }
            }

            const YkTypeDesc* rtd = &target_mod->types[callee->ret_type_idx].desc;
            int callee_ret_agg = is_agg_kind(rtd->kind);
            size_t callee_ret_off = callee_ret_agg ? (size_t)st->reg_stack[fp + a].u64 : 0u;

            ef->pc = pc + 1u;
            ef = push_vm_frame(space, st, target_lm, callee_idx, next_fp, next_agg_base, ef->callee_top, ef->next_agg_base, a, callee_ret_agg, callee_ret_off);
            lm = ef->loaded_mod;
            mod = ef->module;
            fn = ef->fn;
            fp = ef->fp;
            pc = 0u;
            break;
        }
        case YK_OP_VCALL: {
            ef->yk_frame.line = lookup_line(fn, pc);
            uint8_t argc = subop;
            void* recv = st->reg_stack[fp + b].ptr;
            uint64_t iface_id = st->reg_stack[fp + b + argc].u64;
            uint32_t slot_idx = st->reg_stack[fp + b + argc + 1u].u32;
            const YkTypeDesc* td = (recv != NULL) ? ykrt_obj_type_desc((const YkObjHeader*)recv) : NULL;
            const YkVMethodEntry* entry = yk_itable_lookup((const YkObjHeader*)recv, iface_id, slot_idx);
            if (entry == NULL) {
                yk_panic(space, "missing virtual dispatch target");
            }
            if (entry->aot_fn != NULL) {
                const YkVmCallSig* sig = &mod->call_sigs[c];
                _Alignas(16) uint8_t args_stack[256];
                size_t args_size = 0u;
                YkVmAlignedBuf args_buf = vm_prepare_c_args_buf(space, st, mod, sig->param_type_indices, sig->param_count, fp + b, args_stack, sizeof(args_stack), &args_size);
                const YkTypeDesc* rtd = &mod->types[sig->ret_type_idx].desc;
                _Alignas(16) uint8_t ret_stack[256];
                YkVmAlignedBuf ret_buf = vm_prepare_c_ret_buf(space, rtd, ret_stack, sizeof(ret_stack), &args_buf);
                entry->aot_fn(space, ykrt_obj_type_desc((const YkObjHeader*)recv)->aot_inst_id, args_size > 0u ? args_buf.ptr : NULL, ret_buf.ptr);
                regs = &st->reg_stack[fp];
                vm_free_aligned_buf(&args_buf);
                vm_store_c_ret_buf(st, fp, a, rtd, &ret_buf);
                ++pc;
                break;
            }
            if (entry->vm_func_idx == UINT32_MAX || td == NULL || td->vm_module == NULL) {
                yk_panic(space, "missing virtual dispatch target");
            }
            YkVmLoadedModule* target_lm = (YkVmLoadedModule*)td->vm_module;
            const YkVmModule* target_mod = target_lm->module;
            if (entry->vm_func_idx >= target_mod->func_count) {
                yk_panic(space, "missing virtual dispatch target");
            }
            const YkVmFunction* callee = &target_mod->funcs[entry->vm_func_idx];
            size_t next_fp = ef->callee_top;
            size_t next_agg_base = align_up_sz(ef->next_agg_base, callee->agg_frame_align);
            size_t need_regs = next_fp + (size_t)callee->reg_count;
            size_t need_agg = next_agg_base + callee->agg_frame_size;
            if (!ensure_reg_stack(st, need_regs) || !ensure_agg_stack(st, need_agg)) {
                yk_panic(space, "VM stack overflow");
            }
            if (callee->reg_count > 0) {
                memset(&st->reg_stack[next_fp], 0, sizeof(YkVmValue) * (size_t)callee->reg_count);
            }
            if (callee->agg_frame_size > 0) {
                memset(st->agg_stack + next_agg_base, 0, callee->agg_frame_size);
                for (uint16_t ri = 0; ri < callee->reg_count; ++ri) {
                    const YkTypeDesc* ltd = &target_mod->types[callee->local_type_indices[ri]].desc;
                    if (is_agg_kind(ltd->kind)) {
                        st->reg_stack[next_fp + ri].u64 = (uint64_t)(next_agg_base + callee->reg_agg_offsets[ri]);
                    }
                }
            }
            for (uint16_t pi = 0; pi < argc && pi < callee->param_count; ++pi) {
                const YkTypeDesc* ptd = &target_mod->types[callee->local_type_indices[pi]].desc;
                if (is_agg_kind(ptd->kind)) {
                    if (ptd->size > 0) {
                        memcpy(st->agg_stack + st->reg_stack[next_fp + pi].u64, st->agg_stack + st->reg_stack[fp + b + pi].u64, ptd->size);
                    }
                } else {
                    st->reg_stack[next_fp + pi] = st->reg_stack[fp + b + pi];
                }
            }
            const YkTypeDesc* rtd = &target_mod->types[callee->ret_type_idx].desc;
            int callee_ret_agg = is_agg_kind(rtd->kind);
            size_t callee_ret_off = callee_ret_agg ? (size_t)st->reg_stack[fp + a].u64 : 0u;
            ef->pc = pc + 1u;
            ef = push_vm_frame(space, st, target_lm, entry->vm_func_idx, next_fp, next_agg_base, ef->callee_top, ef->next_agg_base, a, callee_ret_agg, callee_ret_off);
            lm = ef->loaded_mod;
            mod = ef->module;
            fn = ef->fn;
            fp = ef->fp;
            pc = 0u;
            break;
        }
        case YK_OP_RET: {
            YkVmValue ret_val = {0};
            if (ef->has_ret_agg) {
                uint32_t rsz = mod->types[fn->ret_type_idx].desc.size;
                if (rsz > 0) {
                    memcpy(st->agg_stack + ef->ret_agg_off, st->agg_stack + regs[a].u64, rsz);
                }
            } else {
                ret_val = regs[a];
            }
            if (ef->init_singleton_slot != NULL) {
                ykrt_singleton_finish_init(space, ef->init_singleton_slot, ret_val.ptr);
            }
            YkVmExecFrame* prev = ef->prev;
            st->reg_top = ef->saved_reg_top;
            st->agg_top = ef->saved_agg_top;
            st->exec_frame_top = prev;
            --st->frame_depth;
            yk_frame_pop(space, &ef->yk_frame);
            if (prev == stop_frame) {
                return ret_val;
            }
            if (!ef->has_ret_agg) {
                st->reg_stack[prev->fp + ef->ret_reg] = ret_val;
            }
            ef = prev;
            lm = ef->loaded_mod;
            mod = ef->module;
            fn = ef->fn;
            fp = ef->fp;
            pc = ef->pc;
            break;
        }
        case YK_OP_RET_VOID: {
            YkVmValue ret_val = {0};
            if (ef->init_singleton_slot != NULL) {
                ykrt_singleton_finish_init(space, ef->init_singleton_slot, NULL);
            }
            YkVmExecFrame* prev = ef->prev;
            st->reg_top = ef->saved_reg_top;
            st->agg_top = ef->saved_agg_top;
            st->exec_frame_top = prev;
            --st->frame_depth;
            yk_frame_pop(space, &ef->yk_frame);
            if (prev == stop_frame) {
                return ret_val;
            }
            if (!ef->has_ret_agg) {
                st->reg_stack[prev->fp + ef->ret_reg] = ret_val;
            }
            ef = prev;
            lm = ef->loaded_mod;
            mod = ef->module;
            fn = ef->fn;
            fp = ef->fp;
            pc = ef->pc;
            break;
        }
        case YK_OP_PANIC_STR:
            ef->yk_frame.line = lookup_line(fn, pc);
            yk_panic_str(space, (const YkString*)regs[a].ptr);
        case YK_OP_IS_INSTANCE: {
            void* obj = regs[b].ptr;
            uint64_t target_tid = mod->types[c].desc.type_id;
            uint8_t ok = (obj == NULL) ? (uint8_t)(subop != 0u) : (uint8_t)(yk_is_instance(obj, target_tid) != 0);
            regs[a].u64 = 0;
            regs[a].b = ok;
            ++pc;
            break;
        }
        case YK_OP_CAST_REF: {
            ef->yk_frame.line = lookup_line(fn, pc);
            void* obj = regs[b].ptr;
            const YkTypeDesc* ttd = &mod->types[c].desc;
            if (subop == 0u) {
                regs[a].ptr = yk_check_cast(space, obj, ttd->type_id, ttd->name);
            } else if (subop == 1u) {
                regs[a].ptr = yk_check_cast_nullable(space, obj, ttd->type_id, ttd->name);
            } else {
                regs[a].ptr = (obj != NULL && yk_is_instance(obj, ttd->type_id)) ? obj : NULL;
            }
            ++pc;
            break;
        }
        case YK_OP_MAKE_WITNESS: {
            YkTypeWitness w = yk_make_type_witness(mod->types[b].desc.type_id, mod->consts[c].str_val, (uint8_t)(subop != 0u ? 1u : 0u));
            memcpy(st->agg_stack + regs[a].u64, &w, sizeof(w));
            ++pc;
            break;
        }
        case YK_OP_DERIVE_WITNESS_NULLABLE: {
            YkTypeWitness w;
            memcpy(&w, st->agg_stack + regs[b].u64, sizeof(w));
            w = yk_derive_nullable_witness(w);
            memcpy(st->agg_stack + regs[a].u64, &w, sizeof(w));
            ++pc;
            break;
        }
        case YK_OP_IS_INSTANCE_WITNESS: {
            void* obj = regs[b].ptr;
            YkTypeWitness w;
            memcpy(&w, st->agg_stack + regs[c].u64, sizeof(w));
            regs[a].u64 = 0;
            regs[a].b = (uint8_t)(yk_is_instance_witness(obj, w, (uint8_t)(subop != 0u ? 1u : 0u)) != 0);
            ++pc;
            break;
        }
        case YK_OP_CAST_REF_WITNESS: {
            ef->yk_frame.line = lookup_line(fn, pc);
            void* obj = regs[b].ptr;
            YkTypeWitness w;
            memcpy(&w, st->agg_stack + regs[c].u64, sizeof(w));
            if (subop == 2u) {
                regs[a].ptr = yk_try_cast_witness(obj, w);
            } else {
                regs[a].ptr = yk_check_cast_witness(space, obj, w, (uint8_t)(subop == 1u ? 1u : 0u));
            }
            ++pc;
            break;
        }
        case YK_OP_NULLABLE_GET_HAS: {
            uint32_t nty = fn->local_type_indices[b];
            const YkTypeDesc* ntd = &mod->types[nty].desc;
            uint8_t has = *(st->agg_stack + regs[b].u64 + ntd->nullable_has_offset);
            regs[a].u64 = 0;
            regs[a].b = (uint8_t)(has != 0u);
            ++pc;
            break;
        }
        case YK_OP_NULLABLE_GET_VAL: {
            const uint8_t* src = st->agg_stack + regs[b].u64;
            if (subop == YK_STY_AGG) {
                uint32_t vty = fn->local_type_indices[a];
                uint32_t vsz = mod->types[vty].desc.size;
                if (vsz > 0u) {
                    memcpy(st->agg_stack + regs[a].u64, src, vsz);
                }
            } else if (subop != YK_STY_UNIT) {
                regs[a] = read_mem_val(src, subop);
            }
            ++pc;
            break;
        }
        case YK_OP_NULLABLE_SET_VAL: {
            uint32_t nty = fn->local_type_indices[a];
            const YkTypeDesc* ntd = &mod->types[nty].desc;
            uint8_t* dst = st->agg_stack + regs[a].u64;
            if (ntd->size > 0u) {
                memset(dst, 0, ntd->size);
            }
            if (subop == YK_STY_AGG) {
                uint32_t vty = fn->local_type_indices[b];
                uint32_t vsz = mod->types[vty].desc.size;
                write_mem_val(dst, subop, regs[b], vsz, st->agg_stack);
            } else if (subop != YK_STY_UNIT) {
                write_mem_val(dst, subop, regs[b], 0u, NULL);
            }
            dst[ntd->nullable_has_offset] = 1u;
            ++pc;
            break;
        }
        case YK_OP_NULLABLE_SET_NULL: {
            uint32_t nty = fn->local_type_indices[a];
            uint32_t nsz = mod->types[nty].desc.size;
            if (nsz > 0u) {
                memset(st->agg_stack + regs[a].u64, 0, nsz);
            }
            ++pc;
            break;
        }
        case YK_OP_ENUM_GET_TAG: {
            uint32_t tag = 0u;
            memcpy(&tag, st->agg_stack + regs[b].u64, sizeof(uint32_t));
            regs[a].u64 = 0;
            regs[a].u32 = tag;
            ++pc;
            break;
        }
        case YK_OP_ENUM_SET_TAG: {
            uint32_t ety = fn->local_type_indices[a];
            uint32_t esz = mod->types[ety].desc.size;
            uint8_t* dst = st->agg_stack + regs[a].u64;
            if (subop != 0u && esz > 0u) {
                memset(dst, 0, esz);
            }
            uint32_t tag = yk_insn_u32(insn);
            memcpy(dst, &tag, sizeof(uint32_t));
            ++pc;
            break;
        }
        case YK_OP_PANIC_NULL_ASSERT:
            ef->yk_frame.line = lookup_line(fn, pc);
            yk_panic_null_assertion(space);
        case YK_OP_PANIC_CAST_NULL:
            ef->yk_frame.line = lookup_line(fn, pc);
            yk_panic_cast(space, "null", mod->consts[yk_insn_u32(insn)].str_val);
        case YK_OP_PANIC_LATEINIT:
            ef->yk_frame.line = lookup_line(fn, pc);
            yk_panic_lateinit(space, mod->consts[yk_insn_u32(insn)].str_val);
        case YK_OP_CLOSURE_NEW: {
            ef->yk_frame.line = lookup_line(fn, pc);
            void* env = (subop != 0u) ? regs[b].ptr : NULL;
            void* vm_ctx = (void*)&lm->closure_targets[c];
            const YkVmFunction* target_fn = &mod->funcs[c];
            uint32_t clo_param_count = (target_fn->param_count > lm->closure_targets[c].prepend_env) ? (uint32_t)(target_fn->param_count - lm->closure_targets[c].prepend_env) : 0u;
            regs[a].ptr = ykrt_vm_closure_new(space, env, vm_ctx, clo_param_count, target_fn->closure_type_sig);
            regs = &st->reg_stack[fp];
            ++pc;
            break;
        }
        case YK_OP_CALLBACK_ALLOC: {
            ef->yk_frame.line = lookup_line(fn, pc);
            YkClosure* clo = (YkClosure*)regs[b].ptr;
            void* handle = yk_callback_alloc(space, clo, &mod->callback_sigs[c], (uint8_t)(subop != 0u ? 1u : 0u));
            regs = &st->reg_stack[fp];
            regs[a].ptr = handle;
            ++pc;
            break;
        }
        case YK_OP_CALL_CLOSURE: {
            ef->yk_frame.line = lookup_line(fn, pc);
            uint8_t user_argc = subop;
            YkClosure* clo = (YkClosure*)st->reg_stack[fp + b].ptr;
            if (clo == NULL || clo->entry == NULL) {
                yk_panic(space, "null closure invocation");
            }
            if (clo->origin == YK_CLOSURE_ORIGIN_VM && clo->vm_ctx != NULL) {
                const YkVmTrampolineTarget* target = (const YkVmTrampolineTarget*)clo->vm_ctx;
                YkVmLoadedModule* target_lm = target->lm;
                const YkVmModule* target_mod = target_lm->module;
                const YkVmFunction* callee = &target_mod->funcs[target->func_idx];
                size_t next_fp = ef->callee_top;
                size_t next_agg_base = align_up_sz(ef->next_agg_base, callee->agg_frame_align);
                size_t need_regs = next_fp + (size_t)callee->reg_count;
                size_t need_agg = next_agg_base + callee->agg_frame_size;
                if (!ensure_reg_stack(st, need_regs) || !ensure_agg_stack(st, need_agg)) {
                    yk_panic(space, "VM stack overflow");
                }
                if (callee->reg_count > 0) {
                    memset(&st->reg_stack[next_fp], 0, sizeof(YkVmValue) * (size_t)callee->reg_count);
                }
                if (callee->agg_frame_size > 0) {
                    memset(st->agg_stack + next_agg_base, 0, callee->agg_frame_size);
                    for (uint16_t ri = 0; ri < callee->reg_count; ++ri) {
                        const YkTypeDesc* ltd = &target_mod->types[callee->local_type_indices[ri]].desc;
                        if (is_agg_kind(ltd->kind)) {
                            st->reg_stack[next_fp + ri].u64 = (uint64_t)(next_agg_base + callee->reg_agg_offsets[ri]);
                        }
                    }
                }
                uint16_t start_pi = 0u;
                if (target->prepend_env != 0u && callee->param_count > 0u) {
                    st->reg_stack[next_fp].ptr = clo->env;
                    start_pi = 1u;
                }
                for (uint16_t pi = 0u; pi < user_argc && (uint16_t)(start_pi + pi) < callee->param_count; ++pi) {
                    const YkTypeDesc* ptd = &target_mod->types[callee->local_type_indices[start_pi + pi]].desc;
                    if (is_agg_kind(ptd->kind)) {
                        if (ptd->size > 0) {
                            memcpy(st->agg_stack + st->reg_stack[next_fp + start_pi + pi].u64, st->agg_stack + st->reg_stack[fp + b + 1u + pi].u64, ptd->size);
                        }
                    } else {
                        st->reg_stack[next_fp + start_pi + pi] = st->reg_stack[fp + b + 1u + pi];
                    }
                }
                const YkTypeDesc* rtd = &target_mod->types[callee->ret_type_idx].desc;
                int callee_ret_agg = is_agg_kind(rtd->kind);
                size_t callee_ret_off = callee_ret_agg ? (size_t)st->reg_stack[fp + a].u64 : 0u;
                ef->pc = pc + 1u;
                ef = push_vm_frame(space, st, target_lm, target->func_idx, next_fp, next_agg_base, ef->callee_top, ef->next_agg_base, a, callee_ret_agg, callee_ret_off);
                lm = ef->loaded_mod;
                mod = ef->module;
                fn = ef->fn;
                fp = ef->fp;
                regs = &st->reg_stack[fp];
                pc = 0u;
            } else {
                const YkVmCallSig* sig = &mod->call_sigs[c];
                _Alignas(16) uint8_t args_stack[256];
                size_t args_size = 0u;
                YkVmAlignedBuf args_buf = vm_prepare_c_args_buf(space, st, mod, sig->param_type_indices, sig->param_count, fp + b + 1u, args_stack, sizeof(args_stack), &args_size);
                const YkTypeDesc* rtd = &mod->types[sig->ret_type_idx].desc;
                _Alignas(16) uint8_t ret_stack[256];
                YkVmAlignedBuf ret_buf = vm_prepare_c_ret_buf(space, rtd, ret_stack, sizeof(ret_stack), &args_buf);
                yk_closure_invoke(space, clo, args_size > 0u ? args_buf.ptr : NULL, ret_buf.ptr);
                regs = &st->reg_stack[fp];
                vm_free_aligned_buf(&args_buf);
                vm_store_c_ret_buf(st, fp, a, rtd, &ret_buf);
                ++pc;
            }
            break;
        }
        case YK_OP_CALL_IMPORT: {
            ef->yk_frame.line = lookup_line(fn, pc);
            const YkVmImportFunc* imp = &mod->import_funcs[c];
            const YkVmBoundImport* bound = &lm->imports[c];
            const YkVmCallSig* sig = &mod->call_sigs[imp->call_sig_idx];
            uint16_t argc = sig->param_count;
            if (!bound->is_aot) {
                YkVmLoadedModule* target_lm = bound->vm_mod;
                uint32_t target_idx = bound->vm_func_idx;
                if (target_lm->module->funcs[target_idx].recv_routed != 0u) {
                    uint32_t aot_inst = 0u;
                    const YkMemberEntry* ae = vm_route_member(space, &target_lm, &target_idx, st->reg_stack[fp + b].ptr, &aot_inst);
                    if (ae != NULL) {
                        vm_invoke_aot_member(space, st, target_lm->module, &target_lm->module->funcs[target_idx], ae, aot_inst, fp, a, b);
                        regs = &st->reg_stack[fp];
                        ++pc;
                        break;
                    }
                }
                const YkVmModule* target_mod = target_lm->module;
                const YkVmFunction* callee = &target_mod->funcs[target_idx];
                if (callee->is_native) {
                    if (callee->native_index >= target_mod->native_count || ykrt_bound_native_empty(&target_lm->natives[callee->native_index])) {
                        yk_panic(space, "unresolved @Native function");
                    }
                    _Alignas(16) uint8_t args_stack[256];
                    size_t args_size = 0u;
                    YkVmAlignedBuf args_buf = vm_prepare_c_args_buf(space, st, target_mod, callee->local_type_indices, callee->param_count, fp + b, args_stack, sizeof(args_stack), &args_size);
                    const YkTypeDesc* rtd = &target_mod->types[callee->ret_type_idx].desc;
                    _Alignas(16) uint8_t ret_stack[256];
                    YkVmAlignedBuf ret_buf = vm_prepare_c_ret_buf(space, rtd, ret_stack, sizeof(ret_stack), &args_buf);

                    ykrt_call_bound_native(space, &target_lm->natives[callee->native_index], args_size > 0u ? args_buf.ptr : NULL, ret_buf.ptr);
                    regs = &st->reg_stack[fp];

                    vm_free_aligned_buf(&args_buf);
                    if (callee->native_index < target_mod->native_count && target_mod->natives != NULL) {
                        const YkNativeReqDesc* req = &target_mod->natives[callee->native_index];
                        if (req->ret_type_sig != NULL) {
                            char err_buf[512];
                            if (ykrt_check_native_return(space, target_mod->name, req->name, req->ret_type_sig, strlen(req->ret_type_sig), ret_buf.ptr, err_buf, sizeof(err_buf)) != YK_OK) {
                                vm_free_aligned_buf(&ret_buf);
                                yk_panic(space, err_buf);
                            }
                        }
                    }
                    vm_store_c_ret_buf(st, fp, a, rtd, &ret_buf);
                    ++pc;
                    break;
                }
                if (callee->is_external) {
                    vm_call_external(space, st, target_lm, target_mod, callee, fp, a, b);
                    regs = &st->reg_stack[fp];
                    ++pc;
                    break;
                }
                size_t next_fp = ef->callee_top;
                size_t next_agg_base = align_up_sz(ef->next_agg_base, callee->agg_frame_align);
                size_t next_agg_end = next_agg_base + callee->agg_frame_size;
                if (!ensure_reg_stack(st, next_fp + callee->reg_count) || !ensure_agg_stack(st, next_agg_end)) {
                    yk_panic(space, "out of memory allocating VM stack frame");
                }
                if (callee->reg_count > 0) {
                    memset(&st->reg_stack[next_fp], 0, sizeof(YkVmValue) * callee->reg_count);
                }
                if (callee->agg_frame_size > 0) {
                    memset(st->agg_stack + next_agg_base, 0, callee->agg_frame_size);
                    for (uint16_t ri = 0; ri < callee->reg_count; ++ri) {
                        const YkTypeDesc* td = &target_mod->types[callee->local_type_indices[ri]].desc;
                        if (is_agg_kind(td->kind)) {
                            st->reg_stack[next_fp + ri].u64 = (uint64_t)(next_agg_base + callee->reg_agg_offsets[ri]);
                        }
                    }
                }
                for (uint16_t pi = 0; pi < argc && pi < callee->param_count; ++pi) {
                    const YkTypeDesc* ptd = &target_mod->types[callee->local_type_indices[pi]].desc;
                    if (pi == 0u && imp->first_param_mut_ref && is_agg_kind(ptd->kind)) {
                        st->reg_stack[next_fp + pi].u64 = st->reg_stack[fp + b + pi].u64;
                    } else if (is_agg_kind(ptd->kind)) {
                        if (ptd->size > 0) {
                            memcpy(st->agg_stack + st->reg_stack[next_fp + pi].u64, st->agg_stack + st->reg_stack[fp + b + pi].u64, ptd->size);
                        }
                    } else {
                        st->reg_stack[next_fp + pi] = st->reg_stack[fp + b + pi];
                    }
                }
                const YkTypeDesc* rtd = &target_mod->types[callee->ret_type_idx].desc;
                int callee_ret_agg = is_agg_kind(rtd->kind);
                size_t callee_ret_off = callee_ret_agg ? (size_t)st->reg_stack[fp + a].u64 : 0u;
                ef->pc = pc + 1u;
                ef = push_vm_frame(space, st, target_lm, target_idx, next_fp, next_agg_base, ef->callee_top, ef->next_agg_base, a, callee_ret_agg, callee_ret_off);
                lm = ef->loaded_mod;
                mod = ef->module;
                fn = ef->fn;
                fp = ef->fp;
                regs = &st->reg_stack[fp];
                pc = 0u;
            } else {
                _Alignas(16) uint8_t args_stack[256];
                size_t args_size = 0u;
                YkVmAlignedBuf args_buf = {NULL, NULL};
                uint64_t mut_scalars[24] = {0};
                uint8_t mut_scalar_mask[24] = {0};
                if ((imp->first_param_mut_ref || imp->mut_ptr_mask != 0u) && argc > 0u) {
                    /* 首参为可变 struct 指针或含 @MutablePointer 参数：按 C 参数帧打包指针槽与值槽 */
                    size_t off = 0u;
                    size_t max_align = 1u;
                    for (uint16_t pi = 0u; pi < argc; ++pi) {
                        int is_ptr_slot = (pi == 0u && imp->first_param_mut_ref) || (pi < 32u && (imp->mut_ptr_mask & (1u << pi)) != 0u);
                        if (is_ptr_slot) {
                            if (sizeof(void*) > max_align) {
                                max_align = sizeof(void*);
                            }
                            off = align_up_sz(off, sizeof(void*)) + sizeof(void*);
                        } else {
                            const YkTypeDesc* ptd = &mod->types[sig->param_type_indices[pi]].desc;
                            size_t al = ptd->align > 0 ? ptd->align : 1u;
                            size_t sz = ptd->size > 0 ? ptd->size : 1u;
                            if (al > max_align) {
                                max_align = al;
                            }
                            off = align_up_sz(off, al) + sz;
                        }
                    }
                    args_size = align_up_sz(off, max_align);
                    args_buf = vm_alloc_aligned_buf(space, args_size, max_align, args_stack, sizeof(args_stack), NULL, "out of memory allocating import call frame");
                    memset(args_buf.ptr, 0, args_size);
                    size_t woff = 0u;
                    for (uint16_t pi = 0u; pi < argc; ++pi) {
                        const YkTypeDesc* ptd = &mod->types[sig->param_type_indices[pi]].desc;
                        int is_ptr_slot = (pi == 0u && imp->first_param_mut_ref) || (pi < 32u && (imp->mut_ptr_mask & (1u << pi)) != 0u);
                        if (is_ptr_slot) {
                            woff = align_up_sz(woff, sizeof(void*));
                            void* ptr = NULL;
                            if (is_agg_kind(ptd->kind)) {
                                ptr = st->agg_stack + st->reg_stack[fp + b + pi].u64;
                            } else if (pi < 24u) {
                                write_mem_val(&mut_scalars[pi], subtype_from_type_kind(ptd->kind), st->reg_stack[fp + b + pi], ptd->size, st->agg_stack);
                                mut_scalar_mask[pi] = 1u;
                                ptr = &mut_scalars[pi];
                            }
                            memcpy(args_buf.ptr + woff, &ptr, sizeof(void*));
                            woff += sizeof(void*);
                        } else {
                            size_t al = ptd->align > 0 ? ptd->align : 1u;
                            size_t sz = ptd->size > 0 ? ptd->size : 1u;
                            woff = align_up_sz(woff, al);
                            if (is_agg_kind(ptd->kind)) {
                                if (ptd->size > 0) {
                                    memcpy(args_buf.ptr + woff, st->agg_stack + st->reg_stack[fp + b + pi].u64, ptd->size);
                                }
                            } else {
                                write_mem_val(args_buf.ptr + woff, subtype_from_type_kind(ptd->kind), st->reg_stack[fp + b + pi], 0u, NULL);
                            }
                            woff += sz;
                        }
                    }
                } else {
                    args_buf = vm_prepare_c_args_buf(space, st, mod, sig->param_type_indices, argc, fp + b, args_stack, sizeof(args_stack), &args_size);
                }
                const YkTypeDesc* rtd = &mod->types[sig->ret_type_idx].desc;
                _Alignas(16) uint8_t ret_stack[256];
                YkVmAlignedBuf ret_buf = vm_prepare_c_ret_buf(space, rtd, ret_stack, sizeof(ret_stack), &args_buf);
                bound->aot_frame_entry(space, bound->aot_inst_id, args_size > 0u ? args_buf.ptr : NULL, ret_buf.ptr);
                regs = &st->reg_stack[fp];
                if (imp->mut_ptr_mask != 0u) {
                    for (uint16_t pi = 0u; pi < argc && pi < 24u; ++pi) {
                        if (mut_scalar_mask[pi]) {
                            const YkTypeDesc* ptd = &mod->types[sig->param_type_indices[pi]].desc;
                            st->reg_stack[fp + b + pi] = read_mem_val(&mut_scalars[pi], subtype_from_type_kind(ptd->kind));
                        }
                    }
                }
                vm_free_aligned_buf(&args_buf);
                vm_store_c_ret_buf(st, fp, a, rtd, &ret_buf);
                ++pc;
            }
            break;
        }
        default:
            ef->yk_frame.line = lookup_line(fn, pc);
            yk_panic(space, "illegal VM opcode");
        }
    }
}

static void vm_scan_loaded_module_roots(YkVmLoadedModule* lm, int consts_only, YkRootVisitFn visitor, void* ctx) {
    if (lm == NULL || lm->module == NULL) {
        return;
    }
    const YkVmModule* mod = lm->module;
    for (uint32_t ci = 0; ci < mod->const_count; ++ci) {
        if (mod->consts[ci].kind == 1 && lm->const_strings != NULL && lm->const_strings[ci] != NULL) {
            visitor(ctx, lm->const_strings[ci]);
        }
    }
    if (consts_only) {
        return;
    }
    for (uint32_t si = 0; si < mod->singleton_count; ++si) {
        if (lm->singletons != NULL) {
            visitor(ctx, lm->singletons[si].instance);
        }
    }
    for (uint32_t gi = 0; gi < mod->global_count; ++gi) {
        uint32_t tidx = mod->global_type_indices[gi];
        const YkTypeDesc* td = &mod->types[tidx].desc;
        if (is_ref_kind(td->kind)) {
            if (lm->globals != NULL) {
                visitor(ctx, lm->globals[gi].ptr);
            }
        } else if (is_agg_kind(td->kind) && lm->global_agg_mem != NULL) {
            const uint8_t* base = lm->global_agg_mem + mod->global_agg_offsets[gi];
            ykrt_gc_scan_value(base, td, visitor, ctx);
        }
    }
}

static void vm_visit_import_versions(const YkVmLoadedModule* lm, YkVersionVisitFn ver_visitor, void* ctx) {
    if (lm->imports == NULL || lm->module == NULL) {
        return;
    }
    for (uint32_t ii = 0u; ii < lm->module->import_func_count; ++ii) {
        const YkVmBoundImport* bi = &lm->imports[ii];
        if (bi->is_aot != 0u) {
            ver_visitor(ctx, NULL, bi->aot_inst_id);
        } else if (bi->vm_mod != NULL) {
            ver_visitor(ctx, bi->vm_mod, 0u);
        }
    }
}

static void vm_visit_forward_versions(const YkVmForward* fwd, uint32_t count, YkVersionVisitFn ver_visitor, void* ctx) {
    const YkVmLoadedModule* last = NULL;
    for (uint32_t i = 0u; fwd != NULL && i < count; ++i) {
        if (fwd[i].lm != NULL && fwd[i].lm != last) {
            last = fwd[i].lm;
            ver_visitor(ctx, fwd[i].lm, 0u);
        }
    }
}

/* 根集：活跃模块、热替换期间保活的旧模块快照与活跃执行帧；退役版本不是强根，只在被引用时由 GC 追踪 */
static void vm_scan_roots(void* vm_state, YkRootVisitFn visitor, YkVersionVisitFn ver_visitor, void* ctx) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || visitor == NULL) {
        return;
    }

    for (uint32_t mi = 0; mi < st->module_count; ++mi) {
        vm_scan_loaded_module_roots(st->modules[mi], 0, visitor, ctx);
        if (ver_visitor != NULL && st->modules[mi] != NULL) {
            ver_visitor(ctx, st->modules[mi], 0u);
            vm_visit_import_versions(st->modules[mi], ver_visitor, ctx);
        }
    }
    if (st->pending_old_modules != NULL) {
        for (uint32_t pi = 0u; pi < st->pending_old_count; ++pi) {
            vm_scan_loaded_module_roots(st->pending_old_modules[pi], 0, visitor, ctx);
            if (ver_visitor != NULL && st->pending_old_modules[pi] != NULL) {
                ver_visitor(ctx, st->pending_old_modules[pi], 0u);
            }
        }
    }

    const YkVmExecFrame* ef = st->exec_frame_top;
    while (ef != NULL) {
        const YkVmModule* mod = ef->module;
        const YkVmFunction* fn = ef->fn;
        if (ver_visitor != NULL && ef->loaded_mod != NULL) {
            ver_visitor(ctx, ef->loaded_mod, 0u);
        }
        for (uint16_t ri = 0; ri < fn->reg_count; ++ri) {
            uint32_t tidx = fn->local_type_indices[ri];
            const YkTypeDesc* td = &mod->types[tidx].desc;
            if (is_ref_kind(td->kind)) {
                visitor(ctx, st->reg_stack[ef->fp + ri].ptr);
            } else if (is_agg_kind(td->kind) && !(ri == 0 && fn->first_param_mut_ref)) {
                const uint8_t* base = st->agg_stack + st->reg_stack[ef->fp + ri].u64;
                ykrt_gc_scan_value(base, td, visitor, ctx);
            }
        }
        ef = ef->prev;
    }
}

/* 退役版本首次被标记：保留其常量串、导入目标与折叠后的转发目标 */
static void vm_trace_retired_version(void* vm_state, void* version, YkRootVisitFn visitor, YkVersionVisitFn ver_visitor, void* ctx) {
    (void)vm_state;
    const YkVmLoadedModule* lm = (const YkVmLoadedModule*)version;
    if (lm == NULL || lm->module == NULL) {
        return;
    }
    vm_scan_loaded_module_roots((YkVmLoadedModule*)lm, 1, visitor, ctx);
    vm_visit_import_versions(lm, ver_visitor, ctx);
    vm_visit_forward_versions(lm->func_fwd, lm->module->func_count, ver_visitor, ctx);
    vm_visit_forward_versions(lm->global_fwd, lm->module->global_count, ver_visitor, ctx);
    vm_visit_forward_versions(lm->singleton_fwd, lm->module->singleton_count, ver_visitor, ctx);
}

#ifdef YK_FAULT_TEST
void* ykvm_test_calloc(size_t count, size_t size, const char* site);
void ykvm_test_free(void* ptr);
#define calloc(count, size) ykvm_test_calloc(count, size, #size)
#define free(ptr) ykvm_test_free(ptr)
#endif

void ykvm_free_loaded_module(YkVmLoadedModule* lm) {
    if (lm == NULL) {
        return;
    }
    if (lm->module != NULL) {
        ykrt_release_bound_natives(lm->natives, lm->module->native_count);
    }
    ykvm_free_module(lm->module);
    free(lm->globals);
    free(lm->global_states);
    free(lm->global_agg_alloc != NULL ? lm->global_agg_alloc : lm->global_agg_mem);
    free(lm->const_strings);
    free(lm->natives);
    free(lm->externals);
    free(lm->imports);
    free(lm->singletons);
    free(lm->closure_targets);
    free(lm->global_fwd);
    free(lm->singleton_fwd);
    free(lm->func_fwd);
    free(lm);
}

static void vm_destroy_space(void* vm_state) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL) {
        return;
    }
    for (uint32_t i = 0; i < st->module_count; ++i) {
        ykvm_free_loaded_module(st->modules[i]);
    }
    free(st->modules);
    for (uint32_t i = 0; i < st->retired_count; ++i) {
        ykvm_free_loaded_module(st->retired_modules[i]);
    }
    free(st->retired_modules);
    for (uint32_t i = 0; i < st->frame_chunk_count; ++i) {
        free(st->frame_chunks[i]);
    }
    free(st->frame_chunks);
    free(st->reg_stack);
    free(st->agg_stack_alloc != NULL ? st->agg_stack_alloc : st->agg_stack);
    free(st);
}

void ykvm_retire_loaded_module(YkVmSpaceState* st, YkVmLoadedModule* lm) {
    if (st == NULL || lm == NULL) {
        return;
    }
    lm->initializing = 0u;
    lm->failed = 1u;
    lm->ver.retired = 1u;
    if (lm->module != NULL) {
        if (lm->globals != NULL && lm->module->global_count > 0u) {
            memset(lm->globals, 0, sizeof(YkVmValue) * (size_t)lm->module->global_count);
        }
        if (lm->global_states != NULL && lm->module->global_count > 0u) {
            memset(lm->global_states, (int)YK_GLOBAL_FAILED, (size_t)lm->module->global_count);
        }
        if (lm->global_agg_mem != NULL && lm->module->global_agg_size > 0u) {
            memset(lm->global_agg_mem, 0, lm->module->global_agg_size);
        }
        if (lm->singletons != NULL) {
            for (uint32_t si = 0u; si < lm->module->singleton_count; ++si) {
                lm->singletons[si].instance = NULL;
                lm->singletons[si].state = (uint8_t)YK_SINGLETON_FAILED;
            }
        }
    }
    if (st->retired_count >= st->retired_cap) {
        uint32_t new_cap = (st->retired_cap == 0u) ? 4u : (st->retired_cap * 2u);
        YkVmLoadedModule** grown = (YkVmLoadedModule**)realloc(st->retired_modules, sizeof(YkVmLoadedModule*) * new_cap);
        if (grown == NULL) {
            return;
        }
        st->retired_modules = grown;
        st->retired_cap = new_cap;
    }
    st->retired_modules[st->retired_count++] = lm;
}

/* 清扫与宿主清理全部结束后释放本轮未被标记的退役版本 */
static void vm_release_unmarked_versions(void* vm_state, uint32_t epoch) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL) {
        return;
    }
    uint32_t kept = 0u;
    for (uint32_t i = 0u; i < st->retired_count; ++i) {
        YkVmLoadedModule* rlm = st->retired_modules[i];
        if (rlm != NULL && rlm->ver.gc_epoch != epoch) {
            ykvm_free_loaded_module(rlm);
            continue;
        }
        st->retired_modules[kept++] = rlm;
    }
    st->retired_count = kept;
}

static void vm_rollback_initializing_modules(YkVmSpaceState* st) {
    if (st == NULL) {
        return;
    }
    while (st->module_count > 0u) {
        YkVmLoadedModule* lm = st->modules[st->module_count - 1u];
        if (lm == NULL || lm->initializing == 0u) {
            break;
        }
        --st->module_count;
        st->modules[st->module_count] = NULL;
        /* 初始化途中可能已逃逸本模块对象或闭包，转入退役列表按可达性回收 */
        ykvm_retire_loaded_module(st, lm);
    }
}

static void* vm_get_frame_watermark(void* vm_state) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    return (st != NULL) ? (void*)st->exec_frame_top : NULL;
}

static void vm_restore_frame_watermark(void* vm_state, void* watermark) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL) {
        return;
    }
    YkVmExecFrame* target = (YkVmExecFrame*)watermark;
    if (target == NULL) {
        st->exec_frame_top = NULL;
        st->frame_depth = 0u;
        st->reg_top = 0u;
        st->agg_top = 0u;
        if (st->pending_old_count == 0u) {
            vm_rollback_initializing_modules(st);
        }
    } else {
        st->exec_frame_top = target;
        st->frame_depth = target->chunk_idx * YKVM_FRAME_CHUNK_CAP + target->slot_idx + 1u;
        st->reg_top = target->callee_top;
        st->agg_top = target->next_agg_base;
    }
}

YkStatus ykvm_materialize_native_global(YkSpace* space, YkVmLoadedModule* lm, uint32_t gi) {
    const YkVmModule* mod = lm->module;
    const YkVmGlobalDesc* gd = &mod->global_descs[gi];
    const YkTypeDesc* gtd = &mod->types[mod->global_type_indices[gi]].desc;
    uint8_t g_is_ref = (uint8_t)(is_ref_kind(gtd->kind) ? 1u : 0u);
    uint32_t g_size = g_is_ref ? (uint32_t)sizeof(void*) : (gtd->size > 0u ? gtd->size : 1u);
    lm->global_states[gi] = (uint8_t)YK_GLOBAL_INITIALIZING;
    if (is_agg_kind(gtd->kind)) {
        YkStatus mst = ykrt_space_materialize_native_val(space, mod->name, gd->native_name, gd->type_sig, g_size, 0u, gd->allows_null, 0ULL, lm->global_agg_mem + mod->global_agg_offsets[gi]);
        if (mst != YK_OK) {
            return mst;
        }
    } else {
        _Alignas(16) uint8_t scalar_buf[16] = {0};
        YkStatus mst = ykrt_space_materialize_native_val(space, mod->name, gd->native_name, gd->type_sig, g_size, g_is_ref, gd->allows_null, g_is_ref ? vm_expected_ref_type_id(gtd) : 0ULL, scalar_buf);
        if (mst != YK_OK) {
            return mst;
        }
        if (g_is_ref) {
            memcpy(&lm->globals[gi].ptr, scalar_buf, sizeof(void*));
        } else {
            lm->globals[gi] = read_mem_val(scalar_buf, subtype_from_type_kind(gtd->kind));
        }
    }
    lm->global_states[gi] = (uint8_t)YK_GLOBAL_READY;
    return YK_OK;
}

static YkStatus vm_load_bytecode(YkSpace* space, void** vm_state_slot, const uint8_t* data, size_t size, char* out_module_name, size_t out_name_cap) {
    YkVmSpaceState* st = (YkVmSpaceState*)(*vm_state_slot);
    if (ykrt_space_has_active_frames(space) || (st != NULL && st->frame_depth > 0u)) {
        ykrt_space_set_error(space, "cannot load module while space has active call frames");
        return YK_ERR_INVALID_ARG;
    }

    char err_buf[256] = {0};
    YkVmModule* mod = ykvm_load_module(data, size, err_buf, sizeof(err_buf));
    if (mod == NULL) {
        ykrt_space_set_error(space, err_buf);
        return YK_ERR_BAD_BYTECODE;
    }

    if (ykrt_space_has_aot_module(space, mod->name)) {
        char msg[256];
        snprintf(msg, sizeof(msg), "module '%s' is already loaded in space", mod->name);
        ykrt_space_set_error(space, msg);
        ykvm_free_module(mod);
        return YK_ERR_INVALID_ARG;
    }
    if (st != NULL) {
        for (uint32_t i = 0; i < st->module_count; ++i) {
            if (strcmp(st->modules[i]->module->name, mod->name) == 0) {
                char msg[256];
                snprintf(msg, sizeof(msg), "module '%s' is already loaded in space", mod->name);
                ykrt_space_set_error(space, msg);
                ykvm_free_module(mod);
                return YK_ERR_INVALID_ARG;
            }
        }
    }

    if (mod->external_count > 0 && !ykrt_space_external_enabled(space)) {
        char msg[256];
        snprintf(msg, sizeof(msg), "module '%s' requires @External which is disabled in this space", mod->name);
        ykrt_space_set_error(space, msg);
        ykvm_free_module(mod);
        return YK_ERR_DENIED;
    }

    YkBoundNative* natives = NULL;
    if (mod->dep_count > 0u && mod->dep_names != NULL) {
        for (uint32_t di = 0u; di < mod->dep_count; ++di) {
            if (!ykrt_space_has_module(space, mod->dep_names[di])) {
                char msg[256];
                snprintf(msg, sizeof(msg), "missing dependency module '%s' required by '%s'", mod->dep_names[di], mod->name);
                ykrt_space_set_error(space, msg);
                ykvm_free_module(mod);
                return YK_ERR_NOT_FOUND;
            }
        }
    }

    if (mod->import_type_contract_count > 0u && mod->import_type_contracts != NULL) {
        for (uint32_t ci = 0u; ci < mod->import_type_contract_count; ++ci) {
            const YkVmContractEntry* c = &mod->import_type_contracts[ci];
            YkStatus cst = ykrt_space_verify_type_contract(space, mod->name, c->module_name, c->key, c->hash, 1);
            if (cst != YK_OK) {
                ykvm_free_module(mod);
                return cst;
            }
        }
    }

    if (mod->import_body_contract_count > 0u && mod->import_body_contracts != NULL) {
        for (uint32_t bi = 0u; bi < mod->import_body_contract_count; ++bi) {
            const YkVmContractEntry* c = &mod->import_body_contracts[bi];
            YkStatus bst = ykrt_space_verify_body_contract(space, mod->name, c->module_name, c->key, c->hash, 1);
            if (bst != YK_OK) {
                ykvm_free_module(mod);
                return bst;
            }
        }
    }

    YkVmBoundImport* imports = NULL;
    if (mod->import_func_count > 0u) {
        imports = (YkVmBoundImport*)calloc(mod->import_func_count, sizeof(YkVmBoundImport));
        if (imports == NULL) {
            ykvm_free_module(mod);
            return YK_ERR_OOM;
        }
        for (uint32_t ii = 0u; ii < mod->import_func_count; ++ii) {
            const YkVmImportFunc* imp = &mod->import_funcs[ii];
            int is_aot = 0;
            YkAotFuncFn aot_frame = NULL;
            void* aot_native = NULL;
            void* vm_mod = NULL;
            uint32_t vm_fidx = 0u;
            uint32_t aot_inst_id = 0u;
            YkStatus ist = ykrt_space_resolve_import_func(space, mod->name, imp->module_name, imp->symbol_key, imp->sig_hash, 1, &is_aot, &aot_frame, &aot_native, &aot_inst_id, &vm_mod, &vm_fidx);
            if (ist != YK_OK) {
                free(imports);
                ykvm_free_module(mod);
                return ist;
            }
            imports[ii].is_aot = (uint8_t)(is_aot != 0 ? 1u : 0u);
            imports[ii].aot_inst_id = aot_inst_id;
            imports[ii].aot_frame_entry = aot_frame;
            imports[ii].vm_mod = (YkVmLoadedModule*)vm_mod;
            imports[ii].vm_func_idx = vm_fidx;
        }
    }

    YkStatus hst = ykrt_space_validate_and_bind_host_contracts(space, mod->name, mod->host_type_count, mod->host_types, mod->native_count, mod->natives, NULL);
    if (hst != YK_OK) {
        free(imports);
        ykvm_free_module(mod);
        return hst;
    }
    if (mod->native_count > 0) {
        natives = (YkBoundNative*)calloc(mod->native_count, sizeof(YkBoundNative));
        if (natives == NULL) {
            free(imports);
            ykvm_free_module(mod);
            return YK_ERR_OOM;
        }
        hst = ykrt_space_validate_and_bind_host_contracts(space, mod->name, mod->host_type_count, mod->host_types, mod->native_count, mod->natives, natives);
        if (hst != YK_OK) {
            ykrt_release_bound_natives(natives, mod->native_count);
            free(natives);
            free(imports);
            ykvm_free_module(mod);
            return hst;
        }
    }

    for (uint32_t gi = 0u; gi < mod->global_count; ++gi) {
        if (mod->global_descs != NULL && mod->global_descs[gi].is_native_val != 0u) {
            const YkTypeDesc* gtd = &mod->types[mod->global_type_indices[gi]].desc;
            uint8_t g_is_ref = (uint8_t)(is_ref_kind(gtd->kind) ? 1u : 0u);
            uint32_t g_size = g_is_ref ? (uint32_t)sizeof(void*) : (gtd->size > 0u ? gtd->size : 1u);
            uint64_t g_ref_tid = g_is_ref ? vm_expected_ref_type_id(gtd) : 0ULL;
            YkStatus vst =
                ykrt_space_validate_native_val_slot(space, mod->name, mod->global_descs[gi].native_name, mod->global_descs[gi].type_sig, g_size, g_is_ref, mod->global_descs[gi].allows_null, g_ref_tid, mod->host_type_count, mod->host_types);
            if (vst != YK_OK) {
                ykrt_release_bound_natives(natives, mod->native_count);
                free(natives);
                free(imports);
                ykvm_free_module(mod);
                return vst;
            }
        }
    }

    void** externals = NULL;
    if (mod->external_count > 0) {
        externals = (void**)calloc(mod->external_count, sizeof(void*));
        if (externals == NULL) {
            ykrt_release_bound_natives(natives, mod->native_count);
            free(natives);
            free(imports);
            ykvm_free_module(mod);
            return YK_ERR_OOM;
        }
        for (uint32_t ei = 0; ei < mod->external_count; ++ei) {
            YkStatus est = ykrt_space_resolve_external(space, mod->externals[ei].dll_name, mod->externals[ei].symbol_name, &externals[ei]);
            if (est != YK_OK) {
                free(externals);
                ykrt_release_bound_natives(natives, mod->native_count);
                free(natives);
                free(imports);
                ykvm_free_module(mod);
                return est;
            }
        }
    }

    st = (YkVmSpaceState*)(*vm_state_slot);
    if (st == NULL) {
        st = (YkVmSpaceState*)calloc(1, sizeof(YkVmSpaceState));
        if (st == NULL) {
            free(externals);
            ykrt_release_bound_natives(natives, mod->native_count);
            free(natives);
            free(imports);
            ykvm_free_module(mod);
            ykrt_space_set_error(space, "out of memory creating VM space state");
            return YK_ERR_OOM;
        }
        *vm_state_slot = st;
    }

    if (st->module_count >= st->module_cap) {
        uint32_t new_cap = st->module_cap == 0 ? 4u : st->module_cap * 2u;
        YkVmLoadedModule** grown = (YkVmLoadedModule**)realloc(st->modules, sizeof(YkVmLoadedModule*) * new_cap);
        if (grown == NULL) {
            free(externals);
            ykrt_release_bound_natives(natives, mod->native_count);
            free(natives);
            free(imports);
            ykvm_free_module(mod);
            ykrt_space_set_error(space, "out of memory expanding VM module list");
            return YK_ERR_OOM;
        }
        st->modules = grown;
        st->module_cap = new_cap;
    }

    YkVmLoadedModule* lm = (YkVmLoadedModule*)calloc(1, sizeof(YkVmLoadedModule));
    if (lm == NULL) {
        free(externals);
        ykrt_release_bound_natives(natives, mod->native_count);
        free(natives);
        free(imports);
        ykvm_free_module(mod);
        return YK_ERR_OOM;
    }
    lm->imports = imports;
    lm->module = mod;
    lm->natives = natives;
    lm->externals = externals;

    if (mod->global_count > 0) {
        lm->globals = (YkVmValue*)calloc(mod->global_count, sizeof(YkVmValue));
        lm->global_states = (uint8_t*)calloc(mod->global_count, sizeof(uint8_t));
        if (lm->globals == NULL || lm->global_states == NULL) {
            ykvm_free_loaded_module(lm);
            return YK_ERR_OOM;
        }
    }
    if (mod->global_agg_size > 0) {
        size_t ga = (mod->global_agg_align > 16u) ? mod->global_agg_align : 16u;
        if (ga <= 16u) {
            lm->global_agg_alloc = (uint8_t*)calloc(1, mod->global_agg_size);
            lm->global_agg_mem = lm->global_agg_alloc;
        } else if (mod->global_agg_size <= (SIZE_MAX - (ga - 1u))) {
            lm->global_agg_alloc = (uint8_t*)calloc(1, mod->global_agg_size + (ga - 1u));
            if (lm->global_agg_alloc != NULL) {
                lm->global_agg_mem = (uint8_t*)(((uintptr_t)lm->global_agg_alloc + (uintptr_t)(ga - 1u)) & ~(uintptr_t)(ga - 1u));
            }
        }
        if (lm->global_agg_alloc == NULL) {
            ykvm_free_loaded_module(lm);
            return YK_ERR_OOM;
        }
    }
    if (mod->const_count > 0) {
        lm->const_strings = (YkString**)calloc(mod->const_count, sizeof(YkString*));
        if (lm->const_strings == NULL) {
            ykvm_free_loaded_module(lm);
            return YK_ERR_OOM;
        }
    }
    if (mod->singleton_count > 0) {
        lm->singletons = (YkSingletonSlot*)calloc(mod->singleton_count, sizeof(YkSingletonSlot));
        if (lm->singletons == NULL) {
            ykvm_free_loaded_module(lm);
            return YK_ERR_OOM;
        }
        for (uint32_t si = 0; si < mod->singleton_count; ++si) {
            lm->singletons[si].name = mod->singletons[si].name;
            lm->singletons[si].state = YK_SINGLETON_UNINIT;
        }
    }

    if (mod->func_count > 0) {
        lm->closure_targets = (YkVmTrampolineTarget*)calloc(mod->func_count, sizeof(YkVmTrampolineTarget));
        if (lm->closure_targets == NULL) {
            ykvm_free_loaded_module(lm);
            return YK_ERR_OOM;
        }
        for (uint32_t fi = 0; fi < mod->func_count; ++fi) {
            lm->closure_targets[fi].lm = lm;
            lm->closure_targets[fi].func_idx = fi;
            lm->closure_targets[fi].prepend_env = 1u;
        }
    }

    for (uint32_t ti = 0; ti < mod->type_count; ++ti) {
        mod->types[ti].desc.vm_module = lm;
    }

    st->modules[st->module_count++] = lm;
    lm->initializing = 1u;

    for (uint32_t ci = 0; ci < mod->const_count; ++ci) {
        if (mod->consts[ci].kind == 1) {
            lm->const_strings[ci] = yk_string_new(space, mod->consts[ci].str_val, mod->consts[ci].str_len);
        }
    }

    if (out_module_name != NULL && out_name_cap > 0) {
        snprintf(out_module_name, out_name_cap, "%s", mod->name);
    }

    if (strcmp(mod->name, "std") == 0) {
        ykrt_space_upgrade_array_descs(space);
    }

    /* 阶段 ②：按（文件路径字典序、文件内声明序）物化全部 @Native val */
    for (uint32_t gi = 0u; gi < mod->global_count; ++gi) {
        if (mod->global_descs == NULL || mod->global_descs[gi].is_native_val == 0u) {
            continue;
        }
        YkStatus mst = ykvm_materialize_native_global(space, lm, gi);
        if (mst != YK_OK) {
            vm_rollback_initializing_modules(st);
            return mst;
        }
    }

    /* 阶段 ③：执行普通顶层变量初始化器 */
    if (mod->init_func_index >= 0) {
        YkStatus init_st = ykvm_invoke_entry(space, st, lm, (uint32_t)mod->init_func_index, NULL, NULL, NULL);
        if (init_st != YK_OK) {
            vm_rollback_initializing_modules(st);
            return init_st;
        }
    }

    lm->initializing = 0u;
    ykrt_space_upgrade_array_descs(space);
    return YK_OK;
}

static YkStatus invoke_vm_entry_ex(YkSpace* space, YkVmSpaceState* st, YkVmLoadedModule* lm, uint32_t fn_idx, uint8_t prepend_env, void* env, const void* args, void* ret, int32_t* out_int_ret) {
    if (prepend_env == 0u && args != NULL && lm->module->funcs[fn_idx].recv_routed != 0u) {
        void* recv = NULL;
        memcpy(&recv, args, sizeof(void*));
        uint32_t aot_inst = 0u;
        const YkMemberEntry* ae = vm_route_member(space, &lm, &fn_idx, recv, &aot_inst);
        if (ae != NULL) {
            ae->invoke(space, aot_inst, (void*)args, ret);
            return YK_OK;
        }
    }
    const YkVmModule* mod = lm->module;
    const YkVmFunction* fn = &mod->funcs[fn_idx];
    const YkTypeDesc* rtd = &mod->types[fn->ret_type_idx].desc;
    int ret_agg = is_agg_kind(rtd->kind);

    size_t base_fp = st->reg_top;
    size_t saved_agg_top = st->agg_top;
    size_t base_agg = align_up_sz(saved_agg_top, fn->agg_frame_align);
    size_t ret_agg_off = ret_agg ? align_up_sz(base_agg + fn->agg_frame_size, rtd->align > 0 ? rtd->align : 1u) : 0u;
    size_t total_agg_end = ret_agg ? (ret_agg_off + (rtd->size > 0 ? rtd->size : 1u)) : (base_agg + fn->agg_frame_size);
    size_t need_reg_count = (size_t)fn->reg_count + ((fn->is_native || fn->is_external) ? 1u : 0u);
    if (!ensure_reg_stack(st, base_fp + need_reg_count) || !ensure_agg_stack(st, total_agg_end)) {
        return YK_ERR_OOM;
    }
    if (need_reg_count > 0) {
        memset(&st->reg_stack[base_fp], 0, sizeof(YkVmValue) * need_reg_count);
    }
    if (total_agg_end > base_agg) {
        memset(st->agg_stack + base_agg, 0, total_agg_end - base_agg);
    }
    if (fn->agg_frame_size > 0) {
        for (uint16_t ri = 0; ri < fn->reg_count; ++ri) {
            const YkTypeDesc* td = &mod->types[fn->local_type_indices[ri]].desc;
            if (is_agg_kind(td->kind)) {
                st->reg_stack[base_fp + ri].u64 = (uint64_t)(base_agg + fn->reg_agg_offsets[ri]);
            }
        }
    }

    uint16_t start_pi = 0u;
    if (prepend_env != 0u && fn->param_count > 0u) {
        st->reg_stack[base_fp].ptr = env;
        start_pi = 1u;
    }
    void* mut_self_writeback_ptr = NULL;
    size_t mut_self_writeback_size = 0u;
    size_t mut_self_agg_off = 0u;
    void* mut_ptr_ptrs[24] = {NULL};
    if (fn->param_count > start_pi) {
        if (args == NULL) {
            st->agg_top = saved_agg_top;
            ykrt_space_set_error(space, "missing arguments for function call");
            return YK_ERR_INVALID_ARG;
        }
        size_t off = 0;
        for (uint16_t pi = start_pi; pi < fn->param_count; ++pi) {
            const YkTypeDesc* ptd = &mod->types[fn->local_type_indices[pi]].desc;
            if (pi == 0u && prepend_env == 0u && fn->first_param_mut_ref && is_agg_kind(ptd->kind)) {
                off = align_up_sz(off, sizeof(void*));
                void* p = NULL;
                memcpy(&p, (const uint8_t*)args + off, sizeof(void*));
                mut_self_writeback_ptr = p;
                mut_self_writeback_size = ptd->size;
                mut_self_agg_off = (size_t)st->reg_stack[base_fp + pi].u64;
                if (p != NULL && ptd->size > 0u) {
                    memcpy(st->agg_stack + mut_self_agg_off, p, ptd->size);
                }
                off += sizeof(void*);
                continue;
            }
            if (prepend_env == 0u && fn->is_external && fn->external_param_modes != NULL && pi < 24u && fn->external_param_modes[pi] == (uint8_t)YK_EXT_PARAM_MUT_PTR) {
                off = align_up_sz(off, sizeof(void*));
                void* p = NULL;
                memcpy(&p, (const uint8_t*)args + off, sizeof(void*));
                mut_ptr_ptrs[pi] = p;
                if (p != NULL) {
                    if (is_agg_kind(ptd->kind)) {
                        if (ptd->size > 0u) {
                            memcpy(st->agg_stack + st->reg_stack[base_fp + pi].u64, p, ptd->size);
                        }
                    } else {
                        st->reg_stack[base_fp + pi] = read_mem_val(p, subtype_from_type_kind(ptd->kind));
                    }
                }
                off += sizeof(void*);
                continue;
            }
            size_t al = ptd->align > 0 ? ptd->align : 1u;
            size_t sz = ptd->size > 0 ? ptd->size : 1u;
            off = align_up_sz(off, al);
            if (is_agg_kind(ptd->kind)) {
                if (ptd->size > 0) {
                    memcpy(st->agg_stack + st->reg_stack[base_fp + pi].u64, (const uint8_t*)args + off, ptd->size);
                }
            } else {
                st->reg_stack[base_fp + pi] = read_mem_val((const uint8_t*)args + off, subtype_from_type_kind(ptd->kind));
            }
            off += sz;
        }
    }

    if (fn->is_native) {
        if (fn->native_index >= mod->native_count || ykrt_bound_native_empty(&lm->natives[fn->native_index])) {
            st->agg_top = saved_agg_top;
            yk_panic(space, "unresolved @Native function");
        }
        st->reg_top = base_fp + need_reg_count;
        st->agg_top = total_agg_end;
        _Alignas(16) uint8_t n_args_stack[256];
        size_t n_args_size = 0u;
        YkVmAlignedBuf n_args_buf = vm_prepare_c_args_buf(space, st, mod, fn->local_type_indices, fn->param_count, base_fp, n_args_stack, sizeof(n_args_stack), &n_args_size);
        _Alignas(16) uint8_t n_ret_stack[256];
        YkVmAlignedBuf n_ret_buf = vm_prepare_c_ret_buf(space, rtd, n_ret_stack, sizeof(n_ret_stack), &n_args_buf);
        ykrt_call_bound_native(space, &lm->natives[fn->native_index], n_args_size > 0u ? n_args_buf.ptr : NULL, n_ret_buf.ptr);
        vm_free_aligned_buf(&n_args_buf);
        if (fn->native_index < mod->native_count && mod->natives != NULL) {
            const YkNativeReqDesc* req = &mod->natives[fn->native_index];
            if (req->ret_type_sig != NULL) {
                char err_buf[512];
                if (ykrt_check_native_return(space, mod->name, req->name, req->ret_type_sig, strlen(req->ret_type_sig), n_ret_buf.ptr, err_buf, sizeof(err_buf)) != YK_OK) {
                    vm_free_aligned_buf(&n_ret_buf);
                    st->reg_top = base_fp;
                    st->agg_top = saved_agg_top;
                    yk_panic(space, err_buf);
                }
            }
        }
        if (out_int_ret != NULL) {
            int32_t iv = 0;
            if (rtd->kind == YK_TYPE_I32 && n_ret_buf.ptr != NULL) {
                memcpy(&iv, n_ret_buf.ptr, sizeof(iv));
            }
            *out_int_ret = iv;
        }
        if (ret != NULL && rtd->kind != YK_TYPE_UNIT && n_ret_buf.ptr != NULL && rtd->size > 0u) {
            memcpy(ret, n_ret_buf.ptr, rtd->size);
        }
        vm_free_aligned_buf(&n_ret_buf);
        st->reg_top = base_fp;
        st->agg_top = saved_agg_top;
        return YK_OK;
    }

    if (fn->is_external) {
        st->reg_top = base_fp + need_reg_count;
        st->agg_top = total_agg_end;
        uint16_t ret_reg = fn->reg_count;
        if (ret_agg) {
            st->reg_stack[base_fp + ret_reg].u64 = (uint64_t)ret_agg_off;
        }
        vm_call_external(space, st, lm, mod, fn, base_fp, ret_reg, 0u);
        for (uint16_t pi = 0u; pi < fn->param_count && pi < 24u; ++pi) {
            if (mut_ptr_ptrs[pi] != NULL) {
                const YkTypeDesc* ptd = &mod->types[fn->local_type_indices[pi]].desc;
                if (is_agg_kind(ptd->kind)) {
                    if (ptd->size > 0u) {
                        memcpy(mut_ptr_ptrs[pi], st->agg_stack + st->reg_stack[base_fp + pi].u64, ptd->size);
                    }
                } else {
                    write_mem_val(mut_ptr_ptrs[pi], subtype_from_type_kind(ptd->kind), st->reg_stack[base_fp + pi], ptd->size, st->agg_stack);
                }
            }
        }
        YkVmValue rval = st->reg_stack[base_fp + ret_reg];
        st->reg_top = base_fp;
        st->agg_top = saved_agg_top;
        if (out_int_ret != NULL) {
            *out_int_ret = (rtd->kind == YK_TYPE_I32) ? rval.i32 : 0;
        }
        if (ret != NULL && rtd->kind != YK_TYPE_UNIT) {
            if (ret_agg) {
                if (rtd->size > 0u) {
                    memcpy(ret, st->agg_stack + ret_agg_off, rtd->size);
                }
            } else {
                write_mem_val(ret, subtype_from_type_kind(rtd->kind), rval, 0u, NULL);
            }
        }
        return YK_OK;
    }

    YkVmExecFrame* stop_frame = st->exec_frame_top;
    YkVmExecFrame* entry_ef = push_vm_frame(space, st, lm, fn_idx, base_fp, base_agg, base_fp, saved_agg_top, 0u, ret_agg, ret_agg_off);
    entry_ef->next_agg_base = total_agg_end;
    st->agg_top = total_agg_end;
    YkVmValue rval = run_vm_loop(space, st, stop_frame);
    if (mut_self_writeback_ptr != NULL && mut_self_writeback_size > 0u) {
        memcpy(mut_self_writeback_ptr, st->agg_stack + mut_self_agg_off, mut_self_writeback_size);
    }
    st->agg_top = saved_agg_top;

    if (out_int_ret != NULL) {
        *out_int_ret = (rtd->kind == YK_TYPE_I32) ? rval.i32 : 0;
    }
    if (ret != NULL && rtd->kind != YK_TYPE_UNIT) {
        if (ret_agg) {
            if (rtd->size > 0) {
                memcpy(ret, st->agg_stack + ret_agg_off, rtd->size);
            }
        } else {
            write_mem_val(ret, subtype_from_type_kind(rtd->kind), rval, 0u, NULL);
        }
    }
    return YK_OK;
}

YkStatus ykvm_invoke_entry(YkSpace* space, YkVmSpaceState* st, YkVmLoadedModule* lm, uint32_t fn_idx, void* args, void* ret, int32_t* out_int_ret) {
    return invoke_vm_entry_ex(space, st, lm, fn_idx, 0u, NULL, args, ret, out_int_ret);
}

static void vm_invoke_trampoline(YkSpace* space, void* vm_state, void* vm_ctx, void* env, const void* args, void* ret) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    const YkVmTrampolineTarget* target = (const YkVmTrampolineTarget*)vm_ctx;
    if (st == NULL || target == NULL || target->lm == NULL) {
        yk_panic(space, "invalid VM trampoline state");
    }
    YkStatus s = invoke_vm_entry_ex(space, st, target->lm, target->func_idx, target->prepend_env, env, args, ret, NULL);
    if (s != YK_OK) {
        yk_panic(space, "VM trampoline call failed");
    }
}

/* AOT 成员入口转入 VM 版本拥有的接收者 */
static void vm_call_member(YkSpace* space, void* vm_state, void* version, uint64_t key_hash, uint64_t sig_hash, const char* name, void* args, void* ret) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    YkVmLoadedModule* lm = (YkVmLoadedModule*)version;
    uint32_t idx = 0u;
    if (st == NULL || lm == NULL || !vm_find_member(lm, UINT32_MAX, key_hash, sig_hash, &idx)) {
        vm_member_unavailable(space, name, NULL);
    }
    if (lm->forwarded != 0u) {
        vm_resolve_forwarded_func(lm, idx, &lm, &idx);
    }
    if (invoke_vm_entry_ex(space, st, lm, idx, 0u, NULL, args, ret, NULL) != YK_OK) {
        yk_panic(space, "VM member call failed");
    }
}

static void vm_call_vmethod(YkSpace* space, void* vm_state, void* vm_module, uint32_t vm_func_idx, void* args, void* ret) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    YkVmLoadedModule* lm = (YkVmLoadedModule*)vm_module;
    if (st == NULL || lm == NULL || lm->module == NULL || vm_func_idx >= lm->module->func_count) {
        yk_panic(space, "missing virtual dispatch target");
    }
    YkStatus s = invoke_vm_entry_ex(space, st, lm, vm_func_idx, 0u, NULL, args, ret, NULL);
    if (s != YK_OK) {
        yk_panic(space, "VM virtual method call failed");
    }
}

static YkStatus vm_call_main(YkSpace* space, void* vm_state, const char* module_name, int32_t* out_exit_code) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || module_name == NULL) {
        ykrt_space_set_error(space, "module is not loaded");
        return YK_ERR_NOT_FOUND;
    }
    YkVmLoadedModule* lm = NULL;
    for (uint32_t i = 0; i < st->module_count; ++i) {
        if (strcmp(st->modules[i]->module->name, module_name) == 0) {
            lm = st->modules[i];
            break;
        }
    }
    if (lm == NULL) {
        ykrt_space_set_error(space, "module is not loaded");
        return YK_ERR_NOT_FOUND;
    }
    if (lm->module->main_func_index < 0) {
        ykrt_space_set_error(space, "no entry point 'main'");
        return YK_ERR_NOT_FOUND;
    }
    return ykvm_invoke_entry(space, st, lm, (uint32_t)lm->module->main_func_index, NULL, NULL, out_exit_code);
}

static YkStatus vm_call_test_entry(YkSpace* space, void* vm_state, const char* module_name, const char* entry_symbol) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || module_name == NULL || entry_symbol == NULL) {
        ykrt_space_set_error(space, "module is not loaded");
        return YK_ERR_NOT_FOUND;
    }
    YkVmLoadedModule* lm = NULL;
    for (uint32_t i = 0u; i < st->module_count; ++i) {
        if (strcmp(st->modules[i]->module->name, module_name) == 0) {
            lm = st->modules[i];
            break;
        }
    }
    if (lm == NULL) {
        ykrt_space_format_error(space, "module '%s' is not loaded", module_name);
        return YK_ERR_NOT_FOUND;
    }
    for (uint32_t ti = 0u; ti < lm->module->test_entry_count; ++ti) {
        const YkVmTestEntry* te = &lm->module->test_entries[ti];
        if (te->symbol != NULL && strcmp(te->symbol, entry_symbol) == 0 && te->func_idx < lm->module->func_count) {
            return ykvm_invoke_entry(space, st, lm, te->func_idx, NULL, NULL, NULL);
        }
    }
    ykrt_space_format_error(space, "test entry '%s' not found in module '%s'", entry_symbol, module_name);
    return YK_ERR_NOT_FOUND;
}

static int vm_find_host_export_funcs(void* vm_state, const char* module_name, const YkHostExportFuncDesc** out_funcs, uint32_t* out_count) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || module_name == NULL) {
        return 0;
    }
    for (uint32_t i = 0u; i < st->module_count; ++i) {
        const YkVmModule* mod = st->modules[i]->module;
        if (strcmp(mod->name, module_name) == 0) {
            if (out_funcs != NULL) {
                *out_funcs = mod->host_funcs;
            }
            if (out_count != NULL) {
                *out_count = mod->host_func_count;
            }
            return 1;
        }
    }
    return 0;
}

static int vm_has_module(void* vm_state, const char* module_name) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || module_name == NULL) {
        return 0;
    }
    for (uint32_t i = 0u; i < st->module_count; ++i) {
        if (strcmp(st->modules[i]->module->name, module_name) == 0) {
            return 1;
        }
    }
    return 0;
}

static int vm_find_export_func(void* vm_state, const char* module_name, const char* symbol_key, uint64_t* out_sig_hash, void** out_vm_module, uint32_t* out_vm_func_idx) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || module_name == NULL || symbol_key == NULL) {
        return 0;
    }
    for (uint32_t i = 0u; i < st->module_count; ++i) {
        YkVmLoadedModule* lm = st->modules[i];
        if (strcmp(lm->module->name, module_name) != 0) {
            continue;
        }
        for (uint32_t ei = 0u; ei < lm->module->export_func_count; ++ei) {
            const YkVmExportFunc* ef = &lm->module->export_funcs[ei];
            if (ef->symbol_key != NULL && strcmp(ef->symbol_key, symbol_key) == 0) {
                if (out_sig_hash != NULL) {
                    *out_sig_hash = ef->sig_hash;
                }
                if (out_vm_module != NULL) {
                    *out_vm_module = lm;
                }
                if (out_vm_func_idx != NULL) {
                    *out_vm_func_idx = ef->func_idx;
                }
                return 1;
            }
        }
        return 0;
    }
    return 0;
}

static int vm_find_type_contract(void* vm_state, const char* module_name, const char* type_key, uint64_t* out_hash) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || module_name == NULL || type_key == NULL) {
        return 0;
    }
    for (uint32_t i = 0u; i < st->module_count; ++i) {
        const YkVmModule* mod = st->modules[i]->module;
        if (strcmp(mod->name, module_name) != 0) {
            continue;
        }
        for (uint32_t ci = 0u; ci < mod->export_type_contract_count; ++ci) {
            if (mod->export_type_contracts[ci].key != NULL && strcmp(mod->export_type_contracts[ci].key, type_key) == 0) {
                if (out_hash != NULL) {
                    *out_hash = mod->export_type_contracts[ci].hash;
                }
                return 1;
            }
        }
        return 0;
    }
    return 0;
}

static int vm_find_body_contract(void* vm_state, const char* module_name, const char* body_key, uint64_t* out_hash) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || module_name == NULL || body_key == NULL) {
        return 0;
    }
    for (uint32_t i = 0u; i < st->module_count; ++i) {
        const YkVmModule* mod = st->modules[i]->module;
        if (strcmp(mod->name, module_name) != 0) {
            continue;
        }
        for (uint32_t ci = 0u; ci < mod->export_body_contract_count; ++ci) {
            if (mod->export_body_contracts[ci].key != NULL && strcmp(mod->export_body_contracts[ci].key, body_key) == 0) {
                if (out_hash != NULL) {
                    *out_hash = mod->export_body_contracts[ci].hash;
                }
                return 1;
            }
        }
        return 0;
    }
    return 0;
}

static int vm_find_host_type_contract(void* vm_state, const char* module_name, const char* qualified_name, const YkTypeContractDesc** out_desc) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || module_name == NULL || qualified_name == NULL) {
        return 0;
    }
    for (uint32_t i = 0u; i < st->module_count; ++i) {
        const YkVmModule* mod = st->modules[i]->module;
        if (strcmp(mod->name, module_name) != 0) {
            continue;
        }
        for (uint32_t ti = 0u; ti < mod->host_type_count; ++ti) {
            if (mod->host_types[ti].qualified_name != NULL && strcmp(mod->host_types[ti].qualified_name, qualified_name) == 0) {
                if (out_desc != NULL) {
                    *out_desc = &mod->host_types[ti];
                }
                return 1;
            }
        }
        return 0;
    }
    return 0;
}

static int vm_find_any_host_type_contract(void* vm_state, const char* qualified_name, const char** out_module_name, const YkTypeContractDesc** out_desc) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || qualified_name == NULL) {
        return 0;
    }
    for (uint32_t i = 0u; i < st->module_count; ++i) {
        const YkVmModule* mod = st->modules[i]->module;
        for (uint32_t ti = 0u; ti < mod->host_type_count; ++ti) {
            if (mod->host_types[ti].qualified_name != NULL && strcmp(mod->host_types[ti].qualified_name, qualified_name) == 0) {
                if (out_module_name != NULL) {
                    *out_module_name = mod->name;
                }
                if (out_desc != NULL) {
                    *out_desc = &mod->host_types[ti];
                }
                return 1;
            }
        }
    }
    return 0;
}

static YkStatus vm_call_export_by_key(YkSpace* space, void* vm_state, const char* module_name, const char* symbol_key, void* args, void* ret) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || module_name == NULL || symbol_key == NULL) {
        ykrt_space_set_error(space, "module is not loaded");
        return YK_ERR_NOT_FOUND;
    }
    for (uint32_t i = 0u; i < st->module_count; ++i) {
        YkVmLoadedModule* lm = st->modules[i];
        if (strcmp(lm->module->name, module_name) != 0) {
            continue;
        }
        for (uint32_t ei = 0u; ei < lm->module->export_func_count; ++ei) {
            const YkVmExportFunc* ef = &lm->module->export_funcs[ei];
            if (ef->symbol_key != NULL && strcmp(ef->symbol_key, symbol_key) == 0) {
                return ykvm_invoke_entry(space, st, lm, ef->func_idx, args, ret, NULL);
            }
        }
        char msg[256];
        snprintf(msg, sizeof(msg), "exported entry '%s' not found in module '%s'", symbol_key, module_name);
        ykrt_space_set_error(space, msg);
        return YK_ERR_NOT_FOUND;
    }
    {
        char msg[256];
        snprintf(msg, sizeof(msg), "module '%s' is not loaded", module_name);
        ykrt_space_set_error(space, msg);
    }
    return YK_ERR_NOT_FOUND;
}

static int vm_find_value_array_desc(void* vm_state, const char* elem_type_sig, const YkTypeDesc** out_desc) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || elem_type_sig == NULL) {
        return 0;
    }
    const YkTypeDesc* fallback = NULL;
    for (uint32_t i = 0u; i < st->module_count; ++i) {
        const YkVmLoadedModule* lm = st->modules[i];
        if (lm == NULL || lm->failed != 0u || lm->module == NULL) {
            continue;
        }
        const YkVmModule* mod = lm->module;
        for (uint32_t vi = 0u; vi < mod->value_array_desc_count; ++vi) {
            const YkValueArrayDesc* vad = &mod->value_array_descs[vi];
            if (vad->elem_type_sig != NULL && vad->array_type_desc != NULL && strcmp(vad->elem_type_sig, elem_type_sig) == 0) {
                if (vad->array_type_desc->base_vtable != NULL || vad->array_type_desc->itable_count > 0u) {
                    if (out_desc != NULL) {
                        *out_desc = vad->array_type_desc;
                    }
                    return 1;
                }
                if (fallback == NULL) {
                    fallback = vad->array_type_desc;
                }
            }
        }
        for (uint32_t ti = 0u; ti < mod->host_type_count; ++ti) {
            const YkTypeContractDesc* ht = &mod->host_types[ti];
            if (ht->qualified_name != NULL && ht->array_type_desc != NULL && strcmp(ht->qualified_name, elem_type_sig) == 0) {
                if (ht->array_type_desc->base_vtable != NULL || ht->array_type_desc->itable_count > 0u) {
                    if (out_desc != NULL) {
                        *out_desc = ht->array_type_desc;
                    }
                    return 1;
                }
                if (fallback == NULL) {
                    fallback = ht->array_type_desc;
                }
            }
        }
    }
    if (fallback != NULL) {
        if (out_desc != NULL) {
            *out_desc = fallback;
        }
        return 1;
    }
    return 0;
}

/* ---- M6.4：安全点原子字节码热替换、全空间契约核验与存量对象/闭包原地迁移 ---- */

static uint32_t vm_retired_version_count(void* vm_state) {
    const YkVmSpaceState* st = (const YkVmSpaceState*)vm_state;
    return (st != NULL) ? st->retired_count : 0u;
}

void yk_vm_install(void) {
    YkVmHooks hooks = {0};
    hooks.destroy_space = vm_destroy_space;
    hooks.load_bytecode = vm_load_bytecode;
    hooks.has_module = vm_has_module;
    hooks.call_main = vm_call_main;
    hooks.call_test_entry = vm_call_test_entry;
    hooks.find_host_export_funcs = vm_find_host_export_funcs;
    hooks.scan_vm_roots = vm_scan_roots;
    hooks.get_frame_watermark = vm_get_frame_watermark;
    hooks.restore_frame_watermark = vm_restore_frame_watermark;
    hooks.invoke_trampoline = vm_invoke_trampoline;
    hooks.call_vm_vmethod = vm_call_vmethod;
    hooks.call_member = vm_call_member;
    hooks.find_export_func = vm_find_export_func;
    hooks.find_type_contract = vm_find_type_contract;
    hooks.find_body_contract = vm_find_body_contract;
    hooks.find_host_type_contract = vm_find_host_type_contract;
    hooks.find_any_host_type_contract = vm_find_any_host_type_contract;
    hooks.find_value_array_desc = vm_find_value_array_desc;
    hooks.call_export_by_key = vm_call_export_by_key;
    hooks.hot_replace_modules = ykvm_hot_replace_modules;
    hooks.retired_version_count = vm_retired_version_count;
    hooks.trace_retired_version = vm_trace_retired_version;
    hooks.release_unmarked_versions = vm_release_unmarked_versions;
    ykrt_register_vm(&hooks);
}
