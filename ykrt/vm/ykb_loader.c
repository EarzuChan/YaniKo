#include "vm/ykb_internal.h"
#include "core/coro.h"
#include "core/concrete.h"
#include "core/type_sig.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct YkByteReader {
    const uint8_t* data;
    size_t size;
    size_t pos;
} YkByteReader;

static int read_bytes(YkByteReader* r, void* out, size_t n) {
    if (n > r->size - r->pos) {
        return 0;
    }
    if (n > 0) {
        memcpy(out, r->data + r->pos, n);
        r->pos += n;
    }
    return 1;
}

static int read_u8(YkByteReader* r, uint8_t* out) {
    return read_bytes(r, out, 1u);
}

static int read_u16(YkByteReader* r, uint16_t* out) {
    uint8_t buf[2];
    if (!read_bytes(r, buf, 2u)) {
        return 0;
    }
    *out = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8u);
    return 1;
}

static int read_u32(YkByteReader* r, uint32_t* out) {
    uint8_t buf[4];
    if (!read_bytes(r, buf, 4u)) {
        return 0;
    }
    *out = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8u) | ((uint32_t)buf[2] << 16u) | ((uint32_t)buf[3] << 24u);
    return 1;
}

static int read_i32(YkByteReader* r, int32_t* out) {
    uint32_t u = 0;
    if (!read_u32(r, &u)) {
        return 0;
    }
    *out = (int32_t)u;
    return 1;
}

static int read_u64(YkByteReader* r, uint64_t* out) {
    uint8_t buf[8];
    if (!read_bytes(r, buf, 8u)) {
        return 0;
    }
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= ((uint64_t)buf[i] << (unsigned)(i * 8));
    }
    *out = v;
    return 1;
}

static int is_valid_utf8_bytes(const uint8_t* bytes, uint32_t len, int allow_nul) {
    uint32_t pos = 0u;
    while (pos < len) {
        uint8_t b0 = bytes[pos];
        if (b0 == 0u && !allow_nul) {
            return 0;
        }
        if (b0 <= 0x7Fu) {
            pos += 1u;
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (pos + 1u >= len) {
                return 0;
            }
            uint8_t b1 = bytes[pos + 1u];
            if (b1 < 0x80u || b1 > 0xBFu) {
                return 0;
            }
            pos += 2u;
            continue;
        }
        if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (pos + 2u >= len) {
                return 0;
            }
            uint8_t b1 = bytes[pos + 1u];
            uint8_t b2 = bytes[pos + 2u];
            int b1_ok = (b0 == 0xE0u) ? (b1 >= 0xA0u && b1 <= 0xBFu) : ((b0 == 0xEDu) ? (b1 >= 0x80u && b1 <= 0x9Fu) : (b1 >= 0x80u && b1 <= 0xBFu));
            if (!b1_ok || b2 < 0x80u || b2 > 0xBFu) {
                return 0;
            }
            pos += 3u;
            continue;
        }
        if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (pos + 3u >= len) {
                return 0;
            }
            uint8_t b1 = bytes[pos + 1u];
            uint8_t b2 = bytes[pos + 2u];
            uint8_t b3 = bytes[pos + 3u];
            int b1_ok = (b0 == 0xF0u) ? (b1 >= 0x90u && b1 <= 0xBFu) : ((b0 == 0xF4u) ? (b1 >= 0x80u && b1 <= 0x8Fu) : (b1 >= 0x80u && b1 <= 0xBFu));
            if (!b1_ok || b2 < 0x80u || b2 > 0xBFu || b3 < 0x80u || b3 > 0xBFu) {
                return 0;
            }
            pos += 4u;
            continue;
        }
        return 0;
    }
    return 1;
}

static char* read_string_ex(YkByteReader* r, uint32_t len, int allow_nul) {
    if (len > r->size - r->pos || len > (16u * 1024u * 1024u)) {
        return NULL;
    }
    if (!is_valid_utf8_bytes(r->data + r->pos, len, allow_nul)) {
        return NULL;
    }
    char* s = (char*)malloc((size_t)len + 1u);
    if (s == NULL) {
        return NULL;
    }
    if (!read_bytes(r, s, len)) {
        free(s);
        return NULL;
    }
    s[len] = '\0';
    return s;
}

static char* read_string(YkByteReader* r, uint32_t len) {
    return read_string_ex(r, len, 0);
}

static int read_str(YkByteReader* r, char** out_str, uint32_t* out_len) {
    uint32_t len = 0u;
    if (!read_u32(r, &len)) {
        return 0;
    }
    char* s = read_string(r, len);
    if (s == NULL) {
        return 0;
    }
    *out_str = s;
    if (out_len != NULL) {
        *out_len = len;
    }
    return 1;
}

static int is_pow2_align(uint32_t align, uint32_t max_align) {
    return align >= 1u && align <= max_align && (align & (align - 1u)) == 0u;
}

static int read_cstr_opt(YkByteReader* r, const char** out_str, int allow_empty_as_null) {
    char* s = NULL;
    uint32_t len = 0u;
    if (!read_str(r, &s, &len)) {
        return 0;
    }
    if (allow_empty_as_null && len == 0u) {
        free(s);
        *out_str = NULL;
        return 1;
    }
    *out_str = s;
    return 1;
}

static int read_field_contract_desc(YkByteReader* r, YkTypeFieldContractDesc* out_field) {
    if (!read_cstr_opt(r, &out_field->name, 0) || out_field->name[0] == '\0' || !read_cstr_opt(r, &out_field->type_sig, 0) || out_field->type_sig[0] == '\0' || !read_u32(r, &out_field->offset) || !read_u32(r, &out_field->size) ||
        !read_u32(r, &out_field->align) || !is_pow2_align(out_field->align, 4096u) || !read_u8(r, &out_field->is_mutable) || out_field->is_mutable > 1u) {
        return 0;
    }
    return 1;
}

static void free_field_contract_array(const YkTypeFieldContractDesc* fields, uint32_t count) {
    if (fields == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < count; ++i) {
        free((void*)fields[i].name);
        free((void*)fields[i].type_sig);
    }
    free((void*)fields);
}

static size_t align_up_sz(size_t v, size_t a) {
    if (a <= 1u) {
        return v;
    }
    return (v + a - 1u) & ~(a - 1u);
}

static int is_agg_type_kind(YkTypeKind kind) {
    return kind == YK_TYPE_STRUCT || kind == YK_TYPE_ARRAY || kind == YK_TYPE_RANGE || kind == YK_TYPE_ENUM || kind == YK_TYPE_NULLABLE_VALUE;
}

static int reg_is_agg_with_min_size(const YkVmFunction* fn, const YkVmModule* mod, uint16_t reg, uint32_t min_size) {
    if (reg >= fn->reg_count) {
        return 0;
    }
    uint32_t tidx = fn->local_type_indices[reg];
    if (tidx >= mod->type_count) {
        return 0;
    }
    const YkTypeDesc* td = &mod->types[tidx].desc;
    if (!is_agg_type_kind(td->kind)) {
        return 0;
    }
    uint32_t cap = td->size > 0u ? td->size : 1u;
    return cap >= min_size;
}

static int valid_context_slot(const YkVmFunction* fn, const YkVmModule* mod, uint16_t reg) {
    if (reg >= fn->reg_count || fn->local_type_indices[reg] >= mod->type_count)
        return 0;
    const YkTypeDesc* td = &mod->types[fn->local_type_indices[reg]].desc;
    return ykvm_is_type_witness(td);
}

/* 直调、导入、虚调用和闭包调用共用同一个边界检查。只有引用可以在具体类型与擦除槽之间转换 */
static int validate_call_boundary(const YkVmFunction* fn, const YkVmModule* mod, uint32_t pc, int suspends, uint32_t ret_type) {
    int has_checkpoint = ykvm_is_call_checkpoint(fn, pc + 1u);
    if (!suspends)
        return !has_checkpoint;
    if (!has_checkpoint || ret_type >= mod->type_count)
        return 0;
    uint32_t id = yk_insn_u32(fn->insns[pc + 1u]);
    if (!id || id > fn->coro->state_count)
        return 0;
    uint32_t dst = fn->coro->states[id - 1u].result_local;
    const YkTypeDesc* value = &mod->types[ret_type].desc;
    if (dst == UINT32_MAX)
        return value->kind == YK_TYPE_UNIT;
    if (yk_insn_a(fn->insns[pc]) != dst)
        return 0;
    const YkTypeDesc* slot = &mod->types[fn->local_type_indices[dst]].desc;
    if (slot->size != value->size || slot->align != value->align)
        return 0;
    if (ykrt_is_ref_kind(value->kind))
        return ykrt_is_ref_kind(slot->kind);
    return slot->kind == value->kind && slot->type_id == value->type_id;
}

static int validate_checkpoint(const YkVmFunction* fn, uint32_t pc) {
    uint64_t inst = fn->insns[pc];
    uint32_t state = yk_insn_u32(inst);
    if (!fn->coro || !state || state > fn->coro->state_count)
        return 0;
    YkVmCoroState* s = &fn->coro->states[state - 1u];
    if (s->checkpoint_pc != UINT32_MAX || s->resume_pc == pc || s->cancel_pc == pc)
        return 0;
    s->checkpoint_pc = pc;
    if (!pc || yk_insn_a(inst) || yk_insn_subop(inst))
        return 0;
    s->desc.line = lookup_line(fn, pc - 1u);
    uint8_t op = yk_insn_op(fn->insns[pc - 1u]);
    return op == YK_OP_CALL || op == YK_OP_CALL_IMPORT || op == YK_OP_VCALL || op == YK_OP_CALL_CLOSURE;
}

