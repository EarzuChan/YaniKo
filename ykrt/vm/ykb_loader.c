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
    return read_bytes(r, out, 1);
}

static int read_u16(YkByteReader* r, uint16_t* out) {
    uint8_t buf[2];
    if (!read_bytes(r, buf, 2)) {
        return 0;
    }
    *out = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8u);
    return 1;
}

static int read_u32(YkByteReader* r, uint32_t* out) {
    uint8_t buf[4];
    if (!read_bytes(r, buf, 4)) {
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
    if (!read_bytes(r, buf, 8)) {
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

static int validate_function(const YkVmFunction* fn, const YkVmModule* mod, char* err, size_t err_cap) {
    if (fn->param_count > fn->reg_count) {
        snprintf(err, err_cap, "invalid bytecode: param_count exceeds reg_count in '%s'", fn->name);
        return 0;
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
            break;
        case YK_OP_CONST_I32:
        case YK_OP_CONST_BOOL:
        case YK_OP_RET:
        case YK_OP_PRINTLN_I32:
            if (a >= fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: register out of range");
                return 0;
            }
            break;
        case YK_OP_MOV:
        case YK_OP_NEG_I32:
        case YK_OP_NOT_BOOL:
            if (a >= fn->reg_count || b >= fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: register out of range");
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
        case YK_OP_ADD_I32:
        case YK_OP_SUB_I32:
        case YK_OP_MUL_I32:
        case YK_OP_DIV_I32:
        case YK_OP_REM_I32:
        case YK_OP_EQ_I32:
        case YK_OP_NE_I32:
        case YK_OP_LT_I32:
        case YK_OP_LE_I32:
        case YK_OP_GT_I32:
        case YK_OP_GE_I32:
        case YK_OP_EQ_BOOL:
        case YK_OP_NE_BOOL:
            if (a >= fn->reg_count || b >= fn->reg_count || c >= fn->reg_count) {
                snprintf(err, err_cap, "invalid bytecode: arithmetic register out of range");
                return 0;
            }
            break;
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
        default:
            snprintf(err, err_cap, "invalid bytecode: unknown opcode %u", (unsigned)op);
            return 0;
        }
    }
    return 1;
}

YkVmModule* ykvm_load_module(const uint8_t* data, size_t size, char* err_buf, size_t err_cap) {
    if (data == NULL || size < 28) {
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
        snprintf(err_buf, err_cap, "unsupported bytecode major version %u (expected %u)", (unsigned)major, (unsigned)YK_YKB_FORMAT_MAJOR);
        return NULL;
    }

    uint32_t mod_name_len = 0;
    if (!read_u32(&r, &mod_name_len)) {
        snprintf(err_buf, err_cap, "invalid bytecode: truncated module name length");
        return NULL;
    }
    char* mod_name = read_string(&r, mod_name_len);
    if (mod_name == NULL) {
        snprintf(err_buf, err_cap, "invalid bytecode: truncated module name");
        return NULL;
    }

    uint32_t src_file_len = 0;
    if (!read_u32(&r, &src_file_len)) {
        free(mod_name);
        snprintf(err_buf, err_cap, "invalid bytecode: truncated source file length");
        return NULL;
    }
    char* src_file = read_string(&r, src_file_len);
    if (src_file == NULL) {
        free(mod_name);
        snprintf(err_buf, err_cap, "invalid bytecode: truncated source file");
        return NULL;
    }

    uint32_t global_count = 0;
    uint32_t func_count = 0;
    int32_t init_idx = -1;
    int32_t main_idx = -1;

    if (!read_u32(&r, &global_count) || !read_u32(&r, &func_count) || !read_i32(&r, &init_idx) || !read_i32(&r, &main_idx)) {
        free(mod_name);
        free(src_file);
        snprintf(err_buf, err_cap, "invalid bytecode: truncated header counts");
        return NULL;
    }

    YkVmModule* mod = (YkVmModule*)calloc(1, sizeof(YkVmModule));
    if (mod == NULL) {
        free(mod_name);
        free(src_file);
        snprintf(err_buf, err_cap, "out of memory loading bytecode module");
        return NULL;
    }

    mod->name = mod_name;
    mod->source_file = src_file;

    mod->global_count = global_count;
    mod->func_count = func_count;
    mod->init_func_index = init_idx;
    mod->main_func_index = main_idx;

    if ((init_idx != -1 && (init_idx < 0 || (uint32_t)init_idx >= func_count)) || (main_idx != -1 && (main_idx < 0 || (uint32_t)main_idx >= func_count))) {
        snprintf(err_buf, err_cap, "invalid bytecode: entry function index out of range");
        ykvm_free_module(mod);
        return NULL;
    }

    if (global_count > 0) {
        if (global_count > r.size - r.pos) {
            snprintf(err_buf, err_cap, "invalid bytecode: truncated globals table");
            ykvm_free_module(mod);
            return NULL;
        }
        mod->global_kinds = (uint8_t*)malloc(global_count);
        if (mod->global_kinds == NULL || !read_bytes(&r, mod->global_kinds, global_count)) {
            snprintf(err_buf, err_cap, "invalid bytecode: failed to read globals table");
            ykvm_free_module(mod);
            return NULL;
        }
    }

    if (func_count > 0) {
        if (func_count > 1000000u) {
            snprintf(err_buf, err_cap, "invalid bytecode: excessive function count");
            ykvm_free_module(mod);
            return NULL;
        }
        mod->funcs = (YkVmFunction*)calloc(func_count, sizeof(YkVmFunction));
        if (mod->funcs == NULL) {
            snprintf(err_buf, err_cap, "out of memory allocating function table");
            ykvm_free_module(mod);
            return NULL;
        }

        for (uint32_t i = 0; i < func_count; ++i) {
            YkVmFunction* fn = &mod->funcs[i];
            uint32_t name_len = 0;
            uint8_t ret_kind = 0;
            if (!read_u32(&r, &name_len)) {
                snprintf(err_buf, err_cap, "invalid bytecode: truncated function header");
                ykvm_free_module(mod);
                return NULL;
            }
            fn->name = read_string(&r, name_len);
            if (fn->name == NULL || !read_u8(&r, &ret_kind) || !read_u16(&r, &fn->param_count) || !read_u16(&r, &fn->reg_count) || !read_u32(&r, &fn->insn_count) || !read_u32(&r, &fn->line_count)) {
                snprintf(err_buf, err_cap, "invalid bytecode: truncated function metadata");
                ykvm_free_module(mod);
                return NULL;
            }
            fn->ret_kind = (YkValueKind)ret_kind;
            fn->func_info.name = fn->name;
            fn->func_info.file = mod->source_file;

            if (fn->insn_count > 0) {
                if ((size_t)fn->insn_count > (r.size - r.pos) / 8u) {
                    snprintf(err_buf, err_cap, "invalid bytecode: truncated instruction stream");
                    ykvm_free_module(mod);
                    return NULL;
                }
                fn->insns = (uint64_t*)malloc(sizeof(uint64_t) * fn->insn_count);
                if (fn->insns == NULL) {
                    snprintf(err_buf, err_cap, "out of memory allocating instructions");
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
                    snprintf(err_buf, err_cap, "out of memory allocating line table");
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

    if (r.pos != r.size) {
        snprintf(err_buf, err_cap, "invalid bytecode: trailing bytes at end of module");
        ykvm_free_module(mod);
        return NULL;
    }

    for (uint32_t i = 0; i < func_count; ++i) {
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
    free(mod->source_file);
    free(mod->global_kinds);
    if (mod->funcs != NULL) {
        for (uint32_t i = 0; i < mod->func_count; ++i) {
            free(mod->funcs[i].name);
            free(mod->funcs[i].insns);
            free(mod->funcs[i].lines);
        }
        free(mod->funcs);
    }
    free(mod);
}
