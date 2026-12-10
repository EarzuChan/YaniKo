#include "core/vm_bridge.h"
#include "vm/ykb_internal.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

struct YkVmLoadedModule {
    YkVmModule* module;
    YkVmValue* globals;
    uint8_t* global_agg_mem;
    YkString** const_strings;
    YkNativeFn* natives;
    YkSingletonSlot* singletons;
    YkVmTrampolineTarget* closure_targets;
    uint8_t initializing;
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
    YkVmValue* reg_stack;
    size_t reg_cap;
    size_t reg_top;
    uint8_t* agg_stack;
    size_t agg_cap;
    size_t agg_top;
    YkVmFrameChunk** frame_chunks;
    uint32_t frame_chunk_count;
    uint32_t frame_chunk_cap;
    uint32_t frame_depth;
    YkVmExecFrame* exec_frame_top;
} YkVmSpaceState;

static size_t align_up_sz(size_t v, size_t a) {
    if (a <= 1u) {
        return v;
    }
    return (v + a - 1u) & ~(a - 1u);
}

static int is_agg_kind(YkTypeKind k) {
    return k == YK_TYPE_STRUCT || k == YK_TYPE_ARRAY || k == YK_TYPE_RANGE || k == YK_TYPE_ENUM || k == YK_TYPE_NULLABLE_VALUE;
}