static int validate_function(const YkVmFunction* fn, const YkVmModule* mod, char* err, size_t err_cap) {
    if (fn->is_native && fn->is_external) {
        snprintf(err, err_cap, "invalid bytecode: function '%s' cannot be both native and external", fn->name);
        return 0;
    }
    if (fn->is_native) {
        if (fn->native_index >= mod->native_count || fn->insn_count != 0u || fn->ret_type_idx >= mod->type_count || fn->param_count > fn->reg_count || mod->natives[fn->native_index].is_val ||
            mod->natives[fn->native_index].param_count != fn->param_count || mod->natives[fn->native_index].is_suspend != (fn->coro != NULL)) {
            snprintf(err, err_cap, "invalid bytecode: bad native descriptor in '%s'", fn->name);
            return 0;
        }
        return 1;
    }
    if (fn->is_external) {
        if (fn->external_index >= mod->external_count || fn->insn_count != 0u || fn->param_count > 24u || fn->ret_type_idx >= mod->type_count || fn->param_count > fn->reg_count) {
            snprintf(err, err_cap, "invalid bytecode: bad external descriptor in '%s'", fn->name);
            return 0;
        }
        return 1;
    }
    if (fn->param_count > fn->reg_count) {
        snprintf(err, err_cap, "invalid bytecode: param_count exceeds reg_count in '%s'", fn->name);
        return 0;
    }
    if (fn->file_index >= mod->file_count) {
        snprintf(err, err_cap, "invalid bytecode: file_index out of range in '%s'", fn->name);
        return 0;
    }
    if (fn->ret_type_idx >= mod->type_count) {
        snprintf(err, err_cap, "invalid bytecode: return type out of range in '%s'", fn->name);
        return 0;
    }
    if (fn->first_param_mut_ref > 1u || (fn->first_param_mut_ref != 0u && (fn->param_count == 0u || !is_agg_type_kind(mod->types[fn->local_type_indices[0]].desc.kind)))) {
        snprintf(err, err_cap, "invalid bytecode: invalid mutating receiver metadata in '%s'", fn->name);
        return 0;
    }
    for (uint16_t r = 0; r < fn->reg_count; ++r) {
        if (fn->local_type_indices[r] >= mod->type_count) {
            snprintf(err, err_cap, "invalid bytecode: local type index out of range in '%s'", fn->name);
            return 0;
        }
    }
    for (uint32_t li = 0u; li < fn->line_count; ++li) {
        if (fn->lines[li].pc >= fn->insn_count) {
            snprintf(err, err_cap, "invalid bytecode: line table PC out of range in '%s'", fn->name);
            return 0;
        }
    }

    for (uint32_t pc = 0; pc < fn->insn_count; ++pc) {
        uint64_t insn = fn->insns[pc];
        uint8_t op = yk_insn_op(insn);
        uint8_t subop = yk_insn_subop(insn);
        uint16_t a = yk_insn_a(insn);
        uint16_t b = yk_insn_b(insn);
        uint16_t c = yk_insn_c(insn);
        uint32_t u32 = yk_insn_u32(insn);

        switch (op) {
        case YK_OP_CORO_CHECK:
            if (!validate_checkpoint(fn, pc)) {
                snprintf(err, err_cap, "invalid bytecode: malformed suspension point in '%s'", fn->name);
                return 0;
            }
            break;
        case YK_OP_CORO_CANCEL:
            if (!fn->coro || !fn->coro->state_count) {
                snprintf(err, err_cap, "invalid bytecode: cancellation outside coroutine in '%s'", fn->name);
                return 0;
            }
            break;
        case YK_OP_NOP:
        case YK_OP_RET_VOID:
        case YK_OP_PANIC_NULL_ASSERT:
        case YK_OP_CTOR_LEAVE:
            break;
        case YK_OP_OBJ_GUARD: {
            YkTypeKind gk = (a < fn->reg_count) ? mod->types[fn->local_type_indices[a]].desc.kind : YK_TYPE_UNIT;
            if (a >= fn->reg_count || (gk != YK_TYPE_CLASS && gk != YK_TYPE_INTERFACE && gk != YK_TYPE_ANYREF) || (subop != (uint8_t)YK_OBJ_GUARD_MEMBER && subop != (uint8_t)YK_OBJ_GUARD_FIELD) ||
                (u32 != YK_OBJ_GUARD_NO_LABEL && (u32 >= mod->const_count || mod->consts[u32].kind != 2u))) {
                snprintf(err, err_cap, "invalid bytecode: obj_guard operand out of range");
                return 0;
            }
            break;
        }
        case YK_OP_CTOR_ENTER:
            if (a >= fn->reg_count || mod->types[fn->local_type_indices[a]].desc.kind != YK_TYPE_CLASS) {
                snprintf(err, err_cap, "invalid bytecode: ctor_enter register invalid");
                return 0;
            }
            break;
        case YK_OP_CONST_IMM32:
        case YK_OP_BOUNDS_CHECK:
        case YK_OP_PANIC_STR:
            if (a >= fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: register out of range");
                return 0;
            }
            break;
        case YK_OP_RET: {
            if (a >= fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: return register out of range");
                return 0;
            }
            const YkTypeDesc* rtd = &mod->types[fn->ret_type_idx].desc;
            if (is_agg_type_kind(rtd->kind) && !reg_is_agg_with_min_size(fn, mod, a, rtd->size)) {
                snprintf(err, err_cap, "invalid bytecode: aggregate return register type mismatch");
                return 0;
            }
            break;
        }
        case YK_OP_NULLABLE_SET_NULL: {
            if (a >= fn->reg_count || mod->types[fn->local_type_indices[a]].desc.kind != YK_TYPE_NULLABLE_VALUE) {
                snprintf(err, err_cap, "invalid bytecode: nullable_set_null register invalid");
                return 0;
            }
            break;
        }
        case YK_OP_ENUM_SET_TAG: {
            if (a >= fn->reg_count || mod->types[fn->local_type_indices[a]].desc.kind != YK_TYPE_ENUM || mod->types[fn->local_type_indices[a]].desc.size < sizeof(uint32_t)) {
                snprintf(err, err_cap, "invalid bytecode: enum_set_tag register invalid");
                return 0;
            }
            break;
        }
        case YK_OP_PANIC_CAST_NULL:
        case YK_OP_PANIC_LATEINIT:
            if (u32 >= mod->const_count || mod->consts[u32].kind != 1u) {
                snprintf(err, err_cap, "invalid bytecode: panic string const index out of range");
                return 0;
            }
            break;
        case YK_OP_CONST_POOL:
            if (a >= fn->reg_count || u32 >= mod->const_count || subop > 1u || mod->consts[u32].kind != subop) {
                snprintf(err, err_cap, "invalid bytecode: constant pool index or kind mismatch");
                return 0;
            }
            break;
        case YK_OP_ZERO_AGG:
            if (a >= fn->reg_count || u32 >= mod->type_count || !reg_is_agg_with_min_size(fn, mod, a, mod->types[u32].desc.size)) {
                snprintf(err, err_cap, "invalid bytecode: zero_agg register or type out of range");
                return 0;
            }
            break;
        case YK_OP_CLASS_ALLOC_CONTEXT:
            if (subop != 0u || a >= fn->reg_count || b >= mod->type_count || mod->types[b].desc.kind != YK_TYPE_CLASS || mod->types[b].desc.heap_size < sizeof(YkObjHeader) || !valid_context_slot(fn, mod, c)) {
                snprintf(err, err_cap, "invalid bytecode: invalid class allocation context");
                return 0;
            }
            break;
        case YK_OP_CLASS_ALLOC:
            if (a >= fn->reg_count || u32 >= mod->type_count || mod->types[u32].desc.kind != YK_TYPE_CLASS || mod->types[u32].desc.heap_size < sizeof(YkObjHeader)) {
                snprintf(err, err_cap, "invalid bytecode: class_alloc register or type out of range");
                return 0;
            }
            break;
        case YK_OP_GET_SINGLETON:
            if (a >= fn->reg_count || u32 >= mod->singleton_count) {
                snprintf(err, err_cap, "invalid bytecode: get_singleton register or index out of range");
                return 0;
            }
            break;
        case YK_OP_LOAD_GLOBAL: {
            if (a >= fn->reg_count || u32 >= mod->global_count || subop > (uint8_t)YK_STY_REF) {
                snprintf(err, err_cap, "invalid bytecode: load_global index or register out of range");
                return 0;
            }
            const YkTypeDesc* gtd = &mod->types[mod->global_type_indices[u32]].desc;
            if (subop == (uint8_t)YK_STY_AGG && (!is_agg_type_kind(gtd->kind) || !reg_is_agg_with_min_size(fn, mod, a, gtd->size))) {
                snprintf(err, err_cap, "invalid bytecode: load_global aggregate layout mismatch");
                return 0;
            }
            break;
        }
        case YK_OP_STORE_GLOBAL: {
            uint8_t rsub = (uint8_t)(subop & 0x7Fu);
            if (a >= fn->reg_count || u32 >= mod->global_count || rsub > (uint8_t)YK_STY_REF) {
                snprintf(err, err_cap, "invalid bytecode: store_global index or register out of range");
                return 0;
            }
            const YkTypeDesc* gtd = &mod->types[mod->global_type_indices[u32]].desc;
            if (rsub == (uint8_t)YK_STY_AGG && (!is_agg_type_kind(gtd->kind) || !reg_is_agg_with_min_size(fn, mod, a, gtd->size))) {
                snprintf(err, err_cap, "invalid bytecode: store_global aggregate layout mismatch");
                return 0;
            }
            break;
        }
        case YK_OP_GLOBAL_BEGIN_INIT:
        case YK_OP_GLOBAL_FINISH_INIT:
            if (u32 >= mod->global_count) {
                snprintf(err, err_cap, "invalid bytecode: global readiness index out of range");
                return 0;
            }
            break;
        case YK_OP_GLOBAL_IS_READY:
            if (a >= fn->reg_count || u32 >= mod->global_count) {
                snprintf(err, err_cap, "invalid bytecode: global_is_ready index or register out of range");
                return 0;
            }
            break;
        case YK_OP_CALLBACK_ALLOC:
            if (a >= fn->reg_count || b >= fn->reg_count || c >= mod->callback_sig_count) {
                snprintf(err, err_cap, "invalid bytecode: callback_alloc register or signature index out of range");
                return 0;
            }
            break;
        case YK_OP_MOV: {
            if (a >= fn->reg_count || b >= fn->reg_count || subop > (uint8_t)YK_STY_REF) {
                snprintf(err, err_cap, "invalid bytecode: mov register or subtype out of range");
                return 0;
            }
            if (subop == (uint8_t)YK_STY_AGG) {
                if (c >= mod->type_count || !reg_is_agg_with_min_size(fn, mod, a, mod->types[c].desc.size) || !reg_is_agg_with_min_size(fn, mod, b, mod->types[c].desc.size)) {
                    snprintf(err, err_cap, "invalid bytecode: aggregate mov type index or register size out of range");
                    return 0;
                }
            }
            break;
        }
        case YK_OP_NUM_CAST:
            if (a >= fn->reg_count || b >= fn->reg_count || subop > (uint8_t)YK_STY_REF || c > (uint16_t)YK_STY_REF) {
                snprintf(err, err_cap, "invalid bytecode: num_cast register or subtype out of range");
                return 0;
            }
            break;
        case YK_OP_NULLABLE_GET_HAS:
            if (a >= fn->reg_count || b >= fn->reg_count || mod->types[fn->local_type_indices[b]].desc.kind != YK_TYPE_NULLABLE_VALUE) {
                snprintf(err, err_cap, "invalid bytecode: nullable_get_has operand invalid");
                return 0;
            }
            break;
        case YK_OP_NULLABLE_GET_VAL: {
            if (a >= fn->reg_count || b >= fn->reg_count || subop > (uint8_t)YK_STY_REF || mod->types[fn->local_type_indices[b]].desc.kind != YK_TYPE_NULLABLE_VALUE) {
                snprintf(err, err_cap, "invalid bytecode: nullable_get_val operand invalid");
                return 0;
            }
            if (subop == (uint8_t)YK_STY_AGG) {
                uint32_t vsz = mod->types[fn->local_type_indices[a]].desc.size;
                if (!reg_is_agg_with_min_size(fn, mod, a, vsz) || vsz > mod->types[fn->local_type_indices[b]].desc.size) {
                    snprintf(err, err_cap, "invalid bytecode: nullable_get_val aggregate size mismatch");
                    return 0;
                }
            }
            break;
        }
        case YK_OP_NULLABLE_SET_VAL: {
            if (a >= fn->reg_count || b >= fn->reg_count || subop > (uint8_t)YK_STY_REF || mod->types[fn->local_type_indices[a]].desc.kind != YK_TYPE_NULLABLE_VALUE) {
                snprintf(err, err_cap, "invalid bytecode: nullable_set_val operand invalid");
                return 0;
            }
            if (subop == (uint8_t)YK_STY_AGG) {
                uint32_t vsz = mod->types[fn->local_type_indices[b]].desc.size;
                if (!reg_is_agg_with_min_size(fn, mod, b, vsz) || vsz > mod->types[fn->local_type_indices[a]].desc.size) {
                    snprintf(err, err_cap, "invalid bytecode: nullable_set_val aggregate size mismatch");
                    return 0;
                }
            }
            break;
        }
        case YK_OP_ENUM_GET_TAG:
            if (a >= fn->reg_count || b >= fn->reg_count || mod->types[fn->local_type_indices[b]].desc.kind != YK_TYPE_ENUM || mod->types[fn->local_type_indices[b]].desc.size < sizeof(uint32_t)) {
                snprintf(err, err_cap, "invalid bytecode: enum_get_tag operand invalid");
                return 0;
            }
            break;
        case YK_OP_RANGE_FIELD:
            if (a >= fn->reg_count || b >= fn->reg_count || subop > 4u || mod->types[fn->local_type_indices[b]].desc.kind != YK_TYPE_RANGE) {
                snprintf(err, err_cap, "invalid bytecode: range_field operand invalid");
                return 0;
            }
            break;
        case YK_OP_MOV_PTR:
        case YK_OP_NEG:
        case YK_OP_NOT:
        case YK_OP_INV:
        case YK_OP_CHAR_FROM_INT:
        case YK_OP_CHAR_CODE:
        case YK_OP_STR_LEN:
        case YK_OP_STR_HASH:
        case YK_OP_STR_TRIM_INDENT:
        case YK_OP_RAW_ARRAY_LEN:
        case YK_OP_FMT_SCALAR:
        case YK_OP_HASH_SCALAR:
        case YK_OP_DEFAULT_TO_STR:
        case YK_OP_OBJ_ID_HASH:
        case YK_OP_ANY_TO_STR:
        case YK_OP_ANY_HASH:
            if (a >= fn->reg_count || b >= fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: unary/mov register out of range");
                return 0;
            }
            break;
        case YK_OP_IS_INSTANCE:
        case YK_OP_CAST_REF:
            if (a >= fn->reg_count || b >= fn->reg_count || c >= mod->type_count) {
                snprintf(err, err_cap, "invalid bytecode: is/cast register or type index out of range");
                return 0;
            }
            break;
        case YK_OP_BIND_ARRAY_CONTEXT:
            if (!pc || yk_insn_op(fn->insns[pc - 1]) != YK_OP_RAW_ARRAY_NEW || yk_insn_a(fn->insns[pc - 1]) != a || !valid_context_slot(fn, mod, b) || c || subop) {
                snprintf(err, err_cap, "invalid bytecode: array context must follow allocation");
                return 0;
            }
            break;
        case YK_OP_OWNER_CONTEXT:
        case YK_OP_PROJECT_CONTEXT:
            if (!valid_context_slot(fn, mod, a) || b >= fn->reg_count ||
                (op == YK_OP_PROJECT_CONTEXT ? c != 0 || !valid_context_slot(fn, mod, b) : c >= mod->type_count || !ykrt_is_ref_kind(mod->types[fn->local_type_indices[b]].desc.kind))) {
                snprintf(err, err_cap, "invalid bytecode: invalid context projection");
                return 0;
            }
            break;
        case YK_OP_COMPOSE_CONTEXT: {
            if (!valid_context_slot(fn, mod, a) || b >= mod->type_count || c >= mod->const_count || mod->consts[c].kind != 1u || subop > YK_TYPE_MAX_NODES || mod->consts[c].str_len <= 2u * subop ||
                !ykrt_validate_context_expr(mod->consts[c].str_val + 2u * subop, mod->consts[c].str_len - 2u * subop, subop)) {
                snprintf(err, err_cap, "invalid bytecode: invalid type composition");
                return 0;
            }
            for (uint32_t i = 0; i < subop; ++i) {
                if (!valid_context_slot(fn, mod, ykvm_context_arg(mod->consts[c].str_val, i))) {
                    snprintf(err, err_cap, "invalid bytecode: invalid composition argument");
                    return 0;
                }
            }
            break;
        }
        case YK_OP_MAKE_WITNESS:
            if (subop > 1u || b >= mod->type_count || c >= mod->const_count || mod->consts[c].kind != 1u || !valid_context_slot(fn, mod, a) || !ykrt_validate_context_expr(mod->consts[c].str_val, mod->consts[c].str_len, 0u)) {
                snprintf(err, err_cap, "invalid bytecode: make_witness operand out of range");
                return 0;
            }
            break;
        case YK_OP_DERIVE_WITNESS_NULLABLE:
            if (!valid_context_slot(fn, mod, a) || !valid_context_slot(fn, mod, b)) {
                snprintf(err, err_cap, "invalid bytecode: derive_witness_nullable register out of range");
                return 0;
            }
            break;
        case YK_OP_IS_INSTANCE_WITNESS:
        case YK_OP_CAST_REF_WITNESS:
            if (a >= fn->reg_count || b >= fn->reg_count || !valid_context_slot(fn, mod, c)) {
                snprintf(err, err_cap, "invalid bytecode: witness is/cast register out of range");
                return 0;
            }
            break;
        case YK_OP_ADD:
        case YK_OP_SUB:
        case YK_OP_MUL:
        case YK_OP_DIV:
        case YK_OP_REM:
        case YK_OP_BAND:
        case YK_OP_BOR:
        case YK_OP_BXOR:
        case YK_OP_SHL:
        case YK_OP_SHR:
        case YK_OP_USHR:
        case YK_OP_EQ:
        case YK_OP_NE:
        case YK_OP_LT:
        case YK_OP_LE:
        case YK_OP_GT:
        case YK_OP_GE:
        case YK_OP_CHAR_ADD_INT:
        case YK_OP_CHAR_SUB_INT:
        case YK_OP_CHAR_SUB_CHAR:
        case YK_OP_STR_CONCAT:
        case YK_OP_STR_EQ:
        case YK_OP_REF_EQ:
        case YK_OP_REF_NE:
        case YK_OP_ANY_EQ:
        case YK_OP_RAW_ARRAY_GET:
        case YK_OP_RAW_ARRAY_SET:
            if (a >= fn->reg_count || b >= fn->reg_count || c >= fn->reg_count || subop > (uint8_t)YK_STY_REF) {
                snprintf(err, err_cap, "invalid bytecode: 3-reg instruction register out of range");
                return 0;
            }
            if (op == YK_OP_RAW_ARRAY_GET && subop == (uint8_t)YK_STY_AGG && !is_agg_type_kind(mod->types[fn->local_type_indices[a]].desc.kind)) {
                snprintf(err, err_cap, "invalid bytecode: raw_array_get aggregate destination invalid");
                return 0;
            }
            if (op == YK_OP_RAW_ARRAY_SET && subop == (uint8_t)YK_STY_AGG && !is_agg_type_kind(mod->types[fn->local_type_indices[c]].desc.kind)) {
                snprintf(err, err_cap, "invalid bytecode: raw_array_set aggregate source invalid");
                return 0;
            }
            break;
        case YK_OP_ARRAY_GET: {
            if (a >= fn->reg_count || b >= fn->reg_count || c >= fn->reg_count || subop > (uint8_t)YK_STY_REF) {
                snprintf(err, err_cap, "invalid bytecode: array_get register out of range");
                return 0;
            }
            uint32_t arr_ty = fn->local_type_indices[b];
            if (mod->types[arr_ty].desc.kind != YK_TYPE_ARRAY || mod->types[arr_ty].elem_type_idx >= mod->type_count) {
                snprintf(err, err_cap, "invalid bytecode: array_get base is not an InlineArray");
                return 0;
            }
            uint32_t esz = mod->types[mod->types[arr_ty].elem_type_idx].desc.size;
            if (subop == (uint8_t)YK_STY_AGG && !reg_is_agg_with_min_size(fn, mod, a, esz)) {
                snprintf(err, err_cap, "invalid bytecode: array_get aggregate destination mismatch");
                return 0;
            }
            break;
        }
        case YK_OP_ARRAY_SET: {
            if (a >= fn->reg_count || b >= fn->reg_count || c >= fn->reg_count || subop > (uint8_t)YK_STY_REF) {
                snprintf(err, err_cap, "invalid bytecode: array_set register out of range");
                return 0;
            }
            uint32_t arr_ty = fn->local_type_indices[a];
            if (mod->types[arr_ty].desc.kind != YK_TYPE_ARRAY || mod->types[arr_ty].elem_type_idx >= mod->type_count) {
                snprintf(err, err_cap, "invalid bytecode: array_set base is not an InlineArray");
                return 0;
            }
            uint32_t esz = mod->types[mod->types[arr_ty].elem_type_idx].desc.size;
            if (subop == (uint8_t)YK_STY_AGG && !reg_is_agg_with_min_size(fn, mod, c, esz)) {
                snprintf(err, err_cap, "invalid bytecode: array_set aggregate source mismatch");
                return 0;
            }
            break;
        }
        case YK_OP_RANGE_MAKE:
            if (a >= fn->reg_count || b >= fn->reg_count || c >= fn->reg_count || subop > 2u || mod->types[fn->local_type_indices[a]].desc.kind != YK_TYPE_RANGE) {
                snprintf(err, err_cap, "invalid bytecode: range_make operand invalid");
                return 0;
            }
            break;
        case YK_OP_RANGE_STEP:
            if (a >= fn->reg_count || b >= fn->reg_count || c >= fn->reg_count || mod->types[fn->local_type_indices[a]].desc.kind != YK_TYPE_RANGE || mod->types[fn->local_type_indices[b]].desc.kind != YK_TYPE_RANGE ||
                mod->types[fn->local_type_indices[a]].desc.size != mod->types[fn->local_type_indices[b]].desc.size) {
                snprintf(err, err_cap, "invalid bytecode: range_step operand invalid");
                return 0;
            }
            break;
        case YK_OP_RANGE_CONTAINS:
            if (a >= fn->reg_count || b >= fn->reg_count || c >= fn->reg_count || mod->types[fn->local_type_indices[c]].desc.kind != YK_TYPE_RANGE) {
                snprintf(err, err_cap, "invalid bytecode: range_contains operand invalid");
                return 0;
            }
            break;
        case YK_OP_STR_DECODE_NEXT:
            if (a >= fn->reg_count || b >= fn->reg_count || (uint32_t)c + 1u >= fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: decode_next register out of range");
                return 0;
            }
            break;
        case YK_OP_FIELD_GET:
        case YK_OP_CLASS_FIELD_GET: {
            if (a >= fn->reg_count || b >= fn->reg_count || subop > (uint8_t)YK_STY_REF) {
                snprintf(err, err_cap, "invalid bytecode: field_get register out of range");
                return 0;
            }
            uint32_t sty = fn->local_type_indices[b];
            if (sty >= mod->type_count || c >= mod->types[sty].field_count) {
                snprintf(err, err_cap, "invalid bytecode: field index out of range");
                return 0;
            }
            if (op == YK_OP_FIELD_GET && !is_agg_type_kind(mod->types[sty].desc.kind)) {
                snprintf(err, err_cap, "invalid bytecode: field_get target is not an aggregate");
                return 0;
            }
            if (op == YK_OP_CLASS_FIELD_GET && mod->types[sty].desc.kind != YK_TYPE_CLASS) {
                snprintf(err, err_cap, "invalid bytecode: class_field_get target is not a class");
                return 0;
            }
            uint32_t fsz = mod->types[mod->types[sty].fields[c].type_idx].desc.size;
            if (subop == (uint8_t)YK_STY_AGG && !reg_is_agg_with_min_size(fn, mod, a, fsz)) {
                snprintf(err, err_cap, "invalid bytecode: field_get aggregate destination mismatch");
                return 0;
            }
            break;
        }
        case YK_OP_FIELD_SET:
        case YK_OP_CLASS_FIELD_SET: {
            if (a >= fn->reg_count || b >= fn->reg_count || subop > (uint8_t)YK_STY_REF) {
                snprintf(err, err_cap, "invalid bytecode: field_set register out of range");
                return 0;
            }
            uint32_t sty = fn->local_type_indices[a];
            if (sty >= mod->type_count || c >= mod->types[sty].field_count) {
                snprintf(err, err_cap, "invalid bytecode: field index out of range");
                return 0;
            }
            if (op == YK_OP_FIELD_SET && !is_agg_type_kind(mod->types[sty].desc.kind)) {
                snprintf(err, err_cap, "invalid bytecode: field_set target is not an aggregate");
                return 0;
            }
            if (op == YK_OP_CLASS_FIELD_SET && mod->types[sty].desc.kind != YK_TYPE_CLASS) {
                snprintf(err, err_cap, "invalid bytecode: class_field_set target is not a class");
                return 0;
            }
            uint32_t fsz = mod->types[mod->types[sty].fields[c].type_idx].desc.size;
            if (subop == (uint8_t)YK_STY_AGG && !reg_is_agg_with_min_size(fn, mod, b, fsz)) {
                snprintf(err, err_cap, "invalid bytecode: field_set aggregate source mismatch");
                return 0;
            }
            break;
        }
        case YK_OP_VCALL: {
            uint8_t argc = yk_insn_subop(insn);
            if (a >= fn->reg_count || argc == 0u || (uint32_t)b + (uint32_t)argc + 2u > fn->reg_count || c >= mod->call_sig_count) {
                snprintf(err, err_cap, "invalid bytecode: vcall operand out of range");
                return 0;
            }
            if (mod->call_sigs[c].param_count != argc) {
                snprintf(err, err_cap, "invalid bytecode: vcall signature arity mismatch");
                return 0;
            }
            if (!validate_call_boundary(fn, mod, pc, mod->call_sigs[c].is_suspend, mod->call_sigs[c].ret_type_idx)) {
                snprintf(err, err_cap, "invalid bytecode: incompatible vcall suspension point in '%s'", fn->name);
                return 0;
            }
            break;
        }
        case YK_OP_JMP:
            if (u32 >= fn->insn_count) {
                snprintf(err, err_cap, "invalid bytecode: jump target out of range");
                return 0;
            }
            break;
        case YK_OP_BR_FALSE:
            if (a >= fn->reg_count || u32 >= fn->insn_count) {
                snprintf(err, err_cap, "invalid bytecode: branch target or register out of range");
                return 0;
            }
            break;
        case YK_OP_CALL: {
            if (c >= mod->func_count) {
                snprintf(err, err_cap, "invalid bytecode: call target function out of range");
                return 0;
            }
            if (!validate_call_boundary(fn, mod, pc, mod->funcs[c].coro != NULL, mod->funcs[c].ret_type_idx)) {
                snprintf(err, err_cap, "invalid bytecode: incompatible suspension point in '%s'", fn->name);
                return 0;
            }
            uint16_t callee_params = mod->funcs[c].param_count;
            if (a >= fn->reg_count || (uint32_t)b + (uint32_t)callee_params > fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: call register window out of range");
                return 0;
            }
            break;
        }
        case YK_OP_CLOSURE_NEW: {
            if (a >= fn->reg_count || (subop != 0u && b >= fn->reg_count) || c >= mod->func_count) {
                snprintf(err, err_cap, "invalid bytecode: closure_new operand out of range");
                return 0;
            }
            /* 提升函数的首个参数是环境指针，签名则多一个返回节点，故二者计数相同 */
            const YkVmFunction* target = &mod->funcs[c];
            const char* csig = target->closure_type_sig;
            YkTypeSig ts;
            if (!csig || !ykrt_type_sig_parse_internal(csig, strlen(csig), &ts) || ts.nodes[0].kind != YK_SIGK_FN || ts.nodes[0].child_count != target->param_count ||
                ((ts.nodes[0].flags & YKRT_SIG_SUSPEND) != 0u) != (target->coro != NULL)) {
                snprintf(err, err_cap, "invalid bytecode: closure_new target function lacks valid closure_type_sig");
                return 0;
            }
            break;
        }
        case YK_OP_RAW_ARRAY_NEW: {
            if (a >= fn->reg_count || b >= fn->reg_count || c >= mod->type_count || mod->types[c].desc.kind != YK_TYPE_RAW_ARRAY) {
                snprintf(err, err_cap, "invalid bytecode: raw_array_new operand out of range");
                return 0;
            }
            break;
        }
        case YK_OP_RAW_ARRAY_COPY: {
            if ((uint32_t)a + 5u > fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: raw_array_copy register window out of range");
                return 0;
            }
            break;
        }
        case YK_OP_RAW_ARRAY_CLEAR: {
            if (a >= fn->reg_count || b >= fn->reg_count || c >= fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: raw_array_clear operand out of range");
                return 0;
            }
            break;
        }
        case YK_OP_HEAP_OFF_FIELD: {
            uint32_t sty = u32 >> 16u;
            uint32_t fidx = u32 & 0xFFFFu;
            if (a >= fn->reg_count || sty >= mod->type_count || fidx >= mod->types[sty].field_count) {
                snprintf(err, err_cap, "invalid bytecode: heap_off_field operand out of range");
                return 0;
            }
            break;
        }
        case YK_OP_HEAP_OFF_INDEX: {
            if (a >= fn->reg_count || b >= fn->reg_count || c >= mod->type_count || mod->types[c].desc.kind != YK_TYPE_ARRAY) {
                snprintf(err, err_cap, "invalid bytecode: heap_off_index operand out of range");
                return 0;
            }
            break;
        }
        case YK_OP_HEAP_OFF_RAW_ELEM:
            if (a >= fn->reg_count || b >= fn->reg_count || c >= fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: heap_off_raw_elem operand out of range");
                return 0;
            }
            break;
        case YK_OP_HEAP_OFF_GET:
            if (a >= fn->reg_count || b >= fn->reg_count || c >= fn->reg_count || subop > (uint8_t)YK_STY_REF || (subop == (uint8_t)YK_STY_AGG && !is_agg_type_kind(mod->types[fn->local_type_indices[a]].desc.kind))) {
                snprintf(err, err_cap, "invalid bytecode: heap_off_get operand out of range");
                return 0;
            }
            break;
        case YK_OP_HEAP_OFF_SET:
            if (a >= fn->reg_count || b >= fn->reg_count || c >= fn->reg_count || subop > (uint8_t)YK_STY_REF || (subop == (uint8_t)YK_STY_AGG && !is_agg_type_kind(mod->types[fn->local_type_indices[c]].desc.kind))) {
                snprintf(err, err_cap, "invalid bytecode: heap_off_set operand out of range");
                return 0;
            }
            break;
        case YK_OP_HEAP_OFF_ZERO: {
            if (a >= fn->reg_count || b >= fn->reg_count || c >= mod->type_count) {
                snprintf(err, err_cap, "invalid bytecode: heap_off_zero operand out of range");
                return 0;
            }
            break;
        }
        case YK_OP_CALL_CLOSURE: {
            uint8_t argc = yk_insn_subop(insn);
            if (a >= fn->reg_count || (uint32_t)b + 1u + (uint32_t)argc > fn->reg_count || c >= mod->call_sig_count) {
                snprintf(err, err_cap, "invalid bytecode: call_closure operand out of range");
                return 0;
            }
            if (mod->call_sigs[c].param_count != argc) {
                snprintf(err, err_cap, "invalid bytecode: call_closure signature arity mismatch");
                return 0;
            }
            if (!validate_call_boundary(fn, mod, pc, mod->call_sigs[c].is_suspend, mod->call_sigs[c].ret_type_idx)) {
                snprintf(err, err_cap, "invalid bytecode: incompatible call_closure suspension point in '%s'", fn->name);
                return 0;
            }
            break;
        }
        case YK_OP_CALL_IMPORT: {
            uint8_t argc = yk_insn_subop(insn);
            if (a >= fn->reg_count || (uint32_t)b + (uint32_t)argc > fn->reg_count || c >= mod->import_func_count) {
                snprintf(err, err_cap, "invalid bytecode: call_import operand out of range");
                return 0;
            }
            uint32_t sig_idx = mod->import_funcs[c].call_sig_idx;
            if (sig_idx >= mod->call_sig_count || mod->call_sigs[sig_idx].param_count != argc) {
                snprintf(err, err_cap, "invalid bytecode: call_import signature arity mismatch");
                return 0;
            }
            const YkVmCallSig* sig = &mod->call_sigs[sig_idx];
            if ((sig->is_suspend && (mod->import_funcs[c].first_param_mut_ref || mod->import_funcs[c].mut_ptr_mask)) || !validate_call_boundary(fn, mod, pc, sig->is_suspend, sig->ret_type_idx)) {
                snprintf(err, err_cap, "invalid bytecode: incompatible call_import suspension point in '%s'", fn->name);
                return 0;
            }
            break;
        }
        case YK_OP_FLOAT_TO_BITS:
        case YK_OP_FLOAT_FROM_BITS: {
            uint8_t fsty = yk_insn_subop(insn);
            if (a >= fn->reg_count || b >= fn->reg_count || (fsty != (uint8_t)YK_STY_F32 && fsty != (uint8_t)YK_STY_F64)) {
                snprintf(err, err_cap, "invalid bytecode: float bit cast operand out of range");
                return 0;
            }
            break;
        }
        default:
            snprintf(err, err_cap, "invalid bytecode: unknown opcode %u", (unsigned)op);
            return 0;
        }
    }
    if (fn->coro) {
        for (uint32_t i = 0; i < fn->coro->state_count; ++i) {
            if (fn->coro->states[i].checkpoint_pc == UINT32_MAX) {
                snprintf(err, err_cap, "invalid bytecode: unreferenced coroutine state in '%s'", fn->name);
                return 0;
            }
        }
    }
    return 1;
}

