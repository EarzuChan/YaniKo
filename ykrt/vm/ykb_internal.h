#ifndef YKRT_VM_YKB_INTERNAL_H
#define YKRT_VM_YKB_INTERNAL_H

#include "vm/ykb_format.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct YkVmLineEntry {
    uint32_t pc;
    uint32_t line;
} YkVmLineEntry;

typedef struct YkVmFunction {
    char* name;
    YkFuncInfo func_info;
    YkValueKind ret_kind;
    uint16_t param_count;
    uint16_t reg_count;
    uint32_t insn_count;
    uint32_t line_count;
    uint64_t* insns;
    YkVmLineEntry* lines;
} YkVmFunction;

typedef struct YkVmModule {
    char* name;
    char* source_file;
    uint32_t global_count;
    uint8_t* global_kinds;
    uint32_t func_count;
    YkVmFunction* funcs;
    int32_t init_func_index;
    int32_t main_func_index;
} YkVmModule;

YkVmModule* ykvm_load_module(const uint8_t* data, size_t size, char* err_buf, size_t err_cap);
void ykvm_free_module(YkVmModule* mod);

#ifdef __cplusplus
}
#endif

#endif
