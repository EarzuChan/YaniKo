#include "vm/ykb_internal.h"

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

static char* read_string(YkByteReader* r, uint32_t len) {
    if (len > r->size - r->pos || len > (16u * 1024u * 1024u)) {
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

static size_t align_up_sz(size_t v, size_t a) {
    if (a <= 1u) {
        return v;
    }
    return (v + a - 1u) & ~(a - 1u);
}

static int is_agg_type_kind(YkTypeKind kind) {
    return kind == YK_TYPE_STRUCT || kind == YK_TYPE_ARRAY || kind == YK_TYPE_RANGE || kind == YK_TYPE_ENUM || kind == YK_TYPE_NULLABLE_VALUE;
}

static int validate_function(const YkVmFunction* fn, const YkVmModule* mod, char* err, size_t err_cap) {
    if (fn->is_native) {
        if (fn->native_index >= mod->native_count || fn->insn_count != 0u) {
            snprintf(err, err_cap, "invalid bytecode: bad native descriptor in '%s'", fn->name);
            return 0;
        }
        return 1;
    }
    if (fn->is_external) {
        if (fn->external_index >= mod->external_count || fn->insn_count != 0u || fn->param_count > 24u || fn->ret_type_idx >= mod->type_count) {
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
    for (uint16_t r = 0; r < fn->reg_count; ++r) {
        if (fn->local_type_indices[r] >= mod->type_count) {
            snprintf(err, err_cap, "invalid bytecode: local type index out of range in '%s'", fn->name);
            return 0;
        }
    }

    for (uint32_t pc = 0; pc < fn->insn_count; ++pc) {
        uint64_t insn = fn->insns[pc];
        uint8_t op = yk_insn_op(insn);
        uint16_t a = yk_insn_a(insn);
        uint16_t b = yk_insn_b(insn);
        uint16_t c = yk_insn_c(insn);
        uint32_t u32 = yk_insn_u32(insn);

        switch (op) {
        case YK_OP_NOP:
        case YK_OP_RET_VOID:
        case YK_OP_PANIC_NULL_ASSERT:
            break;
        case YK_OP_CONST_IMM32:
        case YK_OP_RET:
        case YK_OP_BOUNDS_CHECK:
        case YK_OP_PANIC_STR:
        case YK_OP_NULLABLE_SET_NULL:
        case YK_OP_ENUM_SET_TAG:
            if (a >= fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: register out of range");
                return 0;
            }
            break;
        case YK_OP_PANIC_CAST_NULL:
        case YK_OP_PANIC_LATEINIT:
            if (u32 >= mod->const_count) {
                snprintf(err, err_cap, "invalid bytecode: panic string const index out of range");
                return 0;
            }
            break;
        case YK_OP_CONST_POOL:
            if (a >= fn->reg_count || u32 >= mod->const_count) {
                snprintf(err, err_cap, "invalid bytecode: constant pool index or register out of range");
                return 0;
            }
            break;
        case YK_OP_ZERO_AGG:
            if (a >= fn->reg_count || u32 >= mod->type_count) {
                snprintf(err, err_cap, "invalid bytecode: zero_agg register or type out of range");
                return 0;
            }
            break;
        case YK_OP_CLASS_ALLOC:
            if (a >= fn->reg_count || u32 >= mod->type_count) {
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
        case YK_OP_LOAD_GLOBAL:
        case YK_OP_STORE_GLOBAL:
            if (a >= fn->reg_count || u32 >= mod->global_count) {
                snprintf(err, err_cap, "invalid bytecode: global index or register out of range");
                return 0;
            }
            break;
        case YK_OP_MOV:
        case YK_OP_MOV_PTR:
        case YK_OP_NEG:
        case YK_OP_NOT:
        case YK_OP_INV:
        case YK_OP_NUM_CAST:
        case YK_OP_CHAR_FROM_INT:
        case YK_OP_CHAR_CODE:
        case YK_OP_STR_LEN:
        case YK_OP_STR_HASH:
        case YK_OP_STR_TRIM_INDENT:
        case YK_OP_RAW_ARRAY_LEN:
        case YK_OP_FMT_SCALAR:
        case YK_OP_HASH_SCALAR:
        case YK_OP_RANGE_FIELD:
        case YK_OP_DEFAULT_TO_STR:
        case YK_OP_OBJ_ID_HASH:
        case YK_OP_ANY_TO_STR:
        case YK_OP_ANY_HASH:
        case YK_OP_NULLABLE_GET_HAS:
        case YK_OP_NULLABLE_GET_VAL:
        case YK_OP_NULLABLE_SET_VAL:
        case YK_OP_ENUM_GET_TAG:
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
        case YK_OP_ARRAY_GET:
        case YK_OP_ARRAY_SET:
        case YK_OP_RAW_ARRAY_GET:
        case YK_OP_RAW_ARRAY_SET:
        case YK_OP_RANGE_MAKE:
        case YK_OP_RANGE_STEP:
        case YK_OP_RANGE_CONTAINS:
            if (a >= fn->reg_count || b >= fn->reg_count || c >= fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: 3-reg instruction register out of range");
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
            if (a >= fn->reg_count || b >= fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: field_get register out of range");
                return 0;
            }
            uint32_t sty = fn->local_type_indices[b];
            if (sty >= mod->type_count || c >= mod->types[sty].field_count) {
                snprintf(err, err_cap, "invalid bytecode: field index out of range");
                return 0;
            }
            break;
        }
        case YK_OP_FIELD_SET:
        case YK_OP_CLASS_FIELD_SET: {
            if (a >= fn->reg_count || b >= fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: field_set register out of range");
                return 0;
            }
            uint32_t sty = fn->local_type_indices[a];
            if (sty >= mod->type_count || c >= mod->types[sty].field_count) {
                snprintf(err, err_cap, "invalid bytecode: field index out of range");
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
            uint16_t callee_params = mod->funcs[c].param_count;
            if (a >= fn->reg_count || (uint32_t)b + (uint32_t)callee_params > fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: call register window out of range");
                return 0;
            }
            break;
        }
        case YK_OP_CLOSURE_NEW: {
            if (a >= fn->reg_count || (yk_insn_subop(insn) != 0u && b >= fn->reg_count) || c >= mod->func_count) {
                snprintf(err, err_cap, "invalid bytecode: closure_new operand out of range");
                return 0;
            }
            break;
        }
        case YK_OP_RAW_ARRAY_NEW: {
            if (a >= fn->reg_count || b >= fn->reg_count || c >= mod->type_count) {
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
        case YK_OP_HEAP_OFF_GET:
        case YK_OP_HEAP_OFF_SET: {
            if (a >= fn->reg_count || b >= fn->reg_count || c >= fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: heap_off operand out of range");
                return 0;
            }
            break;
        }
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
    return 1;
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
            const YkVmTypeEntry* te = &mod->types[top->tidx];
            uint32_t next_child = UINT32_MAX;

            if (top->stage == 0u) {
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
            if (state[next_child] == 0u) {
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

YkVmModule* ykvm_load_module(const uint8_t* data, size_t size, char* err_buf, size_t err_cap) {
    if (data == NULL || size < 32) {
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
    if (major != YK_YKB_FORMAT_MAJOR || (minor != 15u && minor != YK_YKB_FORMAT_MINOR)) {
        snprintf(err_buf, err_cap, "unsupported bytecode version %u.%u", (unsigned)major, (unsigned)minor);
        return NULL;
    }

    uint32_t mod_name_len = 0;
    if (!read_u32(&r, &mod_name_len)) {
        snprintf(err_buf, err_cap, "invalid bytecode: truncated module name");
        return NULL;
    }
    char* mod_name = read_string(&r, mod_name_len);
    if (mod_name == NULL) {
        snprintf(err_buf, err_cap, "invalid bytecode: truncated module name");
        return NULL;
    }

    YkVmModule* mod = (YkVmModule*)calloc(1, sizeof(YkVmModule));
    if (mod == NULL) {
        free(mod_name);
        snprintf(err_buf, err_cap, "out of memory");
        return NULL;
    }
    mod->name = mod_name;

    if (!read_u32(&r, &mod->file_count) || mod->file_count == 0 || mod->file_count > 100000u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad source file table");
        ykvm_free_module(mod);
        return NULL;
    }
    mod->files = (char**)calloc(mod->file_count, sizeof(char*));
    if (mod->files == NULL) {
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
            snprintf(err_buf, err_cap, "invalid bytecode: truncated file name");
            ykvm_free_module(mod);
            return NULL;
        }
    }

    if (!read_u32(&r, &mod->type_count) || mod->type_count == 0 || mod->type_count > 1000000u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad type table");
        ykvm_free_module(mod);
        return NULL;
    }
    mod->types = (YkVmTypeEntry*)calloc(mod->type_count, sizeof(YkVmTypeEntry));
    if (mod->types == NULL) {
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
        te->desc.name = te->owned_name;
        te->desc.kind = (YkTypeKind)kind;
        te->desc.ref_offset_count = ro_count;
        te->desc.interface_count = iface_count;
        if (has_base_vt > (minor >= 16u ? 3u : 1u) || ((has_base_vt & 2u) && !read_u64(&r, &te->desc.equality_key))) {
            snprintf(err_buf, err_cap, "invalid bytecode: malformed equality descriptor");
            ykvm_free_module(mod);
            return NULL;
        }
        has_base_vt &= 1u;
        te->has_base_vtable = has_base_vt;
        te->itable_count = itable_count;
        te->desc.itable_count = itable_count;
        te->desc.sub_field_count = sub_count;
        te->desc.array_len = te->array_len;
        te->desc.enum_variant_count = ev_count;

        if (te->field_count > 0) {
            if (te->field_count > 100000u) {
                ykvm_free_module(mod);
                return NULL;
            }
            te->fields = (YkVmStructField*)calloc(te->field_count, sizeof(YkVmStructField));
            if (te->fields == NULL) {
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
            if (ro_count > 2000000u) {
                ykvm_free_module(mod);
                return NULL;
            }
            te->ref_offsets = (uint32_t*)calloc(ro_count, sizeof(uint32_t));
            if (te->ref_offsets == NULL) {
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
            if (iface_count > 100000u) {
                ykvm_free_module(mod);
                return NULL;
            }
            te->interface_ids = (uint64_t*)calloc(iface_count, sizeof(uint64_t));
            if (te->interface_ids == NULL) {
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
            if (itable_count > 100000u) {
                ykvm_free_module(mod);
                return NULL;
            }
            te->itable = (YkITableEntry*)calloc(itable_count, sizeof(YkITableEntry));
            te->itable_methods = (YkVMethodEntry**)calloc(itable_count, sizeof(YkVMethodEntry*));
            if (te->itable == NULL || te->itable_methods == NULL) {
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
                if (mcount > 100000u) {
                    ykvm_free_module(mod);
                    return NULL;
                }
                te->itable[ii].iface_id = iid;
                te->itable[ii].method_count = mcount;
                if (mcount > 0u) {
                    te->itable_methods[ii] = (YkVMethodEntry*)calloc(mcount, sizeof(YkVMethodEntry));
                    if (te->itable_methods[ii] == NULL) {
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
            if (sub_count > 100000u) {
                ykvm_free_module(mod);
                return NULL;
            }
            te->sub_fields = (YkGcSubField*)calloc(sub_count, sizeof(YkGcSubField));
            te->sub_field_type_indices = (uint32_t*)calloc(sub_count, sizeof(uint32_t));
            if (te->sub_fields == NULL || te->sub_field_type_indices == NULL) {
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
            if (ev_count > 100000u) {
                ykvm_free_module(mod);
                return NULL;
            }
            te->enum_variants = (YkEnumVariantGcDesc*)calloc(ev_count, sizeof(YkEnumVariantGcDesc));
            te->enum_variant_storage = (YkVmEnumVariantStorage*)calloc(ev_count, sizeof(YkVmEnumVariantStorage));
            if (te->enum_variants == NULL || te->enum_variant_storage == NULL) {
                ykvm_free_module(mod);
                return NULL;
            }
            for (uint32_t vi = 0; vi < ev_count; ++vi) {
                uint32_t vro = 0;
                uint32_t vsf = 0;
                if (!read_u32(&r, &vro) || !read_u32(&r, &vsf) || vro > 100000u || vsf > 100000u) {
                    snprintf(err_buf, err_cap, "invalid bytecode: bad enum variant gc metadata");
                    ykvm_free_module(mod);
                    return NULL;
                }
                te->enum_variants[vi].ref_offset_count = vro;
                te->enum_variants[vi].sub_field_count = vsf;
                if (vro > 0) {
                    te->enum_variant_storage[vi].ref_offsets = (uint32_t*)calloc(vro, sizeof(uint32_t));
                    if (te->enum_variant_storage[vi].ref_offsets == NULL) {
                        ykvm_free_module(mod);
                        return NULL;
                    }
                    for (uint32_t ri = 0; ri < vro; ++ri) {
                        if (!read_u32(&r, &te->enum_variant_storage[vi].ref_offsets[ri])) {
                            ykvm_free_module(mod);
                            return NULL;
                        }
                    }
                    te->enum_variants[vi].ref_offsets = te->enum_variant_storage[vi].ref_offsets;
                }
                if (vsf > 0) {
                    te->enum_variant_storage[vi].sub_fields = (YkGcSubField*)calloc(vsf, sizeof(YkGcSubField));
                    te->enum_variant_storage[vi].sub_field_type_indices = (uint32_t*)calloc(vsf, sizeof(uint32_t));
                    if (te->enum_variant_storage[vi].sub_fields == NULL || te->enum_variant_storage[vi].sub_field_type_indices == NULL) {
                        ykvm_free_module(mod);
                        return NULL;
                    }
                    for (uint32_t si = 0; si < vsf; ++si) {
                        if (!read_u32(&r, &te->enum_variant_storage[vi].sub_fields[si].offset) || !read_u32(&r, &te->enum_variant_storage[vi].sub_fields[si].count) || !read_u32(&r, &te->enum_variant_storage[vi].sub_fields[si].stride) ||
                            !read_u32(&r, &te->enum_variant_storage[vi].sub_field_type_indices[si])) {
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
        for (uint32_t fi = 0; fi < te->field_count; ++fi) {
            if (te->fields[fi].type_idx >= mod->type_count) {
                snprintf(err_buf, err_cap, "invalid bytecode: struct field type_idx out of range");
                ykvm_free_module(mod);
                return NULL;
            }
        }
        for (uint32_t si = 0; si < te->desc.sub_field_count; ++si) {
            uint32_t stidx = te->sub_field_type_indices[si];
            if (stidx >= mod->type_count) {
                snprintf(err_buf, err_cap, "invalid bytecode: sub_field type index out of range");
                ykvm_free_module(mod);
                return NULL;
            }
            te->sub_fields[si].desc = &mod->types[stidx].desc;
        }
        for (uint32_t vi = 0; vi < te->desc.enum_variant_count; ++vi) {
            for (uint32_t si = 0; si < te->enum_variants[vi].sub_field_count; ++si) {
                uint32_t stidx = te->enum_variant_storage[vi].sub_field_type_indices[si];
                if (stidx >= mod->type_count) {
                    snprintf(err_buf, err_cap, "invalid bytecode: enum variant sub_field type index out of range");
                    ykvm_free_module(mod);
                    return NULL;
                }
                te->enum_variant_storage[vi].sub_fields[si].desc = &mod->types[stidx].desc;
            }
        }
    }

    if (!read_u32(&r, &mod->const_count) || mod->const_count > 10000000u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad constant pool count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->const_count > 0) {
        mod->consts = (YkVmConstEntry*)calloc(mod->const_count, sizeof(YkVmConstEntry));
        if (mod->consts == NULL) {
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
                    ykvm_free_module(mod);
                    return NULL;
                }
            } else if (mod->consts[ci].kind == 1) {
                uint32_t slen = 0;
                if (!read_u32(&r, &slen)) {
                    ykvm_free_module(mod);
                    return NULL;
                }
                mod->consts[ci].str_len = slen;
                mod->consts[ci].str_val = read_string(&r, slen);
                if (mod->consts[ci].str_val == NULL) {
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

    if (!read_u32(&r, &mod->native_count) || mod->native_count > 100000u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad native count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->native_count > 0) {
        mod->native_names = (char**)calloc(mod->native_count, sizeof(char*));
        if (mod->native_names == NULL) {
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t ni = 0; ni < mod->native_count; ++ni) {
            uint32_t nlen = 0;
            if (!read_u32(&r, &nlen)) {
                snprintf(err_buf, err_cap, "invalid bytecode: truncated native name");
                ykvm_free_module(mod);
                return NULL;
            }
            mod->native_names[ni] = read_string(&r, nlen);
            if (mod->native_names[ni] == NULL) {
                snprintf(err_buf, err_cap, "invalid bytecode: truncated native name");
                ykvm_free_module(mod);
                return NULL;
            }
        }
    }

    if (!read_u32(&r, &mod->external_count) || mod->external_count > 100000u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad external count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->external_count > 0) {
        mod->externals = (YkVmExternalImport*)calloc(mod->external_count, sizeof(YkVmExternalImport));
        if (mod->externals == NULL) {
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
        if (mod->global_count > 1000000u) {
            ykvm_free_module(mod);
            return NULL;
        }
        mod->global_type_indices = (uint32_t*)calloc(mod->global_count, sizeof(uint32_t));
        mod->global_explicit_aligns = (uint32_t*)calloc(mod->global_count, sizeof(uint32_t));
        mod->global_agg_offsets = (size_t*)calloc(mod->global_count, sizeof(size_t));
        if (mod->global_type_indices == NULL || mod->global_explicit_aligns == NULL || mod->global_agg_offsets == NULL) {
            ykvm_free_module(mod);
            return NULL;
        }
        size_t agg_off = 0;
        size_t max_align = 16u;
        for (uint32_t gi = 0; gi < mod->global_count; ++gi) {
            uint32_t tidx = 0;
            uint32_t exp_align = 0;
            if (!read_u32(&r, &tidx) || tidx >= mod->type_count || !read_u32(&r, &exp_align)) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad global metadata");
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

    if (!read_u32(&r, &mod->singleton_count) || mod->singleton_count > 1000000u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad singleton count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->singleton_count > 0) {
        mod->singletons = (YkVmSingleton*)calloc(mod->singleton_count, sizeof(YkVmSingleton));
        if (mod->singletons == NULL) {
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t si = 0; si < mod->singleton_count; ++si) {
            uint32_t slen = 0;
            if (!read_u32(&r, &slen)) {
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
        if (mod->func_count > 1000000u) {
            ykvm_free_module(mod);
            return NULL;
        }
        mod->funcs = (YkVmFunction*)calloc(mod->func_count, sizeof(YkVmFunction));
        if (mod->funcs == NULL) {
            ykvm_free_module(mod);
            return NULL;
        }

        for (uint32_t i = 0; i < mod->func_count; ++i) {
            YkVmFunction* fn = &mod->funcs[i];
            uint32_t name_len = 0;
            if (!read_u32(&r, &name_len)) {
                snprintf(err_buf, err_cap, "invalid bytecode: truncated function header");
                ykvm_free_module(mod);
                return NULL;
            }
            fn->name = read_string(&r, name_len);
            if (fn->name == NULL || !read_u32(&r, &fn->file_index) || !read_u32(&r, &fn->ret_type_idx) || !read_u8(&r, &fn->first_param_mut_ref) || !read_u8(&r, &fn->is_native) || !read_u32(&r, &fn->native_index) ||
                !read_u8(&r, &fn->is_external) || !read_u32(&r, &fn->external_index) || !read_u16(&r, &fn->param_count) || !read_u16(&r, &fn->reg_count) || !read_u32(&r, &fn->insn_count) || !read_u32(&r, &fn->line_count)) {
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
                fn->local_type_indices = (uint32_t*)calloc(fn->reg_count, sizeof(uint32_t));
                fn->reg_agg_offsets = (size_t*)calloc(fn->reg_count, sizeof(size_t));
                if (fn->local_type_indices == NULL || fn->reg_agg_offsets == NULL) {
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
                    ykvm_free_module(mod);
                    return NULL;
                }
                for (uint32_t pc = 0; pc < fn->insn_count; ++pc) {
                    if (!read_u64(&r, &fn->insns[pc])) {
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
                    ykvm_free_module(mod);
                    return NULL;
                }
                for (uint32_t li = 0; li < fn->line_count; ++li) {
                    if (!read_u32(&r, &fn->lines[li].pc) || !read_u32(&r, &fn->lines[li].line)) {
                        ykvm_free_module(mod);
                        return NULL;
                    }
                }
            }
        }
    }

    if (!read_u32(&r, &mod->call_sig_count) || mod->call_sig_count > 1000000u) {
        snprintf(err_buf, err_cap, "invalid bytecode: bad call signature count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->call_sig_count > 0) {
        mod->call_sigs = (YkVmCallSig*)calloc(mod->call_sig_count, sizeof(YkVmCallSig));
        if (mod->call_sigs == NULL) {
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t ci = 0; ci < mod->call_sig_count; ++ci) {
            YkVmCallSig* sig = &mod->call_sigs[ci];
            if (!read_u32(&r, &sig->ret_type_idx) || sig->ret_type_idx >= mod->type_count || !read_u16(&r, &sig->param_count) || sig->param_count > 255u) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad call signature entry");
                ykvm_free_module(mod);
                return NULL;
            }
            if (sig->param_count > 0) {
                sig->param_type_indices = (uint32_t*)malloc(sizeof(uint32_t) * sig->param_count);
                if (sig->param_type_indices == NULL) {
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
    if (!read_u32(&r, &mod->dep_count)) {
        snprintf(err_buf, err_cap, "invalid bytecode: missing dependency count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->dep_count > 0u) {
        mod->dep_names = (char**)calloc(mod->dep_count, sizeof(char*));
        if (mod->dep_names == NULL) {
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t i = 0u; i < mod->dep_count; ++i) {
            if (!read_str(&r, &mod->dep_names[i], NULL)) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad dependency module name");
                ykvm_free_module(mod);
                return NULL;
            }
        }
    }

    if (!read_u32(&r, &mod->export_func_count)) {
        snprintf(err_buf, err_cap, "invalid bytecode: missing export function count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->export_func_count > 0u) {
        mod->export_funcs = (YkVmExportFunc*)calloc(mod->export_func_count, sizeof(YkVmExportFunc));
        if (mod->export_funcs == NULL) {
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t i = 0u; i < mod->export_func_count; ++i) {
            if (!read_str(&r, &mod->export_funcs[i].symbol_key, NULL) || !read_u64(&r, &mod->export_funcs[i].sig_hash) || !read_u32(&r, &mod->export_funcs[i].func_idx) || mod->export_funcs[i].func_idx >= mod->func_count) {
                snprintf(err_buf, err_cap, "invalid bytecode: bad export function entry");
                ykvm_free_module(mod);
                return NULL;
            }
        }
    }

    if (!read_u32(&r, &mod->import_func_count)) {
        snprintf(err_buf, err_cap, "invalid bytecode: missing import function count");
        ykvm_free_module(mod);
        return NULL;
    }
    if (mod->import_func_count > 0u) {
        mod->import_funcs = (YkVmImportFunc*)calloc(mod->import_func_count, sizeof(YkVmImportFunc));
        if (mod->import_funcs == NULL) {
            ykvm_free_module(mod);
            return NULL;
        }
        for (uint32_t i = 0u; i < mod->import_func_count; ++i) {
            if (!read_str(&r, &mod->import_funcs[i].module_name, NULL) || !read_str(&r, &mod->import_funcs[i].symbol_key, NULL) || !read_u64(&r, &mod->import_funcs[i].sig_hash) || !read_u32(&r, &mod->import_funcs[i].call_sig_idx) ||
                !read_u8(&r, &mod->import_funcs[i].first_param_mut_ref) || !read_u32(&r, &mod->import_funcs[i].mut_ptr_mask) || mod->import_funcs[i].call_sig_idx >= mod->call_sig_count) {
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
            if (!read_u32(&r, counts[ti])) {
                snprintf(err_buf, err_cap, "invalid bytecode: missing contract table count");
                ykvm_free_module(mod);
                return NULL;
            }
            if (*counts[ti] > 0u) {
                *tables[ti] = (YkVmContractEntry*)calloc(*counts[ti], sizeof(YkVmContractEntry));
                if (*tables[ti] == NULL) {
                    ykvm_free_module(mod);
                    return NULL;
                }
                for (uint32_t ci = 0u; ci < *counts[ti]; ++ci) {
                    if (!read_str(&r, &(*tables[ti])[ci].module_name, NULL) || !read_str(&r, &(*tables[ti])[ci].key, NULL) || !read_u64(&r, &(*tables[ti])[ci].hash)) {
                        snprintf(err_buf, err_cap, "invalid bytecode: bad contract table entry");
                        ykvm_free_module(mod);
                        return NULL;
                    }
                }
            }
        }
    }

    if (r.pos != r.size) {
        snprintf(err_buf, err_cap, "invalid bytecode: trailing bytes at end of module");
        ykvm_free_module(mod);
        return NULL;
    }

    for (uint32_t ti = 0; ti < mod->type_count; ++ti) {
        const YkVmTypeEntry* te = &mod->types[ti];
        if (te->has_base_vtable != 0u) {
            for (uint32_t bi = 0u; bi < YK_BASE_VTABLE_COUNT; ++bi) {
                if (te->base_vtable[bi].vm_func_idx != UINT32_MAX && te->base_vtable[bi].vm_func_idx >= mod->func_count) {
                    snprintf(err_buf, err_cap, "invalid bytecode: base vtable func index out of range");
                    ykvm_free_module(mod);
                    return NULL;
                }
            }
        }
        for (uint32_t ii = 0u; ii < te->itable_count; ++ii) {
            for (uint32_t mi = 0u; mi < te->itable[ii].method_count; ++mi) {
                if (te->itable_methods[ii][mi].vm_func_idx >= mod->func_count) {
                    snprintf(err_buf, err_cap, "invalid bytecode: itable func index out of range");
                    ykvm_free_module(mod);
                    return NULL;
                }
            }
        }
    }

    if (!validate_type_graph_acyclic(mod, err_buf, err_cap)) {
        ykvm_free_module(mod);
        return NULL;
    }

    for (uint32_t i = 0; i < mod->func_count; ++i) {
        if (!validate_function(&mod->funcs[i], mod, err_buf, err_cap)) {
            ykvm_free_module(mod);
            return NULL;
        }
    }

    return mod;
}

void ykvm_free_module(YkVmModule* mod) {
    if (mod == NULL) {
        return;
    }
    free(mod->name);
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
        }
        free(mod->types);
    }
    if (mod->singletons != NULL) {
        for (uint32_t i = 0; i < mod->singleton_count; ++i) {
            free(mod->singletons[i].name);
        }
        free(mod->singletons);
    }
    if (mod->consts != NULL) {
        for (uint32_t i = 0; i < mod->const_count; ++i) {
            free(mod->consts[i].str_val);
        }
        free(mod->consts);
    }
    if (mod->native_names != NULL) {
        for (uint32_t i = 0; i < mod->native_count; ++i) {
            free(mod->native_names[i]);
        }
        free(mod->native_names);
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
    free(mod->global_agg_offsets);
    if (mod->funcs != NULL) {
        for (uint32_t i = 0; i < mod->func_count; ++i) {
            free(mod->funcs[i].name);
            free(mod->funcs[i].external_param_modes);
            free(mod->funcs[i].local_type_indices);
            free(mod->funcs[i].reg_agg_offsets);
            free(mod->funcs[i].insns);
            free(mod->funcs[i].lines);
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
    free(mod);
}