static void inherit_gc_refs(YkVmTypeEntry* parent, const YkVmTypeEntry* child) {
    if (parent->desc.kind != YK_TYPE_ARRAY || parent->desc.array_len)
        parent->has_gc_refs |= child->has_gc_refs;
}

static int validate_type_graph_acyclic(const YkVmModule* mod, char* err, size_t err_cap) {
    uint8_t* state = (uint8_t*)calloc(mod->type_count, sizeof(uint8_t));
    typedef struct YkTypeWalkFrame {
        uint32_t tidx;
        uint32_t stage;
        uint32_t sub_idx;
        uint32_t ev_idx;
    } YkTypeWalkFrame;
    size_t cap = 64u;
    YkTypeWalkFrame* stack = (YkTypeWalkFrame*)malloc(sizeof(YkTypeWalkFrame) * cap);
    if (state == NULL || stack == NULL) {
        free(state);
        free(stack);
        snprintf(err, err_cap, "out of memory validating type graph");
        return 0;
    }

    for (uint32_t root = 0u; root < mod->type_count; ++root) {
        if (state[root] == 2u) {
            continue;
        }
        size_t sp = 0u;
        stack[sp++] = (YkTypeWalkFrame){root, 0u, 0u, 0u};
        state[root] = 1u;

        while (sp > 0u) {
            YkTypeWalkFrame* top = &stack[sp - 1u];
            YkVmTypeEntry* te = &mod->types[top->tidx];
            uint32_t next_child = UINT32_MAX;

            if (top->stage == 0u) {
                /* 合并直接引用与值类型子图。按栈后序回填，合法的深层值不受递归深度截断 */
                te->has_gc_refs = ykrt_is_ref_kind(te->desc.kind) || te->desc.kind == YK_TYPE_HOST_CLOSURE_ENV || te->desc.ref_offset_count;
                top->stage = 1u;
                if ((te->desc.kind == YK_TYPE_ARRAY || te->desc.kind == YK_TYPE_NULLABLE_VALUE) && te->desc.elem_desc != NULL) {
                    next_child = te->elem_type_idx;
                }
            }
            if (next_child == UINT32_MAX && top->stage == 1u) {
                if ((te->desc.kind == YK_TYPE_STRUCT || te->desc.kind == YK_TYPE_ARRAY || te->desc.kind == YK_TYPE_ENUM || te->desc.kind == YK_TYPE_NULLABLE_VALUE) && top->sub_idx < te->desc.sub_field_count) {
                    next_child = te->sub_field_type_indices[top->sub_idx++];
                } else {
                    top->stage = 2u;
                    top->sub_idx = 0u;
                }
            }
            if (next_child == UINT32_MAX && top->stage == 2u) {
                if (te->desc.kind == YK_TYPE_ENUM && te->desc.enum_variants != NULL) {
                    while (top->ev_idx < te->desc.enum_variant_count) {
                        uint32_t vi = top->ev_idx;
                        if (te->enum_variants[vi].ref_offset_count)
                            te->has_gc_refs = 1u;
                        if (top->sub_idx < te->enum_variants[vi].sub_field_count) {
                            next_child = te->enum_variant_storage[vi].sub_field_type_indices[top->sub_idx++];
                            break;
                        }
                        ++top->ev_idx;
                        top->sub_idx = 0u;
                    }
                    if (next_child == UINT32_MAX) {
                        top->stage = 3u;
                    }
                } else {
                    top->stage = 3u;
                }
            }

            if (next_child == UINT32_MAX) {
                state[top->tidx] = 2u;
                --sp;
                if (sp)
                    inherit_gc_refs(&mod->types[stack[sp - 1u].tidx], te);
                continue;
            }
            if (next_child >= mod->type_count) {
                free(state);
                free(stack);
                snprintf(err, err_cap, "invalid bytecode: cyclic type graph index out of range");
                return 0;
            }
            if (state[next_child] == 1u) {
                free(state);
                free(stack);
                snprintf(err, err_cap, "invalid bytecode: cyclic value type metadata");
                return 0;
            }
            if (state[next_child] == 2u) {
                inherit_gc_refs(te, &mod->types[next_child]);
            } else {
                if (sp >= cap) {
                    size_t new_cap = cap * 2u;
                    YkTypeWalkFrame* grown = (YkTypeWalkFrame*)realloc(stack, sizeof(YkTypeWalkFrame) * new_cap);
                    if (grown == NULL) {
                        free(state);
                        free(stack);
                        snprintf(err, err_cap, "out of memory validating type graph");
                        return 0;
                    }
                    stack = grown;
                    cap = new_cap;
                }
                state[next_child] = 1u;
                stack[sp++] = (YkTypeWalkFrame){next_child, 0u, 0u, 0u};
            }
        }
    }

    free(state);
    free(stack);
    return 1;
}

static YkCoroValue coro_value(const YkVmTypeEntry* type) {
    const YkTypeDesc* td = &type->desc;
    if (td->kind == YK_TYPE_UNIT)
        return (YkCoroValue){0u, 1u, NULL};
    return (YkCoroValue){td->size, td->align, type->has_gc_refs ? td : NULL};
}

static void free_coro(YkVmCoroFunction* coro) {
    if (!coro)
        return;
    if (coro->states) {
        for (uint32_t i = 0; i < coro->state_count; ++i) {
            YkCoroFrameDesc* d = &coro->states[i].desc;
            free((void*)d->slots);
            free((void*)d->reads);
            if (d->dependencies) {
                for (uint32_t j = 0; j < d->dependency_count; ++j)
                    free((void*)d->dependencies[j]);
                free((void*)d->dependencies);
            }
        }
        free(coro->states);
    }
    free(coro);
}

/* 按种类、槽号严格递增。读取布局全部从模块中已有的描述符恢复 */
static int read_coro_reads(YkByteReader* r, const YkVmModule* mod, uint32_t* count, const YkCoroRead** out) {
    if (!read_u32(r, count) || *count > (r->size - r->pos) / 5u)
        return 0;
    if (!*count)
        return 1;
    YkCoroRead* reads = (YkCoroRead*)calloc(*count, sizeof(*reads));
    if (!reads)
        return 0;
    *out = reads;
    for (uint32_t i = 0; i < *count; ++i) {
        YkCoroRead* read = reads + i;
        if (!read_u8(r, &read->kind) || !read_u32(r, &read->index))
            return 0;
        if (read->kind == YK_CORO_READ_DISPATCH) {
            if (read->index >= mod->global_count || !ykrt_is_ref_kind(mod->types[mod->global_type_indices[read->index]].desc.kind) || !read_u64(r, &read->iface_id) || !read_u16(r, &read->method) ||
                (!read->iface_id && read->method >= YK_BASE_VTABLE_COUNT))
                return 0;
        } else if (read->kind == YK_CORO_READ_GLOBAL && read->index < mod->global_count) {
            read->gc_type = coro_value(&mod->types[mod->global_type_indices[read->index]]).gc_type;
            if (!read->gc_type)
                return 0;
        } else if (read->kind == YK_CORO_READ_SINGLETON && read->index < mod->singleton_count) {
            read->gc_type = &g_yk_anyref_slot_type_desc;
        } else if (!((read->kind == YK_CORO_READ_IMPORT && read->index < mod->import_func_count) || (read->kind == YK_CORO_READ_MODULE && read->index < mod->dep_count))) {
            return 0;
        }
        if (i && !ykrt_coro_read_before(read - 1, read))
            return 0;
    }
    return 1;
}

static int read_coro_entries(YkByteReader* r, YkVmModule* mod) {
    uint32_t count = 0;
    if (!read_u32(r, &count) || count > mod->func_count || count > (r->size - r->pos) / 13u)
        return 0;
    if (!count)
        return 1;
    mod->coro_entries = (YkCoroEntryReads*)calloc(count, sizeof(*mod->coro_entries));
    if (!mod->coro_entries)
        return 0;
    mod->coro_entry_count = count;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t id;
        YkCoroEntryReads* entry = mod->coro_entries + i;
        if (!read_u32(r, &id) || id >= mod->func_count || (i && id <= mod->coro_entries[i - 1].entry) || !read_coro_reads(r, mod, &entry->count, &entry->reads) || !entry->count)
            return 0;
        entry->entry = id;
    }
    return 1;
}

static int read_coro_state(YkByteReader* r, const YkVmModule* mod, uint32_t fi, uint32_t index) {
    const YkVmFunction* fn = &mod->funcs[fi];
    YkVmCoroState* s = &fn->coro->states[index];
    s->checkpoint_pc = UINT32_MAX;
    YkCoroFrameDesc* d = &s->desc;
    d->function_id = fi;
    d->fn = &fn->func_info;
    d->state = index + 1u;
    d->return_value = coro_value(&mod->types[fn->ret_type_idx]);
    if (!read_u32(r, &s->resume_pc) || !read_u32(r, &s->cancel_pc) || !read_u32(r, &s->result_local) || s->resume_pc >= fn->insn_count || s->cancel_pc >= fn->insn_count || s->resume_pc == s->cancel_pc || !read_u32(r, &d->payload_size) ||
        !read_u32(r, &d->payload_align) || !read_u32(r, &d->result_offset) || !read_u32(r, &d->slot_count) || d->slot_count > fn->reg_count || d->slot_count > (r->size - r->pos) / 8u)
        return 0;
    if (s->result_local == UINT32_MAX)
        d->result = (YkCoroValue){0u, 1u, NULL};
    else if (s->result_local < fn->reg_count)
        d->result = coro_value(&mod->types[fn->local_type_indices[s->result_local]]);
    else
        return 0;

    if (d->slot_count) {
        YkCoroSlot* slots = (YkCoroSlot*)calloc(d->slot_count, sizeof(*slots));
        if (!slots)
            return 0;
        d->slots = slots;
        for (uint32_t i = 0; i < d->slot_count; ++i) {
            YkCoroSlot* slot = &slots[i];
            if (!read_u32(r, &slot->local) || !read_u32(r, &slot->offset) || slot->local >= fn->reg_count || slot->local == s->result_local || (i && slot->local <= slots[i - 1u].local))
                return 0;
            uint32_t tid = fn->local_type_indices[slot->local];
            slot->value = coro_value(&mod->types[tid]);
            slot->is_witness = ykvm_is_type_witness(&mod->types[tid].desc);
            if (!slot->value.size)
                return 0;
        }
    }
    if (!read_u32(r, &d->dependency_count) || d->dependency_count > (r->size - r->pos) / 5u)
        return 0;
    if (d->dependency_count) {
        const char** names = (const char**)calloc(d->dependency_count, sizeof(*names));
        if (!names)
            return 0;
        d->dependencies = names;
        for (uint32_t i = 0; i < d->dependency_count; ++i)
            if (!read_cstr_opt(r, &names[i], 0) || !names[i][0])
                return 0;
    }
    if (!read_coro_reads(r, mod, &d->read_count, &d->reads))
        return 0;
    return ykrt_coro_valid_frame(d);
}