static int is_ref_kind(YkTypeKind k) {
    return k == YK_TYPE_STRING || k == YK_TYPE_CLASS || k == YK_TYPE_INTERFACE || k == YK_TYPE_ANYREF || k == YK_TYPE_CLOSURE;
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
        new_cap *= 2u;
    }
    uint8_t* grown = (uint8_t*)realloc(st->agg_stack, new_cap);
    if (grown == NULL) {
        return 0;
    }
    memset(grown + st->agg_cap, 0, new_cap - st->agg_cap);
    st->agg_stack = grown;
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
    case YK_TYPE_CLOSURE:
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
                regs[a].ptr = lm->const_strings[idx];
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
            if (subop == YK_STY_AGG) {
                uint32_t tidx = mod->global_type_indices[gi];
                uint32_t sz = mod->types[tidx].desc.size;
                if (sz > 0) {
                    memcpy(st->agg_stack + regs[a].u64, lm->global_agg_mem + mod->global_agg_offsets[gi], sz);
                }
            } else {
                regs[a] = lm->globals[gi];
            }
            ++pc;
            break;
        }
        case YK_OP_STORE_GLOBAL: {
            uint32_t gi = yk_insn_u32(insn);
            if (subop == YK_STY_AGG) {
                uint32_t tidx = mod->global_type_indices[gi];
                uint32_t sz = mod->types[tidx].desc.size;
                if (sz > 0) {
                    memcpy(lm->global_agg_mem + mod->global_agg_offsets[gi], st->agg_stack + regs[a].u64, sz);
                }
            } else {
                lm->globals[gi] = regs[a];
            }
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
            YkSingletonSlot* sslot = &lm->singletons[sidx];
            if (sslot->state == YK_SINGLETON_READY) {
                regs[a].ptr = sslot->instance;
                ++pc;
                break;
            }
            if (sslot->state == YK_SINGLETON_FAILED || sslot->state == YK_SINGLETON_INITIALIZING) {
                ykrt_singleton_panic_state(space, sslot);
            }
            uint32_t init_idx = mod->singletons[sidx].init_func_idx;
            const YkVmFunction* callee = &mod->funcs[init_idx];
            size_t next_fp = ef->callee_top;
            size_t next_agg_base = ef->next_agg_base;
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
                    const YkTypeDesc* td = &mod->types[callee->local_type_indices[ri]].desc;
                    if (is_agg_kind(td->kind) && !(ri == 0 && callee->first_param_mut_ref)) {
                        st->reg_stack[next_fp + ri].u64 = (uint64_t)(next_agg_base + callee->reg_agg_offsets[ri]);
                    }
                }
            }
            ykrt_singleton_push_init(space, sslot);
            ef->pc = pc + 1u;
            ef = push_vm_frame(space, st, lm, init_idx, next_fp, next_agg_base, ef->callee_top, ef->next_agg_base, a, 0, 0u);
            ef->init_singleton_slot = sslot;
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
            const YkTypeDesc* td = (obj != NULL) ? ykrt_obj_type_desc((const YkObjHeader*)obj) : NULL;
            const YkVTableEntry* entry = (obj != NULL) ? yk_vtable_lookup((const YkObjHeader*)obj, YK_VSLOT_TO_STRING) : NULL;
            if (entry != NULL && entry->aot_fn != NULL) {
                YkString* res_str = NULL;
                entry->aot_fn(space, &obj, &res_str);
                regs = &st->reg_stack[fp];
                regs[a].ptr = res_str;
                ++pc;
            } else if (entry != NULL && entry->vm_func_idx != UINT32_MAX && td != NULL && td->vm_module != NULL) {
                YkVmLoadedModule* target_lm = (YkVmLoadedModule*)td->vm_module;
                const YkVmModule* target_mod = target_lm->module;
                const YkVmFunction* callee = &target_mod->funcs[entry->vm_func_idx];
                size_t next_fp = ef->callee_top;
                size_t next_agg_base = ef->next_agg_base;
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
            const YkTypeDesc* td = (obj != NULL) ? ykrt_obj_type_desc((const YkObjHeader*)obj) : NULL;
            const YkVTableEntry* entry = (obj != NULL) ? yk_vtable_lookup((const YkObjHeader*)obj, YK_VSLOT_HASH_CODE) : NULL;
            if (entry != NULL && entry->aot_fn != NULL) {
                int32_t res_h = 0;
                entry->aot_fn(space, &obj, &res_h);
                regs = &st->reg_stack[fp];
                regs[a].u64 = 0;
                regs[a].i32 = res_h;
                ++pc;
            } else if (entry != NULL && entry->vm_func_idx != UINT32_MAX && td != NULL && td->vm_module != NULL) {
                YkVmLoadedModule* target_lm = (YkVmLoadedModule*)td->vm_module;
                const YkVmModule* target_mod = target_lm->module;
                const YkVmFunction* callee = &target_mod->funcs[entry->vm_func_idx];
                size_t next_fp = ef->callee_top;
                size_t next_agg_base = ef->next_agg_base;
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
            if (ta == NULL || tb == NULL || ta->type_id != tb->type_id) {
                regs[a].u64 = 0;
                regs[a].b = 0u;
                ++pc;
                break;
            }
            const YkVTableEntry* entry = yk_vtable_lookup((const YkObjHeader*)oa, YK_VSLOT_EQUALS);
            if (entry != NULL && entry->aot_fn != NULL) {
                struct {
                    void* a;
                    void* b;
                } eq_args = {oa, ob};
                uint8_t eq_res = 0u;
                entry->aot_fn(space, &eq_args, &eq_res);
                regs = &st->reg_stack[fp];
                regs[a].u64 = 0;
                regs[a].b = eq_res;
                ++pc;
            } else if (entry != NULL && entry->vm_func_idx != UINT32_MAX && ta->vm_module != NULL) {
                YkVmLoadedModule* target_lm = (YkVmLoadedModule*)ta->vm_module;
                const YkVmModule* target_mod = target_lm->module;
                const YkVmFunction* callee = &target_mod->funcs[entry->vm_func_idx];
                size_t next_fp = ef->callee_top;
                size_t next_agg_base = ef->next_agg_base;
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
            uint32_t callee_idx = (uint32_t)c;
            const YkVmFunction* callee = &mod->funcs[callee_idx];
            if (callee->is_native) {
                _Alignas(16) uint8_t args_stack[256];
                size_t args_size = 0u;
                YkVmAlignedBuf args_buf = vm_prepare_c_args_buf(space, st, mod, callee->local_type_indices, callee->param_count, fp + b, args_stack, sizeof(args_stack), &args_size);
                const YkTypeDesc* rtd = &mod->types[callee->ret_type_idx].desc;
                _Alignas(16) uint8_t ret_stack[256];
                YkVmAlignedBuf ret_buf = vm_prepare_c_ret_buf(space, rtd, ret_stack, sizeof(ret_stack), &args_buf);

                yk_call_native(space, lm->natives[callee->native_index], args_size > 0u ? args_buf.ptr : NULL, ret_buf.ptr);

                vm_free_aligned_buf(&args_buf);
                vm_store_c_ret_buf(st, fp, a, rtd, &ret_buf);
                ++pc;
                break;
            }

            size_t next_fp = ef->callee_top;
            size_t next_agg_base = ef->next_agg_base;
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
                    const YkTypeDesc* td = &mod->types[callee->local_type_indices[ri]].desc;
                    if (is_agg_kind(td->kind) && !(ri == 0 && callee->first_param_mut_ref)) {
                        st->reg_stack[next_fp + ri].u64 = (uint64_t)(next_agg_base + callee->reg_agg_offsets[ri]);
                    }
                }
            }

            for (uint16_t pi = 0; pi < callee->param_count; ++pi) {
                uint32_t pty = callee->local_type_indices[pi];
                const YkTypeDesc* ptd = &mod->types[pty].desc;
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

            const YkTypeDesc* rtd = &mod->types[callee->ret_type_idx].desc;
            int callee_ret_agg = is_agg_kind(rtd->kind);
            size_t callee_ret_off = callee_ret_agg ? (size_t)st->reg_stack[fp + a].u64 : 0u;

            ef->pc = pc + 1u;
            ef = push_vm_frame(space, st, lm, callee_idx, next_fp, next_agg_base, ef->callee_top, ef->next_agg_base, a, callee_ret_agg, callee_ret_off);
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
            uint64_t slot_hash = st->reg_stack[fp + b + argc].u64;
            const YkTypeDesc* td = (recv != NULL) ? ykrt_obj_type_desc((const YkObjHeader*)recv) : NULL;
            const YkVTableEntry* entry = yk_vtable_lookup((const YkObjHeader*)recv, slot_hash);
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
                entry->aot_fn(space, args_size > 0u ? args_buf.ptr : NULL, ret_buf.ptr);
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
            size_t next_agg_base = ef->next_agg_base;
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
            regs[a].ptr = ykrt_vm_closure_new(space, env, vm_ctx, clo_param_count);
            regs = &st->reg_stack[fp];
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
            if (clo->vm_ctx != NULL) {
                const YkVmTrampolineTarget* target = (const YkVmTrampolineTarget*)clo->vm_ctx;
                YkVmLoadedModule* target_lm = target->lm;
                const YkVmModule* target_mod = target_lm->module;
                const YkVmFunction* callee = &target_mod->funcs[target->func_idx];
                size_t next_fp = ef->callee_top;
                size_t next_agg_base = ef->next_agg_base;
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
        default:
            ef->yk_frame.line = lookup_line(fn, pc);
            yk_panic(space, "illegal VM opcode");
        }
    }
}

