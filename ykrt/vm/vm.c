#include "core/vm_bridge.h"
#include "vm/ykb_internal.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef union YkVmValue {
    int32_t i32;
    uint32_t u32;
    uint8_t b;
    uint64_t raw;
} YkVmValue;

typedef struct YkVmLoadedModule {
    YkVmModule* module;
    YkVmValue* globals;
} YkVmLoadedModule;

typedef struct YkVmSpaceState {
    YkVmLoadedModule* modules;
    uint32_t module_count;
    uint32_t module_cap;
    YkVmValue* reg_stack;
    size_t reg_cap;
} YkVmSpaceState;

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

static YkVmValue exec_vm_func(YkSpace* space, YkVmSpaceState* st, YkVmLoadedModule* lm, uint32_t func_idx, size_t fp, size_t stack_top) {
    const YkVmModule* mod = lm->module;
    const YkVmFunction* fn = &mod->funcs[func_idx];

    YkFrame frame;
    frame.prev = NULL;
    frame.fn = &fn->func_info;
    frame.line = lookup_line(fn, 0);
    frame.nroots = 0;
    frame.roots = NULL;
    yk_frame_push(space, &frame);

    size_t callee_top = fp + (size_t)fn->reg_count;
    if (callee_top > stack_top) {
        if (!ensure_reg_stack(st, callee_top)) {
            yk_panic(space, "VM register stack overflow");
        }
        stack_top = st->reg_cap;
    }

    // 初始化非参数寄存器
    if (fn->reg_count > fn->param_count) {
        memset(&st->reg_stack[fp + fn->param_count], 0, sizeof(YkVmValue) * (size_t)(fn->reg_count - fn->param_count));
    }

    uint32_t pc = 0;
    YkVmValue ret_val = {0};

    while (pc < fn->insn_count) {
        uint64_t insn = fn->insns[pc];
        uint8_t op = yk_insn_op(insn);
        uint16_t a = yk_insn_a(insn);
        uint16_t b = yk_insn_b(insn);
        uint16_t c = yk_insn_c(insn);
        YkVmValue* regs = &st->reg_stack[fp];

        switch (op) {
        case YK_OP_NOP:
            ++pc;
            break;
        case YK_OP_CONST_I32:
            regs[a].i32 = yk_insn_imm32(insn);
            ++pc;
            break;
        case YK_OP_CONST_BOOL:
            regs[a].b = (uint8_t)(yk_insn_imm32(insn) != 0);
            ++pc;
            break;
        case YK_OP_MOV:
            regs[a] = regs[b];
            ++pc;
            break;
        case YK_OP_LOAD_GLOBAL:
            regs[a] = lm->globals[yk_insn_u32(insn)];
            ++pc;
            break;
        case YK_OP_STORE_GLOBAL:
            lm->globals[yk_insn_u32(insn)] = regs[a];
            ++pc;
            break;
        case YK_OP_NEG_I32:
            regs[a].i32 = (int32_t)(0u - (uint32_t)regs[b].i32);
            ++pc;
            break;
        case YK_OP_NOT_BOOL:
            regs[a].b = (uint8_t)(regs[b].b == 0);
            ++pc;
            break;
        case YK_OP_ADD_I32:
            regs[a].i32 = (int32_t)((uint32_t)regs[b].i32 + (uint32_t)regs[c].i32);
            ++pc;
            break;
        case YK_OP_SUB_I32:
            regs[a].i32 = (int32_t)((uint32_t)regs[b].i32 - (uint32_t)regs[c].i32);
            ++pc;
            break;
        case YK_OP_MUL_I32:
            regs[a].i32 = (int32_t)((uint32_t)regs[b].i32 * (uint32_t)regs[c].i32);
            ++pc;
            break;
        case YK_OP_DIV_I32: {
            int32_t lhs = regs[b].i32;
            int32_t rhs = regs[c].i32;
            if (rhs == 0) {
                frame.line = lookup_line(fn, pc);
                yk_panic(space, "integer division by zero");
            }
            if (lhs == INT32_MIN && rhs == -1) {
                regs[a].i32 = INT32_MIN;
            } else {
                regs[a].i32 = lhs / rhs;
            }
            ++pc;
            break;
        }
        case YK_OP_REM_I32: {
            int32_t lhs = regs[b].i32;
            int32_t rhs = regs[c].i32;
            if (rhs == 0) {
                frame.line = lookup_line(fn, pc);
                yk_panic(space, "integer division by zero");
            }
            if (lhs == INT32_MIN && rhs == -1) {
                regs[a].i32 = 0;
            } else {
                regs[a].i32 = lhs % rhs;
            }
            ++pc;
            break;
        }
        case YK_OP_EQ_I32:
            regs[a].b = (uint8_t)(regs[b].i32 == regs[c].i32);
            ++pc;
            break;
        case YK_OP_NE_I32:
            regs[a].b = (uint8_t)(regs[b].i32 != regs[c].i32);
            ++pc;
            break;
        case YK_OP_LT_I32:
            regs[a].b = (uint8_t)(regs[b].i32 < regs[c].i32);
            ++pc;
            break;
        case YK_OP_LE_I32:
            regs[a].b = (uint8_t)(regs[b].i32 <= regs[c].i32);
            ++pc;
            break;
        case YK_OP_GT_I32:
            regs[a].b = (uint8_t)(regs[b].i32 > regs[c].i32);
            ++pc;
            break;
        case YK_OP_GE_I32:
            regs[a].b = (uint8_t)(regs[b].i32 >= regs[c].i32);
            ++pc;
            break;
        case YK_OP_EQ_BOOL:
            regs[a].b = (uint8_t)((regs[b].b != 0) == (regs[c].b != 0));
            ++pc;
            break;
        case YK_OP_NE_BOOL:
            regs[a].b = (uint8_t)((regs[b].b != 0) != (regs[c].b != 0));
            ++pc;
            break;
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
            frame.line = lookup_line(fn, pc);
            uint32_t callee_idx = (uint32_t)c;
            const YkVmFunction* callee = &mod->funcs[callee_idx];
            size_t next_fp = callee_top;
            size_t need = next_fp + (size_t)callee->reg_count;
            if (!ensure_reg_stack(st, need)) {
                yk_panic(space, "VM register stack overflow");
            }
            stack_top = st->reg_cap;
            for (uint16_t pi = 0; pi < callee->param_count; ++pi) {
                st->reg_stack[next_fp + pi] = st->reg_stack[fp + b + pi];
            }
            YkVmValue res = exec_vm_func(space, st, lm, callee_idx, next_fp, stack_top);
            st->reg_stack[fp + a] = res;
            ++pc;
            break;
        }
        case YK_OP_RET:
            ret_val = regs[a];
            yk_frame_pop(space, &frame);
            return ret_val;
        case YK_OP_RET_VOID:
            yk_frame_pop(space, &frame);
            return ret_val;
        case YK_OP_PRINTLN_I32:
            frame.line = lookup_line(fn, pc);
            yk_println_int(regs[a].i32);
            ++pc;
            break;
        default:
            frame.line = lookup_line(fn, pc);
            yk_panic(space, "illegal VM opcode");
            break;
        }
    }

    yk_frame_pop(space, &frame);
    return ret_val;
}