static int valid_main(const YkVmModule* mod, const YkVmFunction* fn) {
    if (!fn->name || strcmp(fn->name, "main") != 0 || fn->param_count || fn->is_external || fn->is_native || (fn->mig_flags & YK_YKB_FFLAG_IS_IMPORTED) || !fn->insn_count || fn->ret_type_idx >= mod->type_count)
        return 0;
    const YkTypeDesc* result = &mod->types[fn->ret_type_idx].desc;
    return result->kind == YK_TYPE_UNIT || (result->kind == YK_TYPE_I32 && result->size == sizeof(int32_t) && result->align == _Alignof(int32_t));
}

static int read_coro_function(YkByteReader* r, YkVmModule* mod, uint32_t i) {
    YkVmFunction* fn = &mod->funcs[i];
    if (fn->is_external || fn->first_param_mut_ref || (fn->mig_flags & YK_YKB_FFLAG_IS_IMPORTED) || fn->ret_type_idx >= mod->type_count || fn->param_count > fn->reg_count || (!fn->is_native && !fn->insn_count) ||
        i == (uint32_t)mod->init_func_index)
        return 0;
    YkVmCoroFunction* coro = (YkVmCoroFunction*)calloc(1, sizeof(*coro));
    if (!coro)
        return 0;
    fn->coro = coro;
    if (!read_u32(r, &coro->state_count) || coro->state_count > fn->insn_count || coro->state_count > (r->size - r->pos) / 32u)
        return 0;
    if (coro->state_count) {
        coro->states = (YkVmCoroState*)calloc(coro->state_count, sizeof(*coro->states));
        if (!coro->states)
            return 0;
        for (uint32_t j = 0; j < coro->state_count; ++j)
            if (!read_coro_state(r, mod, i, j))
                return 0;
    }
    return 1;
}