static void vm_scan_roots(void* vm_state, YkRootVisitFn visitor, void* ctx) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || visitor == NULL) {
        return;
    }

    for (uint32_t mi = 0; mi < st->module_count; ++mi) {
        YkVmLoadedModule* lm = st->modules[mi];
        if (lm == NULL || lm->module == NULL) {
            continue;
        }
        const YkVmModule* mod = lm->module;
        for (uint32_t ci = 0; ci < mod->const_count; ++ci) {
            if (mod->consts[ci].kind == 1 && lm->const_strings != NULL && lm->const_strings[ci] != NULL) {
                visitor(ctx, lm->const_strings[ci]);
            }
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
                visitor(ctx, lm->globals[gi].ptr);
            } else if (is_agg_kind(td->kind) && lm->global_agg_mem != NULL) {
                const uint8_t* base = lm->global_agg_mem + mod->global_agg_offsets[gi];
                ykrt_gc_scan_value(base, td, visitor, ctx);
            }
        }
    }

    const YkVmExecFrame* ef = st->exec_frame_top;
    while (ef != NULL) {
        const YkVmModule* mod = ef->module;
        const YkVmFunction* fn = ef->fn;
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

static void vm_free_loaded_module(YkVmLoadedModule* lm) {
    if (lm == NULL) {
        return;
    }
    ykvm_free_module(lm->module);
    free(lm->globals);
    free(lm->global_agg_mem);
    free(lm->const_strings);
    free(lm->natives);
    free(lm->singletons);
    free(lm->closure_targets);
    free(lm);
}

static void vm_destroy_space(void* vm_state) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL) {
        return;
    }
    for (uint32_t i = 0; i < st->module_count; ++i) {
        vm_free_loaded_module(st->modules[i]);
    }
    free(st->modules);
    for (uint32_t i = 0; i < st->retired_count; ++i) {
        vm_free_loaded_module(st->retired_modules[i]);
    }
    free(st->retired_modules);
    for (uint32_t i = 0; i < st->frame_chunk_count; ++i) {
        free(st->frame_chunks[i]);
    }
    free(st->frame_chunks);
    free(st->reg_stack);
    free(st->agg_stack);
    free(st);
}