static void vm_destroy_space(void* vm_state) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL) {
        return;
    }
    for (uint32_t i = 0; i < st->module_count; ++i) {
        ykvm_free_module(st->modules[i].module);
        free(st->modules[i].globals);
    }
    free(st->modules);
    free(st->reg_stack);
    free(st);
}

static YkStatus vm_load_bytecode(YkSpace* space, void** vm_state_slot, const uint8_t* data, size_t size, char* out_module_name, size_t out_name_cap) {
    char err_buf[256] = {0};
    YkVmModule* mod = ykvm_load_module(data, size, err_buf, sizeof(err_buf));
    if (mod == NULL) {
        ykrt_space_set_error(space, err_buf);
        return YK_ERR_BAD_BYTECODE;
    }

    YkVmSpaceState* st = (YkVmSpaceState*)(*vm_state_slot);
    if (st == NULL) {
        st = (YkVmSpaceState*)calloc(1, sizeof(YkVmSpaceState));
        if (st == NULL) {
            ykvm_free_module(mod);
            ykrt_space_set_error(space, "out of memory creating VM space state");
            return YK_ERR_OOM;
        }
        *vm_state_slot = st;
    }

    if (st->module_count >= st->module_cap) {
        uint32_t new_cap = st->module_cap == 0 ? 4u : st->module_cap * 2u;
        YkVmLoadedModule* grown = (YkVmLoadedModule*)realloc(st->modules, sizeof(YkVmLoadedModule) * new_cap);
        if (grown == NULL) {
            ykvm_free_module(mod);
            ykrt_space_set_error(space, "out of memory expanding VM module list");
            return YK_ERR_OOM;
        }
        st->modules = grown;
        st->module_cap = new_cap;
    }

    YkVmValue* globals = NULL;
    if (mod->global_count > 0) {
        globals = (YkVmValue*)calloc(mod->global_count, sizeof(YkVmValue));
        if (globals == NULL) {
            ykvm_free_module(mod);
            ykrt_space_set_error(space, "out of memory allocating VM globals");
            return YK_ERR_OOM;
        }
    }

    // 若同模块名已加载则覆盖旧槽位（当前 M1 单文件按加载顺序后覆盖）
    uint32_t slot = st->module_count;
    for (uint32_t i = 0; i < st->module_count; ++i) {
        if (strcmp(st->modules[i].module->name, mod->name) == 0) {
            ykvm_free_module(st->modules[i].module);
            free(st->modules[i].globals);
            slot = i;
            break;
        }
    }
    if (slot == st->module_count) {
        ++st->module_count;
    }
    st->modules[slot].module = mod;
    st->modules[slot].globals = globals;

    if (out_module_name != NULL && out_name_cap > 0) {
        snprintf(out_module_name, out_name_cap, "%s", mod->name);
    }

    if (mod->init_func_index >= 0) {
        yk_space_enter(space);
        exec_vm_func(space, st, &st->modules[slot], (uint32_t)mod->init_func_index, 0, st->reg_cap);
        yk_space_leave(space);
    }

    return YK_OK;
}

static YkStatus vm_call_main(YkSpace* space, void* vm_state, const char* module_name, int32_t* out_exit_code) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st == NULL || module_name == NULL) {
        ykrt_space_set_error(space, "module is not loaded");
        return YK_ERR_NOT_FOUND;
    }
    YkVmLoadedModule* lm = NULL;
    for (uint32_t i = 0; i < st->module_count; ++i) {
        if (strcmp(st->modules[i].module->name, module_name) == 0) {
            lm = &st->modules[i];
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
    uint32_t main_idx = (uint32_t)lm->module->main_func_index;
    const YkVmFunction* main_fn = &lm->module->funcs[main_idx];
    YkVmValue ret = exec_vm_func(space, st, lm, main_idx, 0, st->reg_cap);
    if (out_exit_code != NULL) {
        *out_exit_code = (main_fn->ret_kind == YK_VAL_INT) ? ret.i32 : 0;
    }
    return YK_OK;
}

void yk_vm_install(void) {
    YkVmHooks hooks;
    hooks.destroy_space = vm_destroy_space;
    hooks.load_bytecode = vm_load_bytecode;
    hooks.call_main = vm_call_main;
    ykrt_register_vm(&hooks);
}