YkVmModule* ykvm_load_module(const uint8_t* data, size_t size, char* err_buf, size_t err_cap) {
    if (data == NULL || size < 8u) {
        snprintf(err_buf, err_cap, "invalid bytecode: file too small");
        return NULL;
    }

    if (data[0] != YK_YKB_MAGIC_0 || data[1] != YK_YKB_MAGIC_1 || data[2] != YK_YKB_MAGIC_2 || data[3] != YK_YKB_MAGIC_3) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad magic header");
        return NULL;
    }

    YkByteReader r = {data, size, 4};
    uint16_t major = 0;
    uint16_t minor = 0;
    if (!read_u16(&r, &major) || !read_u16(&r, &minor)) {
        snprintf(err_buf, err_cap, "invalid bytecode: truncated version header");
        return NULL;
    }
    if (major != YK_YKB_FORMAT_MAJOR) {
        snprintf(err_buf, err_cap, "unsupported bytecode format version %u.%u (runtime expects %u.%u); rebuild the .ykb module with a matching toolchain", (unsigned)major, (unsigned)minor, (unsigned)YK_YKB_FORMAT_MAJOR,
                 (unsigned)YK_YKB_FORMAT_MINOR);
        return NULL;
    }
    if (minor > YK_YKB_FORMAT_MINOR) {
        snprintf(err_buf, err_cap, "unsupported newer bytecode minor version %u.%u (max supported %u.%u); rebuild with a matching toolchain", (unsigned)major, (unsigned)minor, (unsigned)YK_YKB_FORMAT_MAJOR, (unsigned)YK_YKB_FORMAT_MINOR);
        return NULL;
    }
    if (size < 32u) {
        snprintf(err_buf, err_cap, "invalid bytecode: file too small");
        return NULL;
    }

    uint32_t mod_name_len = 0;
    if (!read_u32(&r, &mod_name_len)) {
        snprintf(err_buf, err_cap, "invalid bytecode: truncated module name");
        return NULL;
    }
    char* mod_name = read_string(&r, mod_name_len);
    if (mod_name == NULL || mod_name[0] == '\0') {
        free(mod_name);
        snprintf(err_buf, err_cap, "invalid bytecode: malformed or empty module name");
        return NULL;
    }

    YkVmModule* mod = (YkVmModule*)calloc(1, sizeof(YkVmModule));
    if (mod == NULL) {
        free(mod_name);
        snprintf(err_buf, err_cap, "out of memory");
        return NULL;
    }
    mod->format_major = major;
    mod->format_minor = minor;
    mod->name = mod_name;

    if (!read_u32(&r, &mod->file_count) || mod->file_count == 0 || mod->file_count > 100000u || (size_t)mod->file_count > (r.size - r.pos) / 4u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad source file table");
        ykvm_free_module(mod);
        return NULL;
    }
    mod->files = (char**)calloc(mod->file_count, sizeof(char*));
    if (mod->files == NULL) {
        snprintf(err_buf, err_cap, "out of memory");
        ykvm_free_module(mod);
        return NULL;
    }
    for (uint32_t fi = 0; fi < mod->file_count; ++fi) {
        uint32_t flen = 0;
        if (!read_u32(&r, &flen)) {
            snprintf(err_buf, err_cap, "invalid bytecode: truncated file name");
            ykvm_free_module(mod);
            return NULL;
        }
        mod->files[fi] = read_string(&r, flen);
        if (mod->files[fi] == NULL) {
            snprintf(err_buf, err_cap, "invalid bytecode: malformed file name");
            ykvm_free_module(mod);
            return NULL;
        }
    }

    if (!read_u32(&r, &mod->type_count) || mod->type_count == 0 || mod->type_count > 1000000u || (size_t)mod->type_count > (r.size - r.pos) / 62u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad type table");
        ykvm_free_module(mod);
        return NULL;
    }
    mod->types = (YkVmTypeEntry*)calloc(mod->type_count, sizeof(YkVmTypeEntry));
    if (mod->types == NULL) {
        snprintf(err_buf, err_cap, "out of memory");
        ykvm_free_module(mod);
        return NULL;
    }
    for (uint32_t ti = 0; ti < mod->type_count; ++ti) {
        YkVmTypeEntry* te = &mod->types[ti];
        uint32_t tname_len = 0;
        uint8_t kind = 0;
        uint32_t ro_count = 0;
        uint32_t iface_count = 0;
        uint8_t has_base_vt = 0;
        uint32_t itable_count = 0;
        uint32_t sub_count = 0;
        uint32_t ev_count = 0;
        if (!read_u64(&r, &te->desc.type_id) || !read_u32(&r, &tname_len)) {
            snprintf(err_buf, err_cap, "invalid bytecode: truncated type entry");
            ykvm_free_module(mod);
            return NULL;
        }
        te->owned_name = read_string(&r, tname_len);
        if (te->owned_name == NULL || !read_u8(&r, &kind) || !read_u32(&r, &te->desc.size) || !read_u32(&r, &te->desc.align) || !read_u32(&r, &te->desc.heap_size) || !read_u32(&r, &te->desc.heap_align) ||
            !read_u32(&r, &te->elem_type_idx) || !read_u32(&r, &te->array_len) || !read_u32(&r, &te->field_count) || !read_u32(&r, &ro_count) || !read_u32(&r, &iface_count) || !read_u8(&r, &has_base_vt) || !read_u32(&r, &itable_count) ||
            !read_u32(&r, &te->desc.nullable_has_offset) || !read_u32(&r, &te->desc.elem_stride) || !read_u32(&r, &sub_count) || !read_u32(&r, &ev_count)) {
            snprintf(err_buf, err_cap, "invalid bytecode: truncated type metadata");
            ykvm_free_module(mod);
            return NULL;
        }
        if (kind > (uint8_t)YK_TYPE_CALLBACK_HANDLE) {
            snprintf(err_buf, err_cap, "invalid bytecode: unknown type kind %u", (unsigned)kind);
            ykvm_free_module(mod);
            return NULL;
        }
        if (!is_pow2_align(te->desc.align, 4096u) || te->desc.heap_align > 4096u || (te->desc.heap_align != 0u && (te->desc.heap_align & (te->desc.heap_align - 1u)) != 0u)) {
            snprintf(err_buf, err_cap, "invalid bytecode: non-power-of-2 type alignment");
            ykvm_free_module(mod);
            return NULL;
        }
        if (te->desc.size > (64u * 1024u * 1024u) || te->desc.heap_size > (64u * 1024u * 1024u)) {
            snprintf(err_buf, err_cap, "invalid bytecode: type size exceeds limit");
            ykvm_free_module(mod);
            return NULL;
        }
        if ((YkTypeKind)kind == YK_TYPE_CLASS && te->desc.heap_size > 0u && (te->desc.heap_size < sizeof(YkObjHeader) || te->desc.heap_align < 8u)) {
            snprintf(err_buf, err_cap, "invalid bytecode: malformed class heap layout");
            ykvm_free_module(mod);
            return NULL;
        }
        te->desc.name = te->owned_name;
        te->desc.kind = (YkTypeKind)kind;
        te->desc.ref_offset_count = ro_count;
        te->desc.interface_count = iface_count;
        if ((has_base_vt & ~YK_YKB_TYPE_FLAGS) != 0u || ((has_base_vt & YK_YKB_TYPE_EQUALITY_KEY) && !read_u64(&r, &te->desc.equality_key)) ||
            ((has_base_vt & YK_YKB_TYPE_EQUALITY_MASK) && (te->desc.kind != YK_TYPE_CLASS || !read_u64(&r, &te->desc.equality_param_mask) || !te->desc.equality_param_mask))) {
            snprintf(err_buf, err_cap, "invalid bytecode: malformed equality descriptor");
            ykvm_free_module(mod);
            return NULL;
        }
        has_base_vt &= YK_YKB_TYPE_BASE_VTABLE;
        te->has_base_vtable = has_base_vt;
        te->itable_count = itable_count;
        te->desc.itable_count = itable_count;
        te->desc.sub_field_count = sub_count;
        te->desc.array_len = te->array_len;
        te->desc.enum_variant_count = ev_count;

        if (te->field_count > 0) {
            if (te->field_count > 100000u || (size_t)te->field_count > (r.size - r.pos) / 8u) {
                snprintf(err_buf, err_cap, "invalid bytecode: struct field count out of bounds");
                ykvm_free_module(mod);
                return NULL;
            }
            te->fields = (YkVmStructField*)calloc(te->field_count, sizeof(YkVmStructField));
            if (te->fields == NULL) {
                snprintf(err_buf, err_cap, "out of memory");
                ykvm_free_module(mod);
                return NULL;
            }
            for (uint32_t fi = 0; fi < te->field_count; ++fi) {
                if (!read_u32(&r, &te->fields[fi].offset) || !read_u32(&r, &te->fields[fi].type_idx)) {
                    snprintf(err_buf, err_cap, "invalid bytecode: truncated struct field");
                    ykvm_free_module(mod);
                    return NULL;
                }
            }
        }
        if (ro_count > 0) {
            if (ro_count > 2000000u || (size_t)ro_count > (r.size - r.pos) / 4u) {
                snprintf(err_buf, err_cap, "invalid bytecode: ref offset count out of bounds");
                ykvm_free_module(mod);
                return NULL;
            }
            te->ref_offsets = (uint32_t*)calloc(ro_count, sizeof(uint32_t));
            if (te->ref_offsets == NULL) {
                snprintf(err_buf, err_cap, "out of memory");
                ykvm_free_module(mod);
                return NULL;
            }
            for (uint32_t ri = 0; ri < ro_count; ++ri) {
                if (!read_u32(&r, &te->ref_offsets[ri])) {
                    snprintf(err_buf, err_cap, "invalid bytecode: truncated ref offset");
                    ykvm_free_module(mod);
                    return NULL;
                }
            }
            te->desc.ref_offsets = te->ref_offsets;
        }
        if (iface_count > 0) {
            if (iface_count > 100000u || (size_t)iface_count > (r.size - r.pos) / 8u) {
                snprintf(err_buf, err_cap, "invalid bytecode: interface count out of bounds");
                ykvm_free_module(mod);
                return NULL;
            }
            te->interface_ids = (uint64_t*)calloc(iface_count, sizeof(uint64_t));
            if (te->interface_ids == NULL) {
                snprintf(err_buf, err_cap, "out of memory");
                ykvm_free_module(mod);
                return NULL;
            }
            for (uint32_t ii = 0; ii < iface_count; ++ii) {
                if (!read_u64(&r, &te->interface_ids[ii])) {
                    snprintf(err_buf, err_cap, "invalid bytecode: truncated interface id");
                    ykvm_free_module(mod);
                    return NULL;
                }
            }
            te->desc.interface_ids = te->interface_ids;
        }
        if (has_base_vt != 0u) {
            for (uint32_t bi = 0u; bi < YK_BASE_VTABLE_COUNT; ++bi) {
                if (!read_u32(&r, &te->base_vtable[bi].vm_func_idx)) {
                    snprintf(err_buf, err_cap, "invalid bytecode: truncated base vtable entry");
                    ykvm_free_module(mod);
                    return NULL;
                }
            }
            te->desc.base_vtable = te->base_vtable;
        }
        if (itable_count > 0u) {
            if (itable_count > 100000u || (size_t)itable_count > (r.size - r.pos) / 12u) {
                snprintf(err_buf, err_cap, "invalid bytecode: itable count out of bounds");
                ykvm_free_module(mod);
                return NULL;
            }
            te->itable = (YkITableEntry*)calloc(itable_count, sizeof(YkITableEntry));
            te->itable_methods = (YkVMethodEntry**)calloc(itable_count, sizeof(YkVMethodEntry*));
            if (te->itable == NULL || te->itable_methods == NULL) {
                snprintf(err_buf, err_cap, "out of memory");
                ykvm_free_module(mod);
                return NULL;
            }
            for (uint32_t ii = 0u; ii < itable_count; ++ii) {
                uint64_t iid = 0u;
                uint32_t mcount = 0u;
                if (!read_u64(&r, &iid) || !read_u32(&r, &mcount)) {
                    snprintf(err_buf, err_cap, "invalid bytecode: truncated itable header");
                    ykvm_free_module(mod);
                    return NULL;
                }
                if (mcount > 100000u || (size_t)mcount > (r.size - r.pos) / 4u) {
                    snprintf(err_buf, err_cap, "invalid bytecode: itable method count out of bounds");
                    ykvm_free_module(mod);
                    return NULL;
                }
                te->itable[ii].iface_id = iid;
                te->itable[ii].method_count = mcount;
                if (mcount > 0u) {
                    te->itable_methods[ii] = (YkVMethodEntry*)calloc(mcount, sizeof(YkVMethodEntry));
                    if (te->itable_methods[ii] == NULL) {
                        snprintf(err_buf, err_cap, "out of memory");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                    for (uint32_t mi = 0u; mi < mcount; ++mi) {
                        if (!read_u32(&r, &te->itable_methods[ii][mi].vm_func_idx)) {
                            snprintf(err_buf, err_cap, "invalid bytecode: truncated itable method entry");
                            ykvm_free_module(mod);
                            return NULL;
                        }
                    }
                    te->itable[ii].methods = te->itable_methods[ii];
                }
            }
            te->desc.itable = te->itable;
        }
        if (sub_count > 0) {
            if (sub_count > 100000u || (size_t)sub_count > (r.size - r.pos) / 16u) {
                snprintf(err_buf, err_cap, "invalid bytecode: gc sub-field count out of bounds");
                ykvm_free_module(mod);
                return NULL;
            }
            te->sub_fields = (YkGcSubField*)calloc(sub_count, sizeof(YkGcSubField));
            te->sub_field_type_indices = (uint32_t*)calloc(sub_count, sizeof(uint32_t));
            if (te->sub_fields == NULL || te->sub_field_type_indices == NULL) {
                snprintf(err_buf, err_cap, "out of memory");
                ykvm_free_module(mod);
                return NULL;
            }
            for (uint32_t si = 0; si < sub_count; ++si) {
                if (!read_u32(&r, &te->sub_fields[si].offset) || !read_u32(&r, &te->sub_fields[si].count) || !read_u32(&r, &te->sub_fields[si].stride) || !read_u32(&r, &te->sub_field_type_indices[si])) {
                    snprintf(err_buf, err_cap, "invalid bytecode: truncated gc sub-field");
                    ykvm_free_module(mod);
                    return NULL;
                }
            }
            te->desc.sub_fields = te->sub_fields;
        }
        if (ev_count > 0) {
            if (ev_count > 100000u || (size_t)ev_count > (r.size - r.pos) / 8u) {
                snprintf(err_buf, err_cap, "invalid bytecode: enum variant count out of bounds");
                ykvm_free_module(mod);
                return NULL;
            }
            te->enum_variants = (YkEnumVariantGcDesc*)calloc(ev_count, sizeof(YkEnumVariantGcDesc));
            te->enum_variant_storage = (YkVmEnumVariantStorage*)calloc(ev_count, sizeof(YkVmEnumVariantStorage));
            if (te->enum_variants == NULL || te->enum_variant_storage == NULL) {
                snprintf(err_buf, err_cap, "out of memory");
                ykvm_free_module(mod);
                return NULL;
            }
            for (uint32_t vi = 0; vi < ev_count; ++vi) {
                uint32_t vro = 0;
                uint32_t vsf = 0;
                if (!read_u32(&r, &vro) || !read_u32(&r, &vsf) || vro > 100000u || vsf > 100000u || (size_t)vro > (r.size - r.pos) / 4u) {
                    snprintf(err_buf, err_cap, "invalid bytecode: bad enum variant gc metadata");
                    ykvm_free_module(mod);
                    return NULL;
                }
                te->enum_variants[vi].ref_offset_count = vro;
                te->enum_variants[vi].sub_field_count = vsf;
                if (vro > 0) {
                    te->enum_variant_storage[vi].ref_offsets = (uint32_t*)calloc(vro, sizeof(uint32_t));
                    if (te->enum_variant_storage[vi].ref_offsets == NULL) {
                        snprintf(err_buf, err_cap, "out of memory");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                    for (uint32_t ri = 0; ri < vro; ++ri) {
                        if (!read_u32(&r, &te->enum_variant_storage[vi].ref_offsets[ri])) {
                            snprintf(err_buf, err_cap, "invalid bytecode: truncated enum variant ref offset");
                            ykvm_free_module(mod);
                            return NULL;
                        }
                    }
                    te->enum_variants[vi].ref_offsets = te->enum_variant_storage[vi].ref_offsets;
                }
                if (vsf > 0) {
                    if ((size_t)vsf > (r.size - r.pos) / 16u) {
                        snprintf(err_buf, err_cap, "invalid bytecode: enum variant sub-field count out of bounds");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                    te->enum_variant_storage[vi].sub_fields = (YkGcSubField*)calloc(vsf, sizeof(YkGcSubField));
                    te->enum_variant_storage[vi].sub_field_type_indices = (uint32_t*)calloc(vsf, sizeof(uint32_t));
                    if (te->enum_variant_storage[vi].sub_fields == NULL || te->enum_variant_storage[vi].sub_field_type_indices == NULL) {
                        snprintf(err_buf, err_cap, "out of memory");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                    for (uint32_t si = 0; si < vsf; ++si) {
                        if (!read_u32(&r, &te->enum_variant_storage[vi].sub_fields[si].offset) || !read_u32(&r, &te->enum_variant_storage[vi].sub_fields[si].count) || !read_u32(&r, &te->enum_variant_storage[vi].sub_fields[si].stride) ||
                            !read_u32(&r, &te->enum_variant_storage[vi].sub_field_type_indices[si])) {
                            snprintf(err_buf, err_cap, "invalid bytecode: truncated enum variant sub-field");
                            ykvm_free_module(mod);
                            return NULL;
                        }
                    }
                    te->enum_variants[vi].sub_fields = te->enum_variant_storage[vi].sub_fields;
                }
            }
            te->desc.enum_variants = te->enum_variants;
        }
    }

    for (uint32_t ti = 0; ti < mod->type_count; ++ti) {
        YkVmTypeEntry* te = &mod->types[ti];
        if ((te->desc.kind == YK_TYPE_ARRAY || te->desc.kind == YK_TYPE_RANGE || te->desc.kind == YK_TYPE_NULLABLE_VALUE) && te->elem_type_idx == 0u) {
            snprintf(err_buf, err_cap, "invalid bytecode: missing elem_type_idx");
            ykvm_free_module(mod);
            return NULL;
        }
        if (te->elem_type_idx != 0u) {
            if (te->elem_type_idx >= mod->type_count) {
                snprintf(err_buf, err_cap, "invalid bytecode: elem_type_idx out of range");
                ykvm_free_module(mod);
                return NULL;
            }
            te->desc.elem_desc = &mod->types[te->elem_type_idx].desc;
        }
        if (te->desc.kind == YK_TYPE_NULLABLE_VALUE && te->desc.nullable_has_offset >= te->desc.size) {
            snprintf(err_buf, err_cap, "invalid bytecode: nullable_has_offset out of range");
            ykvm_free_module(mod);
            return NULL;
        }
        if (te->desc.kind == YK_TYPE_ENUM && te->desc.size < sizeof(uint32_t)) {
            snprintf(err_buf, err_cap, "invalid bytecode: payload enum size too small");
            ykvm_free_module(mod);
            return NULL;
        }
        if (te->desc.kind == YK_TYPE_RANGE) {
            const YkTypeDesc* ed = &mod->types[te->elem_type_idx].desc;
            size_t ea = ed->align > 0u ? ed->align : 1u;
            size_t es = ed->size > 0u ? ed->size : 1u;
            size_t off_end = align_up_sz(es, ea);
            size_t off_step = align_up_sz(off_end + es, 8u);
            size_t need_range_sz = off_step + 10u;
            if ((size_t)te->desc.size < need_range_sz) {
                snprintf(err_buf, err_cap, "invalid bytecode: range size too small for element type");
                ykvm_free_module(mod);
                return NULL;
            }
        }
        if (te->desc.kind == YK_TYPE_ARRAY) {
            uint64_t esz = mod->types[te->elem_type_idx].desc.size > 0u ? (uint64_t)mod->types[te->elem_type_idx].desc.size : 1ULL;
            if ((uint64_t)te->array_len * esz > (uint64_t)te->desc.size && te->array_len > 0u) {
                snprintf(err_buf, err_cap, "invalid bytecode: inline array element span exceeds container size");
                ykvm_free_module(mod);
                return NULL;
            }
        }
        uint64_t container_sz = (te->desc.kind == YK_TYPE_CLASS && te->desc.heap_size > 0u) ? (uint64_t)te->desc.heap_size : (uint64_t)te->desc.size;
        uint64_t min_field_off = (te->desc.kind == YK_TYPE_CLASS && te->desc.heap_size > 0u) ? (uint64_t)sizeof(YkObjHeader) : 0ULL;
        if (te->desc.kind == YK_TYPE_CLASS && te->desc.heap_size == 0u && (te->field_count > 0u || te->desc.sub_field_count > 0u)) {
            snprintf(err_buf, err_cap, "invalid bytecode: class with fields has zero heap_size");
            ykvm_free_module(mod);
            return NULL;
        }
        uint32_t context_count = 0;
        for (uint32_t fi = 0; fi < te->field_count; ++fi) {
            if (te->fields[fi].type_idx >= mod->type_count) {
                snprintf(err_buf, err_cap, "invalid bytecode: struct field type_idx out of range");
                ykvm_free_module(mod);
                return NULL;
            }
            const YkTypeDesc* field = &mod->types[te->fields[fi].type_idx].desc;
            if (te->desc.kind == YK_TYPE_CLASS && ykvm_is_type_witness(field))
                ++context_count;
            uint64_t fsz = field->size;
            if ((uint64_t)te->fields[fi].offset < min_field_off || (uint64_t)te->fields[fi].offset + fsz > container_sz) {
                snprintf(err_buf, err_cap, "invalid bytecode: field offset/size exceeds type layout");
                ykvm_free_module(mod);
                return NULL;
            }
        }
        if (context_count) {
            uint32_t* offsets = (uint32_t*)calloc(context_count + 1u, sizeof(uint32_t));
            if (!offsets) {
                snprintf(err_buf, err_cap, "out of memory recording context fields");
                ykvm_free_module(mod);
                return NULL;
            }
            for (uint32_t fi = 0; fi < te->field_count; ++fi)
                if (ykvm_is_type_witness(&mod->types[te->fields[fi].type_idx].desc))
                    offsets[++offsets[0]] = te->fields[fi].offset;
            te->desc.context_offsets = offsets;
        }
        for (uint32_t ri = 0u; ri < te->desc.ref_offset_count; ++ri) {
            uint64_t ro = (uint64_t)te->ref_offsets[ri];
            if (ro < min_field_off || (ro % sizeof(void*)) != 0ULL || ro + sizeof(void*) > container_sz) {
                snprintf(err_buf, err_cap, "invalid bytecode: ref_offset out of bounds or unaligned");
                ykvm_free_module(mod);
                return NULL;
            }
        }
        for (uint32_t si = 0; si < te->desc.sub_field_count; ++si) {
            uint32_t stidx = te->sub_field_type_indices[si];
            if (stidx >= mod->type_count || te->sub_fields[si].count == 0u || te->sub_fields[si].count > 100000000u) {
                snprintf(err_buf, err_cap, "invalid bytecode: sub_field type index or count out of range");
                ykvm_free_module(mod);
                return NULL;
            }
            te->sub_fields[si].desc = &mod->types[stidx].desc;
            uint64_t ssz = (uint64_t)mod->types[stidx].desc.size;
            uint64_t span = (uint64_t)(te->sub_fields[si].count - 1u) * (uint64_t)te->sub_fields[si].stride + ssz;
            if ((uint64_t)te->sub_fields[si].offset < min_field_off || (uint64_t)te->sub_fields[si].offset + span > container_sz) {
                snprintf(err_buf, err_cap, "invalid bytecode: sub_field span exceeds type layout");
                ykvm_free_module(mod);
                return NULL;
            }
        }
        for (uint32_t vi = 0; vi < te->desc.enum_variant_count; ++vi) {
            for (uint32_t ri = 0u; ri < te->enum_variants[vi].ref_offset_count; ++ri) {
                uint64_t ro = (uint64_t)te->enum_variants[vi].ref_offsets[ri];
                if (ro < sizeof(uint32_t) || (ro % sizeof(void*)) != 0ULL || ro + sizeof(void*) > (uint64_t)te->desc.size) {
                    snprintf(err_buf, err_cap, "invalid bytecode: enum variant ref_offset out of bounds");
                    ykvm_free_module(mod);
                    return NULL;
                }
            }
            for (uint32_t si = 0; si < te->enum_variants[vi].sub_field_count; ++si) {
                uint32_t stidx = te->enum_variant_storage[vi].sub_field_type_indices[si];
                if (stidx >= mod->type_count || te->enum_variant_storage[vi].sub_fields[si].count == 0u || te->enum_variant_storage[vi].sub_fields[si].count > 100000000u) {
                    snprintf(err_buf, err_cap, "invalid bytecode: enum variant sub_field type index or count out of range");
                    ykvm_free_module(mod);
                    return NULL;
                }
                te->enum_variant_storage[vi].sub_fields[si].desc = &mod->types[stidx].desc;
                uint64_t ssz = (uint64_t)mod->types[stidx].desc.size;
                uint64_t span = (uint64_t)(te->enum_variant_storage[vi].sub_fields[si].count - 1u) * (uint64_t)te->enum_variant_storage[vi].sub_fields[si].stride + ssz;
                if ((uint64_t)te->enum_variant_storage[vi].sub_fields[si].offset < sizeof(uint32_t) || (uint64_t)te->enum_variant_storage[vi].sub_fields[si].offset + span > (uint64_t)te->desc.size) {
                    snprintf(err_buf, err_cap, "invalid bytecode: enum variant sub_field span exceeds enum size");
                    ykvm_free_module(mod);
                    return NULL;
                }
            }
        }
    }

    if (!read_u32(&r, &mod->const_count) || mod->const_count > 10000000u || (size_t)mod->const_count > (r.size - r.pos) / 5u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad constant pool count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->const_count > 0) {
        mod->consts = (YkVmConstEntry*)calloc(mod->const_count, sizeof(YkVmConstEntry));
        if (mod->consts == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t ci = 0; ci < mod->const_count; ++ci) {
            if (!read_u8(&r, &mod->consts[ci].kind)) {
                snprintf(err_buf, err_cap, "invalid bytecode: truncated constant");
                ykvm_free_module(mod);
                return NULL;
            }
            if (mod->consts[ci].kind == 0) {
                if (!read_u64(&r, &mod->consts[ci].u64_val)) {
                    snprintf(err_buf, err_cap, "invalid bytecode: truncated numeric constant");
                    ykvm_free_module(mod);
                    return NULL;
                }
            } else if (mod->consts[ci].kind == 1 || mod->consts[ci].kind == 2) {
                /* 1 = 字符串常量（装载时物化为堆字符串），2 = 诊断标签（只供运行时错误信息使用，不物化） */
                uint32_t slen = 0;
                if (!read_u32(&r, &slen)) {
                    snprintf(err_buf, err_cap, "invalid bytecode: truncated string constant length");
                    ykvm_free_module(mod);
                    return NULL;
                }
                mod->consts[ci].str_len = slen;
                mod->consts[ci].str_val = read_string_ex(&r, slen, 1);
                if (mod->consts[ci].str_val == NULL) {
                    snprintf(err_buf, err_cap, "invalid bytecode: truncated or invalid UTF-8 string constant");
                    ykvm_free_module(mod);
                    return NULL;
                }
            } else {
                snprintf(err_buf, err_cap, "invalid bytecode: unknown constant kind");
                ykvm_free_module(mod);
                return NULL;
            }
        }
    }

    if (!read_u32(&r, &mod->native_count) || mod->native_count > 100000u || (size_t)mod->native_count > (r.size - r.pos) / 14u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad native count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->native_count > 0) {
        mod->natives = (YkNativeReqDesc*)calloc(mod->native_count, sizeof(YkNativeReqDesc));
        if (mod->natives == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t ni = 0; ni < mod->native_count; ++ni) {
            YkNativeReqDesc* nr = &mod->natives[ni];
            if (!read_cstr_opt(&r, &nr->name, 0) || nr->name[0] == '\0' || !read_u8(&r, &nr->is_val) || !read_u8(&r, &nr->is_suspend) || (unsigned)nr->is_val + nr->is_suspend > 1u || !read_u32(&r, &nr->param_count) ||
                nr->param_count > 65535u || (nr->is_val && nr->param_count) || (size_t)nr->param_count > (r.size - r.pos) / 4u) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad native requirement header");
                ykvm_free_module(mod);
                return NULL;
            }
            if (nr->param_count > 0u) {
                const char** psigs = (const char**)calloc(nr->param_count, sizeof(const char*));
                if (psigs == NULL) {
                    snprintf(err_buf, err_cap, "out of memory");
                    ykvm_free_module(mod);
                    return NULL;
                }
                nr->param_type_sigs = psigs;
                for (uint32_t pi = 0u; pi < nr->param_count; ++pi) {
                    if (!read_cstr_opt(&r, &psigs[pi], 0) || psigs[pi][0] == '\0') {
                        snprintf(err_buf, err_cap, "invalid bytecode: bad native parameter signature");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                }
            }
            if (!read_cstr_opt(&r, &nr->ret_type_sig, 0) || nr->ret_type_sig[0] == '\0') {
                snprintf(err_buf, err_cap, "invalid bytecode: bad native return signature");
                ykvm_free_module(mod);
                return NULL;
            }
        }
    }

    if (!read_u32(&r, &mod->external_count) || mod->external_count > 100000u || (size_t)mod->external_count > (r.size - r.pos) / 10u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad external count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->external_count > 0) {
        mod->externals = (YkVmExternalImport*)calloc(mod->external_count, sizeof(YkVmExternalImport));
        if (mod->externals == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t ei = 0; ei < mod->external_count; ++ei) {
            uint32_t dlen = 0;
            uint32_t slen = 0;
            if (!read_u32(&r, &dlen)) {
                snprintf(err_buf, err_cap, "invalid bytecode: truncated external dll name");
                ykvm_free_module(mod);
                return NULL;
            }
            mod->externals[ei].dll_name = read_string(&r, dlen);
            if (mod->externals[ei].dll_name == NULL || mod->externals[ei].dll_name[0] == '\0' || !read_u32(&r, &slen)) {
                snprintf(err_buf, err_cap, "invalid bytecode: truncated external symbol name");
                ykvm_free_module(mod);
                return NULL;
            }
            mod->externals[ei].symbol_name = read_string(&r, slen);
            if (mod->externals[ei].symbol_name == NULL || mod->externals[ei].symbol_name[0] == '\0') {
                snprintf(err_buf, err_cap, "invalid bytecode: empty external symbol name");
                ykvm_free_module(mod);
                return NULL;
            }
        }
    }

    if (!read_u32(&r, &mod->global_count) || !read_u32(&r, &mod->func_count) || !read_i32(&r, &mod->init_func_index) || !read_i32(&r, &mod->main_func_index)) {
        snprintf(err_buf, err_cap, "invalid bytecode: truncated header counts");
        ykvm_free_module(mod);
        return NULL;
    }

    if ((mod->init_func_index != -1 && (mod->init_func_index < 0 || (uint32_t)mod->init_func_index >= mod->func_count)) || (mod->main_func_index != -1 && (mod->main_func_index < 0 || (uint32_t)mod->main_func_index >= mod->func_count))) {
        snprintf(err_buf, err_cap, "invalid bytecode: entry function index out of range");
        ykvm_free_module(mod);
        return NULL;
    }

    mod->global_agg_align = 16u;
    if (mod->global_count > 0) {
        if (mod->global_count > 1000000u || (size_t)mod->global_count > (r.size - r.pos) / 22u) {
            snprintf(err_buf, err_cap, "invalid bytecode: global count out of bounds");
            ykvm_free_module(mod);
            return NULL;
        }
        mod->global_type_indices = (uint32_t*)calloc(mod->global_count, sizeof(uint32_t));
        mod->global_explicit_aligns = (uint32_t*)calloc(mod->global_count, sizeof(uint32_t));
        mod->global_descs = (YkVmGlobalDesc*)calloc(mod->global_count, sizeof(YkVmGlobalDesc));
        mod->global_agg_offsets = (size_t*)calloc(mod->global_count, sizeof(size_t));
        if (mod->global_type_indices == NULL || mod->global_explicit_aligns == NULL || mod->global_descs == NULL || mod->global_agg_offsets == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        size_t agg_off = 0;
        size_t max_align = 16u;
        for (uint32_t gi = 0; gi < mod->global_count; ++gi) {
            uint32_t tidx = 0;
            uint32_t exp_align = 0;
            const char* gname = NULL;
            const char* nname = NULL;
            const char* tsig = NULL;
            if (!read_u32(&r, &tidx) || tidx >= mod->type_count || !read_u32(&r, &exp_align) || !read_cstr_opt(&r, &gname, 0) || !read_u8(&r, &mod->global_descs[gi].is_native_val) || mod->global_descs[gi].is_native_val > 1u ||
                !read_u8(&r, &mod->global_descs[gi].allows_null) || mod->global_descs[gi].allows_null > 1u || !read_cstr_opt(&r, &nname, 1) || !read_cstr_opt(&r, &tsig, 0) || tsig[0] == '\0') {
                free((void*)gname);
                free((void*)nname);
                free((void*)tsig);
                snprintf(err_buf, err_cap, "invalid bytecode: bad global metadata");
                ykvm_free_module(mod);
                return NULL;
            }
            mod->global_descs[gi].name = (char*)gname;
            mod->global_descs[gi].native_name = (char*)nname;
            mod->global_descs[gi].type_sig = (char*)tsig;
            if (mod->global_descs[gi].is_native_val != 0u && (mod->global_descs[gi].native_name == NULL || mod->global_descs[gi].native_name[0] == '\0')) {
                snprintf(err_buf, err_cap, "invalid bytecode: empty @Native val key");
                ykvm_free_module(mod);
                return NULL;
            }
            if (exp_align > 4096u || (exp_align != 0u && (exp_align & (exp_align - 1u)) != 0u)) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad global alignment");
                ykvm_free_module(mod);
                return NULL;
            }
            mod->global_type_indices[gi] = tidx;
            mod->global_explicit_aligns[gi] = exp_align;
            const YkTypeDesc* td = &mod->types[tidx].desc;
            if (is_agg_type_kind(td->kind)) {
                size_t ga = td->align > 0 ? (size_t)td->align : 1u;
                if ((size_t)exp_align > ga) {
                    ga = (size_t)exp_align;
                }
                if (ga > max_align) {
                    max_align = ga;
                }
                agg_off = align_up_sz(agg_off, ga);
                mod->global_agg_offsets[gi] = agg_off;
                agg_off += (td->size > 0 ? td->size : 1u);
            }
        }
        mod->global_agg_size = agg_off;
        mod->global_agg_align = max_align;
    }

    if (!read_u32(&r, &mod->singleton_count) || mod->singleton_count > 1000000u || (size_t)mod->singleton_count > (r.size - r.pos) / 8u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad singleton count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->singleton_count > 0) {
        mod->singletons = (YkVmSingleton*)calloc(mod->singleton_count, sizeof(YkVmSingleton));
        if (mod->singletons == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t si = 0; si < mod->singleton_count; ++si) {
            uint32_t slen = 0;
            if (!read_u32(&r, &slen)) {
                snprintf(err_buf, err_cap, "invalid bytecode: truncated singleton name");
                ykvm_free_module(mod);
                return NULL;
            }
            mod->singletons[si].name = read_string(&r, slen);
            if (mod->singletons[si].name == NULL || !read_u32(&r, &mod->singletons[si].init_func_idx) || mod->singletons[si].init_func_idx >= mod->func_count) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad singleton entry");
                ykvm_free_module(mod);
                return NULL;
            }
        }
    }

    if (mod->func_count > 0) {
        if (mod->func_count > 1000000u || (size_t)mod->func_count > (r.size - r.pos) / 35u) {
            snprintf(err_buf, err_cap, "invalid bytecode: function count out of bounds");
            ykvm_free_module(mod);
            return NULL;
        }
        mod->funcs = (YkVmFunction*)calloc(mod->func_count, sizeof(YkVmFunction));
        if (mod->funcs == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }

        for (uint32_t i = 0; i < mod->func_count; ++i) {
            YkVmFunction* fn = &mod->funcs[i];
            fn->mig_closure_env_type_idx = UINT32_MAX;
            uint32_t name_len = 0;
            if (!read_u32(&r, &name_len)) {
                snprintf(err_buf, err_cap, "invalid bytecode: truncated function header");
                ykvm_free_module(mod);
                return NULL;
            }
            fn->name = read_string(&r, name_len);
            if (fn->name == NULL || !read_str(&r, &fn->closure_type_sig, NULL) || !read_u32(&r, &fn->file_index) || !read_u32(&r, &fn->ret_type_idx) || !read_u8(&r, &fn->first_param_mut_ref) || !read_u8(&r, &fn->is_native) ||
                fn->is_native > 1u || !read_u32(&r, &fn->native_index) || !read_u8(&r, &fn->is_external) || fn->is_external > 1u || !read_u32(&r, &fn->external_index) || !read_u16(&r, &fn->param_count) || !read_u16(&r, &fn->reg_count) ||
                !read_u32(&r, &fn->insn_count) || !read_u32(&r, &fn->line_count)) {
                snprintf(err_buf, err_cap, "invalid bytecode: truncated function metadata");
                ykvm_free_module(mod);
                return NULL;
            }
            if (fn->is_external && (fn->external_index >= mod->external_count || fn->param_count > 24u)) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad external function entry");
                ykvm_free_module(mod);
                return NULL;
            }
            if (fn->file_index < mod->file_count) {
                fn->func_info.file = mod->files[fn->file_index];
            } else {
                fn->func_info.file = "";
            }
            fn->func_info.name = fn->name;

            fn->agg_frame_align = 1u;
            if (fn->reg_count > 0) {
                if ((size_t)fn->reg_count > (r.size - r.pos) / 4u) {
                    snprintf(err_buf, err_cap, "invalid bytecode: truncated local register table");
                    ykvm_free_module(mod);
                    return NULL;
                }
                fn->local_type_indices = (uint32_t*)calloc(fn->reg_count, sizeof(uint32_t));
                fn->reg_agg_offsets = (size_t*)calloc(fn->reg_count, sizeof(size_t));
                if (fn->local_type_indices == NULL || fn->reg_agg_offsets == NULL) {
                    snprintf(err_buf, err_cap, "out of memory");
                    ykvm_free_module(mod);
                    return NULL;
                }
                size_t agg_off = 0;
                size_t max_agg_align = 1u;
                for (uint16_t ri = 0; ri < fn->reg_count; ++ri) {
                    uint32_t tidx = 0;
                    if (!read_u32(&r, &tidx) || tidx >= mod->type_count) {
                        snprintf(err_buf, err_cap, "invalid bytecode: bad local type index");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                    fn->local_type_indices[ri] = tidx;
                    const YkTypeDesc* td = &mod->types[tidx].desc;
                    if (is_agg_type_kind(td->kind) && !(ri == 0 && fn->first_param_mut_ref)) {
                        size_t al = td->align > 0 ? (size_t)td->align : 1u;
                        if (al > 4096u || (al & (al - 1u)) != 0u) {
                            al = 16u;
                        }
                        if (al > max_agg_align) {
                            max_agg_align = al;
                        }
                        agg_off = align_up_sz(agg_off, al);
                        fn->reg_agg_offsets[ri] = agg_off;
                        agg_off += (td->size > 0 ? td->size : 1u);
                    }
                }
                fn->agg_frame_size = agg_off;
                fn->agg_frame_align = max_agg_align;
            }
            if (fn->is_external && fn->param_count > 0) {
                fn->external_param_modes = (uint8_t*)calloc(fn->param_count, sizeof(uint8_t));
                if (fn->external_param_modes == NULL) {
                    snprintf(err_buf, err_cap, "out of memory");
                    ykvm_free_module(mod);
                    return NULL;
                }
                for (uint16_t pi = 0; pi < fn->param_count; ++pi) {
                    if (!read_u8(&r, &fn->external_param_modes[pi]) || fn->external_param_modes[pi] > (uint8_t)YK_EXT_PARAM_MUT_PTR_SLICE) {
                        snprintf(err_buf, err_cap, "invalid bytecode: bad external parameter mode");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                }
            }

            if (fn->insn_count > 0) {
                if ((size_t)fn->insn_count > (r.size - r.pos) / 8u) {
                    snprintf(err_buf, err_cap, "invalid bytecode: truncated instruction stream");
                    ykvm_free_module(mod);
                    return NULL;
                }
                fn->insns = (uint64_t*)malloc(sizeof(uint64_t) * fn->insn_count);
                if (fn->insns == NULL) {
                    snprintf(err_buf, err_cap, "out of memory");
                    ykvm_free_module(mod);
                    return NULL;
                }
                for (uint32_t pc = 0; pc < fn->insn_count; ++pc) {
                    if (!read_u64(&r, &fn->insns[pc])) {
                        snprintf(err_buf, err_cap, "invalid bytecode: truncated instruction");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                }
            }

            if (fn->line_count > 0) {
                if ((size_t)fn->line_count > (r.size - r.pos) / 8u) {
                    snprintf(err_buf, err_cap, "invalid bytecode: truncated line table");
                    ykvm_free_module(mod);
                    return NULL;
                }
                fn->lines = (YkVmLineEntry*)malloc(sizeof(YkVmLineEntry) * fn->line_count);
                if (fn->lines == NULL) {
                    snprintf(err_buf, err_cap, "out of memory");
                    ykvm_free_module(mod);
                    return NULL;
                }
                for (uint32_t li = 0; li < fn->line_count; ++li) {
                    if (!read_u32(&r, &fn->lines[li].pc) || !read_u32(&r, &fn->lines[li].line)) {
                        snprintf(err_buf, err_cap, "invalid bytecode: truncated line entry");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                }
            }
        }
    }

    if (!read_u32(&r, &mod->call_sig_count) || mod->call_sig_count > 1000000u || (size_t)mod->call_sig_count > (r.size - r.pos) / 6u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad call signature count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->call_sig_count > 0) {
        mod->call_sigs = (YkVmCallSig*)calloc(mod->call_sig_count, sizeof(YkVmCallSig));
        if (mod->call_sigs == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t ci = 0; ci < mod->call_sig_count; ++ci) {
            YkVmCallSig* sig = &mod->call_sigs[ci];
            if (!read_u32(&r, &sig->ret_type_idx) || sig->ret_type_idx >= mod->type_count || !read_u8(&r, &sig->param_count) || !read_u8(&r, &sig->is_suspend) || sig->is_suspend > 1u || (size_t)sig->param_count > (r.size - r.pos) / 4u) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad call signature entry");
                ykvm_free_module(mod);
                return NULL;
            }
            if (sig->param_count > 0) {
                sig->param_type_indices = (uint32_t*)malloc(sizeof(uint32_t) * sig->param_count);
                if (sig->param_type_indices == NULL) {
                    snprintf(err_buf, err_cap, "out of memory");
                    ykvm_free_module(mod);
                    return NULL;
                }
                for (uint16_t pi = 0; pi < sig->param_count; ++pi) {
                    if (!read_u32(&r, &sig->param_type_indices[pi]) || sig->param_type_indices[pi] >= mod->type_count) {
                        snprintf(err_buf, err_cap, "invalid bytecode: bad call signature param type");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                }
            }
        }
    }

    /* 跨模块依赖表、导出函数契约表、导入函数表、类型布局契约表与体契约表 */
    if (!read_u32(&r, &mod->dep_count) || mod->dep_count > 100000u || (size_t)mod->dep_count > (r.size - r.pos) / 5u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad dependency count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->dep_count > 0u) {
        mod->dep_names = (char**)calloc(mod->dep_count, sizeof(char*));
        if (mod->dep_names == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t i = 0u; i < mod->dep_count; ++i) {
            if (!read_str(&r, &mod->dep_names[i], NULL) || mod->dep_names[i][0] == '\0') {
                snprintf(err_buf, err_cap, "invalid bytecode: bad dependency module name");
                ykvm_free_module(mod);
                return NULL;
            }
        }
    }

    if (!read_u32(&r, &mod->export_func_count) || mod->export_func_count > 1000000u || (size_t)mod->export_func_count > (r.size - r.pos) / 17u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad export function count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->export_func_count > 0u) {
        mod->export_funcs = (YkVmExportFunc*)calloc(mod->export_func_count, sizeof(YkVmExportFunc));
        if (mod->export_funcs == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t i = 0u; i < mod->export_func_count; ++i) {
            if (!read_str(&r, &mod->export_funcs[i].symbol_key, NULL) || mod->export_funcs[i].symbol_key[0] == '\0' || !read_u64(&r, &mod->export_funcs[i].sig_hash) || !read_u32(&r, &mod->export_funcs[i].func_idx) ||
                mod->export_funcs[i].func_idx >= mod->func_count) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad export function entry");
                ykvm_free_module(mod);
                return NULL;
            }
        }
    }

    if (!read_u32(&r, &mod->import_func_count) || mod->import_func_count > 1000000u || (size_t)mod->import_func_count > (r.size - r.pos) / 27u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad import function count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->import_func_count > 0u) {
        mod->import_funcs = (YkVmImportFunc*)calloc(mod->import_func_count, sizeof(YkVmImportFunc));
        if (mod->import_funcs == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t i = 0u; i < mod->import_func_count; ++i) {
            if (!read_str(&r, &mod->import_funcs[i].module_name, NULL) || mod->import_funcs[i].module_name[0] == '\0' || !read_str(&r, &mod->import_funcs[i].symbol_key, NULL) || mod->import_funcs[i].symbol_key[0] == '\0' ||
                !read_u64(&r, &mod->import_funcs[i].sig_hash) || !read_u32(&r, &mod->import_funcs[i].call_sig_idx) || !read_u8(&r, &mod->import_funcs[i].first_param_mut_ref) || mod->import_funcs[i].first_param_mut_ref > 1u ||
                !read_u32(&r, &mod->import_funcs[i].mut_ptr_mask) || mod->import_funcs[i].call_sig_idx >= mod->call_sig_count) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad import function entry");
                ykvm_free_module(mod);
                return NULL;
            }
        }
    }

    {
        uint32_t* counts[4] = {&mod->export_type_contract_count, &mod->import_type_contract_count, &mod->export_body_contract_count, &mod->import_body_contract_count};
        YkVmContractEntry** tables[4] = {&mod->export_type_contracts, &mod->import_type_contracts, &mod->export_body_contracts, &mod->import_body_contracts};
        for (int ti = 0; ti < 4; ++ti) {
            if (!read_u32(&r, counts[ti]) || *counts[ti] > 1000000u || (size_t)(*counts[ti]) > (r.size - r.pos) / 18u) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad contract table count");
                ykvm_free_module(mod);
                return NULL;
            }
            if (*counts[ti] > 0u) {
                *tables[ti] = (YkVmContractEntry*)calloc(*counts[ti], sizeof(YkVmContractEntry));
                if (*tables[ti] == NULL) {
                    snprintf(err_buf, err_cap, "out of memory");
                    ykvm_free_module(mod);
                    return NULL;
                }
                for (uint32_t ci = 0u; ci < *counts[ti]; ++ci) {
                    if (!read_str(&r, &(*tables[ti])[ci].module_name, NULL) || (*tables[ti])[ci].module_name[0] == '\0' || !read_str(&r, &(*tables[ti])[ci].key, NULL) || (*tables[ti])[ci].key[0] == '\0' ||
                        !read_u64(&r, &(*tables[ti])[ci].hash)) {
                        snprintf(err_buf, err_cap, "invalid bytecode: bad contract table entry");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                }
            }
        }
    }

    if (!read_u32(&r, &mod->host_type_count) || mod->host_type_count > 1000000u || (size_t)mod->host_type_count > (r.size - r.pos) / 40u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad host type contract count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->host_type_count > 0u) {
        mod->host_types = (YkTypeContractDesc*)calloc(mod->host_type_count, sizeof(YkTypeContractDesc));
        if (mod->host_types == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t ti = 0u; ti < mod->host_type_count; ++ti) {
            YkTypeContractDesc* ht = &mod->host_types[ti];
            if (!read_cstr_opt(&r, &ht->qualified_name, 0) || ht->qualified_name[0] == '\0' || !read_u8(&r, &ht->kind) || ht->kind < 1u || ht->kind > 4u || !read_u32(&r, &ht->flags) || !read_u64(&r, &ht->type_id) ||
                !read_u32(&r, &ht->size) || !read_u32(&r, &ht->align) || !is_pow2_align(ht->align, 4096u) || !read_u64(&r, &ht->layout_hash) || !read_u32(&r, &ht->field_count) || ht->field_count > 65535u ||
                (size_t)ht->field_count > (r.size - r.pos) / 21u) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad host type contract entry");
                ykvm_free_module(mod);
                return NULL;
            }
            if (ht->field_count > 0u) {
                YkTypeFieldContractDesc* fields = (YkTypeFieldContractDesc*)calloc(ht->field_count, sizeof(YkTypeFieldContractDesc));
                if (fields == NULL) {
                    snprintf(err_buf, err_cap, "out of memory");
                    ykvm_free_module(mod);
                    return NULL;
                }
                ht->fields = fields;
                for (uint32_t fi = 0u; fi < ht->field_count; ++fi) {
                    if (!read_field_contract_desc(&r, &fields[fi]) || (ht->size > 0u && (uint64_t)fields[fi].offset + (uint64_t)fields[fi].size > (uint64_t)ht->size)) {
                        snprintf(err_buf, err_cap, "invalid bytecode: bad host type field contract");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                }
            }
            if (!read_u32(&r, &ht->enum_payload_offset) || !read_u32(&r, &ht->variant_count) || ht->variant_count > 65535u || (size_t)ht->variant_count > (r.size - r.pos) / 13u) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad host enum variant count");
                ykvm_free_module(mod);
                return NULL;
            }
            if (ht->variant_count > 0u) {
                YkEnumVariantContractDesc* vars = (YkEnumVariantContractDesc*)calloc(ht->variant_count, sizeof(YkEnumVariantContractDesc));
                if (vars == NULL) {
                    snprintf(err_buf, err_cap, "out of memory");
                    ykvm_free_module(mod);
                    return NULL;
                }
                ht->variants = vars;
                for (uint32_t vi = 0u; vi < ht->variant_count; ++vi) {
                    if (!read_cstr_opt(&r, &vars[vi].name, 0) || vars[vi].name[0] == '\0' || !read_u32(&r, &vars[vi].ordinal) || !read_u32(&r, &vars[vi].payload_field_count) || vars[vi].payload_field_count > 65535u ||
                        (size_t)vars[vi].payload_field_count > (r.size - r.pos) / 21u) {
                        snprintf(err_buf, err_cap, "invalid bytecode: bad host enum variant contract");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                    if (vars[vi].payload_field_count > 0u) {
                        YkTypeFieldContractDesc* pfields = (YkTypeFieldContractDesc*)calloc(vars[vi].payload_field_count, sizeof(YkTypeFieldContractDesc));
                        if (pfields == NULL) {
                            snprintf(err_buf, err_cap, "out of memory");
                            ykvm_free_module(mod);
                            return NULL;
                        }
                        vars[vi].payload_fields = pfields;
                        for (uint32_t pfi = 0u; pfi < vars[vi].payload_field_count; ++pfi) {
                            if (!read_field_contract_desc(&r, &pfields[pfi]) || (ht->size > 0u && (uint64_t)pfields[pfi].offset + (uint64_t)pfields[pfi].size > (uint64_t)ht->size)) {
                                snprintf(err_buf, err_cap, "invalid bytecode: bad host enum payload field contract");
                                ykvm_free_module(mod);
                                return NULL;
                            }
                        }
                    }
                }
            }
            if (!read_u32(&r, &ht->ctor_count) || ht->ctor_count > 65535u || (size_t)ht->ctor_count > (r.size - r.pos) / 9u) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad host ctor count");
                ykvm_free_module(mod);
                return NULL;
            }
            if (ht->ctor_count > 0u) {
                YkTypeCtorContractDesc* ctors = (YkTypeCtorContractDesc*)calloc(ht->ctor_count, sizeof(YkTypeCtorContractDesc));
                if (ctors == NULL) {
                    snprintf(err_buf, err_cap, "out of memory");
                    ykvm_free_module(mod);
                    return NULL;
                }
                ht->ctors = ctors;
                for (uint32_t ci = 0u; ci < ht->ctor_count; ++ci) {
                    if (!read_u32(&r, &ctors[ci].param_count) || ctors[ci].param_count > 65535u || (size_t)ctors[ci].param_count > (r.size - r.pos) / 5u) {
                        snprintf(err_buf, err_cap, "invalid bytecode: bad host ctor param count");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                    if (ctors[ci].param_count > 0u) {
                        const char** psigs = (const char**)calloc(ctors[ci].param_count, sizeof(const char*));
                        if (psigs == NULL) {
                            snprintf(err_buf, err_cap, "out of memory");
                            ykvm_free_module(mod);
                            return NULL;
                        }
                        ctors[ci].param_type_sigs = psigs;
                        for (uint32_t pi = 0u; pi < ctors[ci].param_count; ++pi) {
                            if (!read_cstr_opt(&r, &psigs[pi], 0) || psigs[pi][0] == '\0') {
                                snprintf(err_buf, err_cap, "invalid bytecode: bad host ctor param signature");
                                ykvm_free_module(mod);
                                return NULL;
                            }
                        }
                    }
                    if (!read_cstr_opt(&r, &ctors[ci].export_symbol_key, 1) || !read_u8(&r, &ctors[ci].has_hidden_context) || ctors[ci].has_hidden_context > 1u) {
                        snprintf(err_buf, err_cap, "invalid bytecode: bad host ctor symbol key");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                }
            }
            if (!read_u32(&r, &ht->prop_count) || ht->prop_count > 65535u || (size_t)ht->prop_count > (r.size - r.pos) / 19u) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad host prop count");
                ykvm_free_module(mod);
                return NULL;
            }
            if (ht->prop_count > 0u) {
                YkTypePropContractDesc* props = (YkTypePropContractDesc*)calloc(ht->prop_count, sizeof(YkTypePropContractDesc));
                if (props == NULL) {
                    snprintf(err_buf, err_cap, "out of memory");
                    ykvm_free_module(mod);
                    return NULL;
                }
                ht->props = props;
                for (uint32_t pi = 0u; pi < ht->prop_count; ++pi) {
                    if (!read_cstr_opt(&r, &props[pi].name, 0) || props[pi].name[0] == '\0' || !read_cstr_opt(&r, &props[pi].type_sig, 0) || props[pi].type_sig[0] == '\0' || !read_u8(&r, &props[pi].has_public_setter) ||
                        props[pi].has_public_setter > 1u || !read_cstr_opt(&r, &props[pi].getter_symbol_key, 1) || !read_cstr_opt(&r, &props[pi].setter_symbol_key, 1) || !read_u8(&r, &props[pi].getter_has_hidden_context) ||
                        props[pi].getter_has_hidden_context > 1u || !read_u8(&r, &props[pi].setter_has_hidden_context) || props[pi].setter_has_hidden_context > 1u) {
                        snprintf(err_buf, err_cap, "invalid bytecode: bad host property contract");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                }
            }
            if (!read_u32(&r, &ht->method_count) || ht->method_count > 65535u || (size_t)ht->method_count > (r.size - r.pos) / 18u) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad host method count");
                ykvm_free_module(mod);
                return NULL;
            }
            if (ht->method_count > 0u) {
                YkTypeMethodContractDesc* methods = (YkTypeMethodContractDesc*)calloc(ht->method_count, sizeof(YkTypeMethodContractDesc));
                if (methods == NULL) {
                    snprintf(err_buf, err_cap, "out of memory");
                    ykvm_free_module(mod);
                    return NULL;
                }
                ht->methods = methods;
                for (uint32_t mi = 0u; mi < ht->method_count; ++mi) {
                    if (!read_cstr_opt(&r, &methods[mi].name, 0) || methods[mi].name[0] == '\0' || !read_u32(&r, &methods[mi].param_count) || methods[mi].param_count > 65535u || (size_t)methods[mi].param_count > (r.size - r.pos) / 5u) {
                        snprintf(err_buf, err_cap, "invalid bytecode: bad host method contract");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                    if (methods[mi].param_count > 0u) {
                        const char** psigs = (const char**)calloc(methods[mi].param_count, sizeof(const char*));
                        if (psigs == NULL) {
                            snprintf(err_buf, err_cap, "out of memory");
                            ykvm_free_module(mod);
                            return NULL;
                        }
                        methods[mi].param_type_sigs = psigs;
                        for (uint32_t pi = 0u; pi < methods[mi].param_count; ++pi) {
                            if (!read_cstr_opt(&r, &psigs[pi], 0) || psigs[pi][0] == '\0') {
                                snprintf(err_buf, err_cap, "invalid bytecode: bad host method param signature");
                                ykvm_free_module(mod);
                                return NULL;
                            }
                        }
                    }
                    if (!read_cstr_opt(&r, &methods[mi].ret_type_sig, 0) || methods[mi].ret_type_sig[0] == '\0' || !read_u8(&r, &methods[mi].is_mutating) || methods[mi].is_mutating > 1u ||
                        !read_cstr_opt(&r, &methods[mi].export_symbol_key, 1) || !read_u8(&r, &methods[mi].has_hidden_context) || methods[mi].has_hidden_context > 1u) {
                        snprintf(err_buf, err_cap, "invalid bytecode: bad host method return signature");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                }
            }
            uint32_t val_gc_tidx = 0u;
            uint32_t val_arr_tidx = 0u;
            if (!read_u32(&r, &val_gc_tidx) || !read_u32(&r, &val_arr_tidx)) {
                snprintf(err_buf, err_cap, "invalid bytecode: truncated host type runtime descriptor indices");
                ykvm_free_module(mod);
                return NULL;
            }
            if (val_gc_tidx != 0u) {
                if (val_gc_tidx >= mod->type_count) {
                    snprintf(err_buf, err_cap, "invalid bytecode: host type value_gc_desc index out of range");
                    ykvm_free_module(mod);
                    return NULL;
                }
                ht->value_gc_desc = &mod->types[val_gc_tidx].desc;
            }
            if (val_arr_tidx != 0u) {
                if (val_arr_tidx >= mod->type_count || mod->types[val_arr_tidx].desc.kind != YK_TYPE_RAW_ARRAY) {
                    snprintf(err_buf, err_cap, "invalid bytecode: host type array_type_desc index out of range");
                    ykvm_free_module(mod);
                    return NULL;
                }
                ht->array_type_desc = &mod->types[val_arr_tidx].desc;
            }
        }
    }

    if (!read_u32(&r, &mod->value_array_desc_count) || mod->value_array_desc_count > 100000u || (size_t)mod->value_array_desc_count > (r.size - r.pos) / 9u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad value array descriptor count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->value_array_desc_count > 0u) {
        mod->value_array_descs = (YkValueArrayDesc*)calloc(mod->value_array_desc_count, sizeof(YkValueArrayDesc));
        if (mod->value_array_descs == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t vi = 0u; vi < mod->value_array_desc_count; ++vi) {
            uint32_t arr_tidx = 0u;
            if (!read_cstr_opt(&r, &mod->value_array_descs[vi].elem_type_sig, 0) || mod->value_array_descs[vi].elem_type_sig[0] == '\0' || !read_u32(&r, &arr_tidx)) {
                snprintf(err_buf, err_cap, "invalid bytecode: truncated value array descriptor");
                ykvm_free_module(mod);
                return NULL;
            }
            if (arr_tidx == 0u || arr_tidx >= mod->type_count || mod->types[arr_tidx].desc.kind != YK_TYPE_RAW_ARRAY) {
                snprintf(err_buf, err_cap, "invalid bytecode: value array descriptor index out of range");
                ykvm_free_module(mod);
                return NULL;
            }
            mod->value_array_descs[vi].array_type_desc = &mod->types[arr_tidx].desc;
        }
    }

    if (!read_u32(&r, &mod->callback_sig_count) || mod->callback_sig_count > 65535u || (size_t)mod->callback_sig_count > (r.size - r.pos) / 11u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad callback signature count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->callback_sig_count > 0u) {
        mod->callback_sigs = (YkCallbackSigDesc*)calloc(mod->callback_sig_count, sizeof(YkCallbackSigDesc));
        mod->callback_sig_params = (YkCallbackParamDesc**)calloc(mod->callback_sig_count, sizeof(YkCallbackParamDesc*));
        if (mod->callback_sigs == NULL || mod->callback_sig_params == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t ci = 0u; ci < mod->callback_sig_count; ++ci) {
            YkCallbackSigDesc* cs = &mod->callback_sigs[ci];
            if (!read_u8(&r, &cs->param_count) || cs->param_count > YK_CALLBACK_MAX_PARAMS || !read_u8(&r, &cs->ret_kind) || cs->ret_kind > (uint8_t)YK_TYPE_CALLBACK_HANDLE || !read_u8(&r, &cs->ret_hfa_kind) ||
                !read_u8(&r, &cs->ret_hfa_count) || !read_u8(&r, &cs->ret_align) || !is_pow2_align(cs->ret_align, 16u) || !read_u16(&r, &cs->ret_size) || !read_u16(&r, &cs->args_frame_size) || !read_u16(&r, &cs->args_frame_align) ||
                !is_pow2_align(cs->args_frame_align, 16u)) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad or truncated callback signature header");
                ykvm_free_module(mod);
                return NULL;
            }
            if (cs->args_frame_size > 512u || cs->ret_size > 16u) {
                snprintf(err_buf, err_cap, "invalid bytecode: callback signature frame or return size exceeds ABI limit");
                ykvm_free_module(mod);
                return NULL;
            }
            if (cs->param_count > 0u) {
                if ((size_t)cs->param_count > (r.size - r.pos) / 8u) {
                    snprintf(err_buf, err_cap, "invalid bytecode: truncated callback parameter table");
                    ykvm_free_module(mod);
                    return NULL;
                }
                YkCallbackParamDesc* ps = (YkCallbackParamDesc*)calloc(cs->param_count, sizeof(YkCallbackParamDesc));
                if (ps == NULL) {
                    snprintf(err_buf, err_cap, "out of memory");
                    ykvm_free_module(mod);
                    return NULL;
                }
                mod->callback_sig_params[ci] = ps;
                cs->params = ps;
                for (uint32_t pi = 0u; pi < (uint32_t)cs->param_count; ++pi) {
                    if (!read_u8(&r, &ps[pi].kind) || ps[pi].kind > (uint8_t)YK_TYPE_CALLBACK_HANDLE || !read_u8(&r, &ps[pi].hfa_kind) || !read_u8(&r, &ps[pi].hfa_count) || !read_u8(&r, &ps[pi].align) || !is_pow2_align(ps[pi].align, 16u) ||
                        !read_u16(&r, &ps[pi].size) || !read_u16(&r, &ps[pi].frame_offset)) {
                        snprintf(err_buf, err_cap, "invalid bytecode: truncated or invalid callback parameter descriptor");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                    if (ps[pi].size == 0u || ps[pi].size > 16u || (uint32_t)ps[pi].frame_offset + (uint32_t)ps[pi].size > (uint32_t)cs->args_frame_size) {
                        snprintf(err_buf, err_cap, "invalid bytecode: callback parameter offset/size out of bounds");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                }
            }
        }
    }

    /* .ykb 2.0：顶层函数宿主解析契约表与专用单元测试入口表（B8-7） */
    if (!read_u32(&r, &mod->host_func_count) || mod->host_func_count > 1000000u || (size_t)mod->host_func_count > (r.size - r.pos) / 31u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad host export function count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->host_func_count > 0u) {
        mod->host_funcs = (YkHostExportFuncDesc*)calloc(mod->host_func_count, sizeof(YkHostExportFuncDesc));
        if (mod->host_funcs == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t hi = 0u; hi < mod->host_func_count; ++hi) {
            YkHostExportFuncDesc* hf = &mod->host_funcs[hi];
            if (!read_cstr_opt(&r, &hf->qualified_name, 0) || hf->qualified_name[0] == '\0' || !read_cstr_opt(&r, &hf->short_name, 0) || hf->short_name[0] == '\0' || !read_u8(&r, &hf->is_root_ns) || hf->is_root_ns > 1u ||
                !read_u8(&r, &hf->visibility) || hf->visibility > 2u || !read_u8(&r, &hf->has_hidden_context) || hf->has_hidden_context > 1u || !read_u8(&r, &hf->is_suspend) || hf->is_suspend > 1u || !read_u32(&r, &hf->param_count) ||
                hf->param_count > 65535u || (size_t)hf->param_count > (r.size - r.pos) / 5u) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad host export function header");
                ykvm_free_module(mod);
                return NULL;
            }
            if (hf->param_count > 0u) {
                const char** psigs = (const char**)calloc(hf->param_count, sizeof(const char*));
                if (psigs == NULL) {
                    snprintf(err_buf, err_cap, "out of memory");
                    ykvm_free_module(mod);
                    return NULL;
                }
                hf->param_type_sigs = psigs;
                for (uint32_t pi = 0u; pi < hf->param_count; ++pi) {
                    if (!read_cstr_opt(&r, &psigs[pi], 0) || psigs[pi][0] == '\0') {
                        snprintf(err_buf, err_cap, "invalid bytecode: bad host export function param signature");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                }
            }
            if (!read_cstr_opt(&r, &hf->ret_type_sig, 0) || hf->ret_type_sig[0] == '\0' || !read_cstr_opt(&r, &hf->export_symbol_key, 1) || !read_u64(&r, &hf->sig_hash)) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad host export function return or symbol key");
                ykvm_free_module(mod);
                return NULL;
            }
            if ((hf->visibility == 0u && hf->has_hidden_context == 0u && (hf->export_symbol_key == NULL || hf->export_symbol_key[0] == '\0')) || ((hf->visibility != 0u || hf->has_hidden_context != 0u) && hf->export_symbol_key != NULL)) {
                snprintf(err_buf, err_cap, "invalid bytecode: inconsistent host export function visibility/symbol key");
                ykvm_free_module(mod);
                return NULL;
            }
        }
    }

    if (!read_u32(&r, &mod->test_entry_count) || mod->test_entry_count > 1000000u || (size_t)mod->test_entry_count > (r.size - r.pos) / 9u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad test entry count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->test_entry_count > 0u) {
        mod->test_entries = (YkVmTestEntry*)calloc(mod->test_entry_count, sizeof(YkVmTestEntry));
        if (mod->test_entries == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t ti = 0u; ti < mod->test_entry_count; ++ti) {
            if (!read_str(&r, &mod->test_entries[ti].symbol, NULL) || mod->test_entries[ti].symbol[0] == '\0' || !read_u32(&r, &mod->test_entries[ti].func_idx) || mod->test_entries[ti].func_idx >= mod->func_count ||
                mod->funcs[mod->test_entries[ti].func_idx].param_count != 0u) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad test entry descriptor");
                ykvm_free_module(mod);
                return NULL;
            }
        }
    }

    /* 热替换稳定迁移身份、匿名捕获/体指纹与结构布局指纹尾段（.ykb 9.0 强制要求） */
    for (uint32_t ti = 0u; ti < mod->type_count; ++ti) {
        YkVmTypeEntry* te = &mod->types[ti];
        if (!read_u8(&r, &te->mig_kind) || te->mig_kind > (uint8_t)YK_YKB_TMIG_LOCAL_NOMINAL || !read_u8(&r, &te->mig_flags) || (te->mig_flags & 0xFCu) != 0u || !read_str(&r, &te->mig_primary_key, NULL) ||
            !read_str(&r, &te->mig_fallback_key, NULL) || !read_u64(&r, &te->mig_layout_hash) || !read_str(&r, &te->decl_module, NULL) || te->decl_module[0] == '\0' || !read_cstr_opt(&r, &te->desc.projection_sig, 1) ||
            !ykrt_validate_projection(&te->desc) || !read_u64(&r, &te->rep_hash) || !read_u64(&r, &te->inst_rep_key_hash) || !read_u64(&r, &te->inst_rep_hash) || !read_str(&r, &te->inst_rep_name, NULL) ||
            !read_u64(&r, &te->mig_self_body_hash) || !read_u64(&r, &te->mig_outer_body_hash)) {
            snprintf(err_buf, err_cap, "invalid bytecode: malformed type migration metadata");
            ykvm_free_module(mod);
            return NULL;
        }
        if ((te->inst_rep_hash == 0u) != (te->inst_rep_key_hash == 0u) || (te->inst_rep_hash != 0u && te->inst_rep_name[0] == '\0')) {
            snprintf(err_buf, err_cap, "invalid bytecode: malformed instance representation metadata");
            ykvm_free_module(mod);
            return NULL;
        }
        te->desc.decl_module = te->decl_module;
        if (te->rep_hash != 0u) {
            ++mod->type_rep_count;
        }
        if (te->inst_rep_hash != 0u) {
            ++mod->type_rep_count;
        }
    }
    if (mod->type_rep_count > 0u) {
        mod->type_reps = (YkTypeRepDesc*)calloc(mod->type_rep_count, sizeof(YkTypeRepDesc));
        if (mod->type_reps == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            ykvm_free_module(mod);
            return NULL;
        }
        uint32_t ri = 0u;
        for (uint32_t ti = 0u; ti < mod->type_count; ++ti) {
            const YkVmTypeEntry* rte = &mod->types[ti];
            if (rte->rep_hash != 0u) {
                mod->type_reps[ri].type_id = rte->desc.type_id;
                mod->type_reps[ri].rep_hash = rte->rep_hash;
                mod->type_reps[ri].name = (rte->mig_fallback_key != NULL && rte->mig_fallback_key[0] != '\0') ? rte->mig_fallback_key : rte->mig_primary_key;
                ++ri;
            }
            if (rte->inst_rep_hash != 0u) {
                mod->type_reps[ri].type_id = rte->inst_rep_key_hash;
                mod->type_reps[ri].rep_hash = rte->inst_rep_hash;
                mod->type_reps[ri].name = rte->inst_rep_name;
                ++ri;
            }
        }
    }
    for (uint32_t gi = 0u; gi < mod->global_count; ++gi) {
        YkVmGlobalDesc* gd = &mod->global_descs[gi];
        if (!read_u8(&r, &gd->mig_flags) || (gd->mig_flags & 0xE0u) != 0u || !read_str(&r, &gd->mig_primary_key, NULL) || gd->mig_primary_key[0] == '\0' || !read_str(&r, &gd->mig_fallback_key, NULL) ||
            !read_str(&r, &gd->mig_type_key, NULL) || gd->mig_type_key[0] == '\0' || !read_u64(&r, &gd->mig_layout_hash)) {
            snprintf(err_buf, err_cap, "invalid bytecode: malformed global migration metadata");
            ykvm_free_module(mod);
            return NULL;
        }
    }
    for (uint32_t si = 0u; si < mod->singleton_count; ++si) {
        YkVmSingleton* sg = &mod->singletons[si];
        if (!read_u32(&r, &sg->type_idx) || sg->type_idx >= mod->type_count || mod->types[sg->type_idx].desc.kind != YK_TYPE_CLASS || !read_str(&r, &sg->mig_primary_key, NULL) || sg->mig_primary_key[0] == '\0' ||
            !read_str(&r, &sg->mig_fallback_key, NULL)) {
            snprintf(err_buf, err_cap, "invalid bytecode: malformed singleton migration metadata");
            ykvm_free_module(mod);
            return NULL;
        }
    }
    /* 暂停槽复用物理类型表，须先完成值类型环检查和引用标记 */
    if (!validate_type_graph_acyclic(mod, err_buf, err_cap)) {
        ykvm_free_module(mod);
        return NULL;
    }
    for (uint32_t fi = 0u; fi < mod->func_count; ++fi) {
        YkVmFunction* fn = &mod->funcs[fi];
        uint8_t kind_byte = 0u;
        if (!read_u8(&r, &kind_byte) || !read_u8(&r, &fn->mig_flags) || (fn->mig_flags & ~YK_YKB_FFLAGS) != 0u || !read_str(&r, &fn->mig_primary_key, NULL) || !read_str(&r, &fn->mig_fallback_key, NULL) ||
            !read_u64(&r, &fn->mig_call_sig_hash) || !read_u64(&r, &fn->mig_vslot_sig_hash) || !read_u32(&r, &fn->mig_closure_env_type_idx) || !read_u64(&r, &fn->mig_closure_env_layout_hash) || !read_u32(&r, &fn->mig_owner_type_idx) ||
            !read_u64(&r, &fn->mig_self_body_hash) || !read_u64(&r, &fn->mig_outer_body_hash)) {
            snprintf(err_buf, err_cap, "invalid bytecode: malformed function migration metadata");
            ykvm_free_module(mod);
            return NULL;
        }
        fn->mig_closure_kind = kind_byte;
        if (fn->mig_closure_kind > (uint8_t)YK_YKB_FN_LOCAL) {
            snprintf(err_buf, err_cap, "invalid bytecode: malformed function migration metadata");
            ykvm_free_module(mod);
            return NULL;
        }
        if (fn->mig_closure_env_type_idx != UINT32_MAX &&
            (fn->mig_closure_env_type_idx >= mod->type_count || mod->types[fn->mig_closure_env_type_idx].desc.kind != YK_TYPE_CLASS || mod->types[fn->mig_closure_env_type_idx].desc.heap_size < sizeof(YkObjHeader))) {
            snprintf(err_buf, err_cap, "invalid bytecode: invalid closure env type index");
            ykvm_free_module(mod);
            return NULL;
        }
        if (fn->mig_owner_type_idx != UINT32_MAX && fn->mig_owner_type_idx >= mod->type_count) {
            snprintf(err_buf, err_cap, "invalid bytecode: invalid owner type index");
            ykvm_free_module(mod);
            return NULL;
        }
        if ((fn->mig_flags & YK_YKB_FFLAG_IS_SUSPEND) && !read_coro_function(&r, mod, fi)) {
            snprintf(err_buf, err_cap, "invalid bytecode: bad coroutine metadata in '%s'", fn->name);
            ykvm_free_module(mod);
            return NULL;
        }
    }
    const YkVmFunction* main_fn = mod->main_func_index >= 0 ? &mod->funcs[mod->main_func_index] : NULL;
    if (main_fn && !valid_main(mod, main_fn)) {
        snprintf(err_buf, err_cap, "invalid bytecode: invalid main entry");
        ykvm_free_module(mod);
        return NULL;
    }
    if (!read_coro_entries(&r, mod)) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad coroutine entry dependencies");
        ykvm_free_module(mod);
        return NULL;
    }
    mod->has_hotswap_meta = 1u;

    /* 宿主可调用条目按函数次序组成导出表的子序列，单遍核对契约和实际挂起能力 */
    uint32_t ei = 0u;
    for (uint32_t hi = 0u; hi < mod->host_func_count; ++hi) {
        const YkHostExportFuncDesc* hf = &mod->host_funcs[hi];
        if (!ykrt_main_contract_matches(hf, main_fn != NULL, main_fn && main_fn->coro, main_fn && mod->types[main_fn->ret_type_idx].desc.kind == YK_TYPE_I32)) {
            snprintf(err_buf, err_cap, "invalid bytecode: inconsistent main contract");
            ykvm_free_module(mod);
            return NULL;
        }
        if (hf->export_symbol_key == NULL) {
            continue;
        }
        while (ei < mod->export_func_count && strcmp(mod->export_funcs[ei].symbol_key, hf->export_symbol_key) != 0) {
            ++ei;
        }
        const YkVmFunction* target = ei < mod->export_func_count ? &mod->funcs[mod->export_funcs[ei].func_idx] : NULL;
        if (target == NULL || mod->export_funcs[ei].sig_hash != hf->sig_hash || target->param_count != hf->param_count || (target->coro != NULL) != hf->is_suspend) {
            snprintf(err_buf, err_cap, "invalid bytecode: inconsistent host export function contract for '%s'", hf->qualified_name);
            ykvm_free_module(mod);
            return NULL;
        }
        ++ei;
    }

    for (uint32_t ti = 0; ti < mod->type_count; ++ti) {
        YkVmTypeEntry* te = &mod->types[ti];
        if (te->has_base_vtable != 0u) {
            for (uint32_t bi = 0u; bi < YK_BASE_VTABLE_COUNT; ++bi) {
                uint32_t idx = te->base_vtable[bi].vm_func_idx;
                if (idx != UINT32_MAX && (idx >= mod->func_count || mod->funcs[idx].coro)) {
                    snprintf(err_buf, err_cap, "invalid bytecode: base vtable func index out of range or not synchronous");
                    ykvm_free_module(mod);
                    return NULL;
                }
                if (idx != UINT32_MAX)
                    te->base_vtable[bi].keeps_receiver_local = (mod->funcs[idx].mig_flags & YK_YKB_FFLAG_KEEPS_RECEIVER_LOCAL) != 0u;
            }
        }
        for (uint32_t ii = 0u; ii < te->itable_count; ++ii) {
            for (uint32_t mi = 0u; mi < te->itable[ii].method_count; ++mi) {
                YkVMethodEntry* method = &te->itable_methods[ii][mi];
                if (method->vm_func_idx >= mod->func_count) {
                    snprintf(err_buf, err_cap, "invalid bytecode: itable func index out of range");
                    ykvm_free_module(mod);
                    return NULL;
                }
                method->keeps_receiver_local = (mod->funcs[method->vm_func_idx].mig_flags & YK_YKB_FFLAG_KEEPS_RECEIVER_LOCAL) != 0u;
            }
        }
    }

    for (uint32_t i = 0; i < mod->singleton_count; ++i) {
        if (mod->funcs[mod->singletons[i].init_func_idx].coro) {
            snprintf(err_buf, err_cap, "invalid bytecode: singleton initializer must be synchronous");
            ykvm_free_module(mod);
            return NULL;
        }
    }
    for (uint32_t i = 0; i < mod->test_entry_count; ++i) {
        if (mod->funcs[mod->test_entries[i].func_idx].coro) {
            snprintf(err_buf, err_cap, "invalid bytecode: test entry must be synchronous");
            ykvm_free_module(mod);
            return NULL;
        }
    }

    /* 与 AOT c11_emitter 保持同构：纯值元素的 YK_TYPE_RAW_ARRAY 置 elem_desc = NULL，避免无谓 GC 元素扫描并兼容跨模 raw_array_copy */
    for (uint32_t ti = 0u; ti < mod->type_count; ++ti) {
        YkVmTypeEntry* te = &mod->types[ti];
        if (te->desc.kind == YK_TYPE_RAW_ARRAY && te->desc.elem_desc != NULL && !mod->types[te->elem_type_idx].has_gc_refs) {
            te->desc.elem_desc = NULL;
        }
    }

    if (r.pos != r.size) {
        snprintf(err_buf, err_cap, "invalid bytecode: trailing bytes at end of module");
        ykvm_free_module(mod);
        return NULL;
    }
    for (uint32_t i = 0; i < mod->func_count; ++i) {
        const YkVmFunction* fn = &mod->funcs[i];
        if (!validate_function(fn, mod, err_buf, err_cap)) {
            ykvm_free_module(mod);
            return NULL;
        }
        if (fn->is_native && fn->coro)
            mod->natives[fn->native_index].suspend_result_gc = coro_value(&mod->types[fn->ret_type_idx]).gc_type;
    }

    return mod;
}

void ykvm_free_module(YkVmModule* mod) {
    if (mod == NULL) {
        return;
    }
    free(mod->name);
    for (uint32_t i = 0; i < mod->coro_entry_count; ++i)
        free((void*)mod->coro_entries[i].reads);
    free(mod->coro_entries);
    if (mod->files != NULL) {
        for (uint32_t i = 0; i < mod->file_count; ++i) {
            free(mod->files[i]);
        }
        free(mod->files);
    }
    if (mod->types != NULL) {
        for (uint32_t i = 0; i < mod->type_count; ++i) {
            free(mod->types[i].owned_name);
            free(mod->types[i].fields);
            free((void*)mod->types[i].desc.context_offsets);
            free(mod->types[i].ref_offsets);
            free(mod->types[i].interface_ids);
            if (mod->types[i].itable_methods != NULL) {
                for (uint32_t ii = 0u; ii < mod->types[i].itable_count; ++ii) {
                    free(mod->types[i].itable_methods[ii]);
                }
                free(mod->types[i].itable_methods);
            }
            free(mod->types[i].itable);
            free(mod->types[i].sub_fields);
            free(mod->types[i].sub_field_type_indices);
            if (mod->types[i].enum_variant_storage != NULL) {
                for (uint32_t vi = 0; vi < mod->types[i].desc.enum_variant_count; ++vi) {
                    free(mod->types[i].enum_variant_storage[vi].ref_offsets);
                    free(mod->types[i].enum_variant_storage[vi].sub_fields);
                    free(mod->types[i].enum_variant_storage[vi].sub_field_type_indices);
                }
                free(mod->types[i].enum_variant_storage);
            }
            free(mod->types[i].enum_variants);
            free(mod->types[i].mig_primary_key);
            free(mod->types[i].mig_fallback_key);
            free(mod->types[i].decl_module);
            free((void*)mod->types[i].desc.projection_sig);
            free(mod->types[i].inst_rep_name);
        }
        free(mod->types);
        free(mod->type_reps);
    }
    if (mod->singletons != NULL) {
        for (uint32_t i = 0; i < mod->singleton_count; ++i) {
            free(mod->singletons[i].name);
            free(mod->singletons[i].mig_primary_key);
            free(mod->singletons[i].mig_fallback_key);
        }
        free(mod->singletons);
    }
    if (mod->consts != NULL) {
        for (uint32_t i = 0; i < mod->const_count; ++i) {
            free(mod->consts[i].str_val);
        }
        free(mod->consts);
    }
    if (mod->natives != NULL) {
        for (uint32_t i = 0; i < mod->native_count; ++i) {
            free((void*)mod->natives[i].name);
            if (mod->natives[i].param_type_sigs != NULL) {
                for (uint32_t pi = 0u; pi < mod->natives[i].param_count; ++pi) {
                    free((void*)mod->natives[i].param_type_sigs[pi]);
                }
                free((void*)mod->natives[i].param_type_sigs);
            }
            free((void*)mod->natives[i].ret_type_sig);
        }
        free(mod->natives);
    }
    if (mod->externals != NULL) {
        for (uint32_t i = 0; i < mod->external_count; ++i) {
            free(mod->externals[i].dll_name);
            free(mod->externals[i].symbol_name);
        }
        free(mod->externals);
    }
    free(mod->global_type_indices);
    free(mod->global_explicit_aligns);
    if (mod->global_descs != NULL) {
        for (uint32_t i = 0u; i < mod->global_count; ++i) {
            free(mod->global_descs[i].name);
            free(mod->global_descs[i].native_name);
            free(mod->global_descs[i].type_sig);
            free(mod->global_descs[i].mig_primary_key);
            free(mod->global_descs[i].mig_fallback_key);
            free(mod->global_descs[i].mig_type_key);
        }
        free(mod->global_descs);
    }
    free(mod->global_agg_offsets);
    if (mod->funcs != NULL) {
        for (uint32_t i = 0; i < mod->func_count; ++i) {
            free_coro(mod->funcs[i].coro);
            free(mod->funcs[i].name);
            free(mod->funcs[i].closure_type_sig);
            free(mod->funcs[i].external_param_modes);
            free(mod->funcs[i].local_type_indices);
            free(mod->funcs[i].reg_agg_offsets);
            free(mod->funcs[i].insns);
            free(mod->funcs[i].lines);
            free(mod->funcs[i].mig_primary_key);
            free(mod->funcs[i].mig_fallback_key);
        }
        free(mod->funcs);
    }
    if (mod->call_sigs != NULL) {
        for (uint32_t i = 0; i < mod->call_sig_count; ++i) {
            free(mod->call_sigs[i].param_type_indices);
        }
        free(mod->call_sigs);
    }
    if (mod->dep_names != NULL) {
        for (uint32_t i = 0u; i < mod->dep_count; ++i) {
            free(mod->dep_names[i]);
        }
        free(mod->dep_names);
    }
    if (mod->export_funcs != NULL) {
        for (uint32_t i = 0u; i < mod->export_func_count; ++i) {
            free(mod->export_funcs[i].symbol_key);
        }
        free(mod->export_funcs);
    }
    if (mod->import_funcs != NULL) {
        for (uint32_t i = 0u; i < mod->import_func_count; ++i) {
            free(mod->import_funcs[i].module_name);
            free(mod->import_funcs[i].symbol_key);
        }
        free(mod->import_funcs);
    }
    {
        uint32_t counts[4] = {mod->export_type_contract_count, mod->import_type_contract_count, mod->export_body_contract_count, mod->import_body_contract_count};
        YkVmContractEntry* tables[4] = {mod->export_type_contracts, mod->import_type_contracts, mod->export_body_contracts, mod->import_body_contracts};
        for (int ti = 0; ti < 4; ++ti) {
            if (tables[ti] != NULL) {
                for (uint32_t ci = 0u; ci < counts[ti]; ++ci) {
                    free(tables[ti][ci].module_name);
                    free(tables[ti][ci].key);
                }
                free(tables[ti]);
            }
        }
    }
    if (mod->host_types != NULL) {
        for (uint32_t ti = 0u; ti < mod->host_type_count; ++ti) {
            YkTypeContractDesc* ht = &mod->host_types[ti];
            free((void*)ht->qualified_name);
            free_field_contract_array(ht->fields, ht->field_count);
            if (ht->variants != NULL) {
                for (uint32_t vi = 0u; vi < ht->variant_count; ++vi) {
                    free((void*)ht->variants[vi].name);
                    free_field_contract_array(ht->variants[vi].payload_fields, ht->variants[vi].payload_field_count);
                }
                free((void*)ht->variants);
            }
            if (ht->ctors != NULL) {
                for (uint32_t ci = 0u; ci < ht->ctor_count; ++ci) {
                    if (ht->ctors[ci].param_type_sigs != NULL) {
                        for (uint32_t pi = 0u; pi < ht->ctors[ci].param_count; ++pi) {
                            free((void*)ht->ctors[ci].param_type_sigs[pi]);
                        }
                        free((void*)ht->ctors[ci].param_type_sigs);
                    }
                    free((void*)ht->ctors[ci].export_symbol_key);
                }
                free((void*)ht->ctors);
            }
            if (ht->props != NULL) {
                for (uint32_t pi = 0u; pi < ht->prop_count; ++pi) {
                    free((void*)ht->props[pi].name);
                    free((void*)ht->props[pi].type_sig);
                    free((void*)ht->props[pi].getter_symbol_key);
                    free((void*)ht->props[pi].setter_symbol_key);
                }
                free((void*)ht->props);
            }
            if (ht->methods != NULL) {
                for (uint32_t mi = 0u; mi < ht->method_count; ++mi) {
                    free((void*)ht->methods[mi].name);
                    if (ht->methods[mi].param_type_sigs != NULL) {
                        for (uint32_t pi = 0u; pi < ht->methods[mi].param_count; ++pi) {
                            free((void*)ht->methods[mi].param_type_sigs[pi]);
                        }
                        free((void*)ht->methods[mi].param_type_sigs);
                    }
                    free((void*)ht->methods[mi].ret_type_sig);
                    free((void*)ht->methods[mi].export_symbol_key);
                }
                free((void*)ht->methods);
            }
        }
        free(mod->host_types);
    }
    if (mod->value_array_descs != NULL) {
        for (uint32_t vi = 0u; vi < mod->value_array_desc_count; ++vi) {
            free((void*)mod->value_array_descs[vi].elem_type_sig);
        }
        free(mod->value_array_descs);
    }
    if (mod->callback_sig_params != NULL) {
        for (uint32_t ci = 0u; ci < mod->callback_sig_count; ++ci) {
            free(mod->callback_sig_params[ci]);
        }
        free(mod->callback_sig_params);
    }
    free(mod->callback_sigs);
    if (mod->host_funcs != NULL) {
        for (uint32_t hi = 0u; hi < mod->host_func_count; ++hi) {
            YkHostExportFuncDesc* hf = &mod->host_funcs[hi];
            free((void*)hf->qualified_name);
            free((void*)hf->short_name);
            if (hf->param_type_sigs != NULL) {
                for (uint32_t pi = 0u; pi < hf->param_count; ++pi) {
                    free((void*)hf->param_type_sigs[pi]);
                }
                free((void*)hf->param_type_sigs);
            }
            free((void*)hf->ret_type_sig);
            free((void*)hf->export_symbol_key);
        }
        free(mod->host_funcs);
    }
    if (mod->test_entries != NULL) {
        for (uint32_t ti = 0u; ti < mod->test_entry_count; ++ti) {
            free(mod->test_entries[ti].symbol);
        }
        free(mod->test_entries);
    }
    free(mod);
}