static void vm_retire_loaded_module(YkVmSpaceState* st, YkVmLoadedModule* lm) {
    if (st == NULL || lm == NULL) {
        return;
    }
    lm->initializing = 0u;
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
        /* 若初始化途中已分配本模块类实例，推迟到销毁空间时（GC 堆清空后）释放 YkTypeDesc，避免后续 GC 清扫 UAF */
        vm_retire_loaded_module(st, lm);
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
    } else {
        st->exec_frame_top = target;
        st->frame_depth = target->chunk_idx * YKVM_FRAME_CHUNK_CAP + target->slot_idx + 1u;
        st->reg_top = target->callee_top;
        st->agg_top = target->next_agg_base;
    }
    vm_rollback_initializing_modules(st);
}

static YkStatus invoke_vm_entry(YkSpace* space, YkVmSpaceState* st, YkVmLoadedModule* lm, uint32_t fn_idx, void* args, void* ret, int32_t* out_int_ret);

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

    YkNativeFn* natives = NULL;
    if (mod->native_count > 0) {
        natives = (YkNativeFn*)calloc(mod->native_count, sizeof(YkNativeFn));
        if (natives == NULL) {
            ykvm_free_module(mod);
            return YK_ERR_OOM;
        }
        for (uint32_t ni = 0; ni < mod->native_count; ++ni) {
            const char* nname = mod->native_names[ni];
            YkNativeFn fn = yk_space_resolve_native(space, nname);
            if (fn == NULL) {
                char msg[256];
                snprintf(msg, sizeof(msg), "missing native function '%s'", nname != NULL ? nname : "<null>");
                ykrt_space_set_error(space, msg);
                free(natives);
                ykvm_free_module(mod);
                return YK_ERR_NOT_FOUND;
            }
            natives[ni] = fn;
        }
    }

    st = (YkVmSpaceState*)(*vm_state_slot);
    if (st == NULL) {
        st = (YkVmSpaceState*)calloc(1, sizeof(YkVmSpaceState));
        if (st == NULL) {
            free(natives);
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
            free(natives);
            ykvm_free_module(mod);
            ykrt_space_set_error(space, "out of memory expanding VM module list");
            return YK_ERR_OOM;
        }
        st->modules = grown;
        st->module_cap = new_cap;
    }

    YkVmLoadedModule* lm = (YkVmLoadedModule*)calloc(1, sizeof(YkVmLoadedModule));
    if (lm == NULL) {
        free(natives);
        ykvm_free_module(mod);
        return YK_ERR_OOM;
    }

    YkVmValue* globals = NULL;
    if (mod->global_count > 0) {
        globals = (YkVmValue*)calloc(mod->global_count, sizeof(YkVmValue));
        if (globals == NULL) {
            free(lm);
            free(natives);
            ykvm_free_module(mod);
            return YK_ERR_OOM;
        }
    }
    uint8_t* global_agg_mem = NULL;
    if (mod->global_agg_size > 0) {
        global_agg_mem = (uint8_t*)calloc(1, mod->global_agg_size);
        if (global_agg_mem == NULL) {
            free(globals);
            free(lm);
            free(natives);
            ykvm_free_module(mod);
            return YK_ERR_OOM;
        }
    }
    YkString** const_strings = NULL;
    if (mod->const_count > 0) {
        const_strings = (YkString**)calloc(mod->const_count, sizeof(YkString*));
        if (const_strings == NULL) {
            free(global_agg_mem);
            free(globals);
            free(lm);
            free(natives);
            ykvm_free_module(mod);
            return YK_ERR_OOM;
        }
    }
    YkSingletonSlot* singletons = NULL;
    if (mod->singleton_count > 0) {
        singletons = (YkSingletonSlot*)calloc(mod->singleton_count, sizeof(YkSingletonSlot));
        if (singletons == NULL) {
            free(const_strings);
            free(global_agg_mem);
            free(globals);
            free(lm);
            free(natives);
            ykvm_free_module(mod);
            return YK_ERR_OOM;
        }
        for (uint32_t si = 0; si < mod->singleton_count; ++si) {
            singletons[si].name = mod->singletons[si].name;
            singletons[si].state = YK_SINGLETON_UNINIT;
        }
    }

    lm->module = mod;
    lm->globals = globals;
    lm->global_agg_mem = global_agg_mem;
    lm->const_strings = const_strings;
    lm->natives = natives;
    lm->singletons = singletons;
    if (mod->func_count > 0) {
        lm->closure_targets = (YkVmTrampolineTarget*)calloc(mod->func_count, sizeof(YkVmTrampolineTarget));
        if (lm->closure_targets == NULL) {
            vm_free_loaded_module(lm);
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
            const_strings[ci] = yk_string_new(space, mod->consts[ci].str_val, mod->consts[ci].str_len);
        }
    }

    if (out_module_name != NULL && out_name_cap > 0) {
        snprintf(out_module_name, out_name_cap, "%s", mod->name);
    }

    if (mod->init_func_index >= 0) {
        YkStatus init_st = invoke_vm_entry(space, st, lm, (uint32_t)mod->init_func_index, NULL, NULL, NULL);
        if (init_st != YK_OK) {
            vm_rollback_initializing_modules(st);
            return init_st;
        }
    }

    lm->initializing = 0u;
    return YK_OK;
}

static YkStatus invoke_vm_entry_ex(YkSpace* space, YkVmSpaceState* st, YkVmLoadedModule* lm, uint32_t fn_idx, uint8_t prepend_env, void* env, const void* args, void* ret, int32_t* out_int_ret) {
    const YkVmModule* mod = lm->module;
    const YkVmFunction* fn = &mod->funcs[fn_idx];
    const YkTypeDesc* rtd = &mod->types[fn->ret_type_idx].desc;
    int ret_agg = is_agg_kind(rtd->kind);
    size_t ret_reserve = ret_agg ? (rtd->size > 0 ? align_up_sz(rtd->size, 8u) : 8u) : 0u;

    size_t base_fp = st->reg_top;
    size_t base_agg = st->agg_top;
    if (!ensure_reg_stack(st, base_fp + fn->reg_count) || !ensure_agg_stack(st, base_agg + fn->agg_frame_size + ret_reserve)) {
        return YK_ERR_OOM;
    }
    if (fn->reg_count > 0) {
        memset(&st->reg_stack[base_fp], 0, sizeof(YkVmValue) * fn->reg_count);
    }
    if (fn->agg_frame_size + ret_reserve > 0) {
        memset(st->agg_stack + base_agg, 0, fn->agg_frame_size + ret_reserve);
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
    if (fn->param_count > start_pi) {
        if (args == NULL) {
            st->agg_top = base_agg;
            ykrt_space_set_error(space, "missing arguments for function call");
            return YK_ERR_INVALID_ARG;
        }
        size_t off = 0;
        for (uint16_t pi = start_pi; pi < fn->param_count; ++pi) {
            const YkTypeDesc* ptd = &mod->types[fn->local_type_indices[pi]].desc;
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

    size_t ret_agg_off = ret_agg ? (base_agg + fn->agg_frame_size) : 0u;
    size_t saved_agg_top = base_agg;
    YkVmExecFrame* stop_frame = st->exec_frame_top;
    push_vm_frame(space, st, lm, fn_idx, base_fp, base_agg + ret_reserve, base_fp, saved_agg_top + ret_reserve, 0u, ret_agg, ret_agg_off);
    YkVmValue rval = run_vm_loop(space, st, stop_frame);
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

static YkStatus invoke_vm_entry(YkSpace* space, YkVmSpaceState* st, YkVmLoadedModule* lm, uint32_t fn_idx, void* args, void* ret, int32_t* out_int_ret) {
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
    return invoke_vm_entry(space, st, lm, (uint32_t)lm->module->main_func_index, NULL, NULL, out_exit_code);
}

static YkStatus vm_call_func(YkSpace* space, void* vm_state, const char* module_name, const char* func_name, void* args, void* ret) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || module_name == NULL || func_name == NULL) {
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
    for (uint32_t fi = 0; fi < lm->module->func_count; ++fi) {
        const YkVmFunction* fn = &lm->module->funcs[fi];
        if (!fn->is_native && (int32_t)fi != lm->module->init_func_index && strcmp(fn->name, func_name) == 0) {
            return invoke_vm_entry(space, st, lm, fi, args, ret, NULL);
        }
    }
    ykrt_space_set_error(space, "function not found");
    return YK_ERR_NOT_FOUND;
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

void yk_vm_install(void) {
    YkVmHooks hooks;
    hooks.destroy_space = vm_destroy_space;
    hooks.load_bytecode = vm_load_bytecode;
    hooks.has_module = vm_has_module;
    hooks.call_main = vm_call_main;
    hooks.call_func = vm_call_func;
    hooks.scan_vm_roots = vm_scan_roots;
    hooks.get_frame_watermark = vm_get_frame_watermark;
    hooks.restore_frame_watermark = vm_restore_frame_watermark;
    hooks.invoke_trampoline = vm_invoke_trampoline;
    hooks.call_vm_vmethod = vm_call_vmethod;
    ykrt_register_vm(&hooks);
}
