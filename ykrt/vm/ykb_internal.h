#ifndef YKRT_VM_YKB_INTERNAL_H
#define YKRT_VM_YKB_INTERNAL_H

#include "vm/ykb_format.h"
#include "yaniko/detail/type_id.h"

#ifdef __cplusplus
extern "C" {
#endif

static inline uint16_t ykvm_context_arg(const char* recipe, uint32_t index) {
    const unsigned char* p = (const unsigned char*)recipe + index * 2u;
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

/* 按类型身份识别暂停帧和闭包字段中的上下文槽 */
static inline int ykvm_is_type_witness(const YkTypeDesc* td) {
    return td->kind == YK_TYPE_STRUCT && td->size == sizeof(YkTypeContext) && td->type_id == yk_type_id_of(YK_TYPE_CONTEXT_NAME, sizeof(YK_TYPE_CONTEXT_NAME) - 1u);
}

typedef struct YkVmLineEntry {
    uint32_t pc;
    uint32_t line;
} YkVmLineEntry;

typedef struct YkVmStructField {
    uint32_t offset;
    uint32_t type_idx;
} YkVmStructField;

typedef struct YkVmEnumVariantStorage {
    uint32_t* ref_offsets;
    YkGcSubField* sub_fields;
    uint32_t* sub_field_type_indices;
} YkVmEnumVariantStorage;

typedef struct YkVmTypeEntry {
    YkTypeDesc desc;
    char* owned_name;
    uint32_t elem_type_idx;
    uint32_t array_len;
    uint32_t field_count;
    YkVmStructField* fields;
    uint32_t* ref_offsets;
    uint64_t* interface_ids;
    YkVMethodEntry base_vtable[YK_BASE_VTABLE_COUNT];
    uint8_t has_base_vtable;
    uint8_t has_gc_refs;
    uint32_t itable_count;
    YkITableEntry* itable;
    YkVMethodEntry** itable_methods;
    YkGcSubField* sub_fields;
    uint32_t* sub_field_type_indices;
    YkEnumVariantGcDesc* enum_variants;
    YkVmEnumVariantStorage* enum_variant_storage;
    uint8_t mig_kind;
    uint8_t mig_flags;
    char* mig_primary_key;
    char* mig_fallback_key;
    uint64_t mig_layout_hash;
    char* decl_module;
    uint64_t rep_hash;
    uint64_t inst_rep_key_hash;
    uint64_t inst_rep_hash;
    char* inst_rep_name;
    uint64_t mig_self_body_hash;
    uint64_t mig_outer_body_hash;
} YkVmTypeEntry;

typedef struct YkVmSingleton {
    char* name;
    uint32_t init_func_idx;
    uint32_t type_idx;
    char* mig_primary_key;
    char* mig_fallback_key;
} YkVmSingleton;

typedef struct YkVmConstEntry {
    uint8_t kind; /* 0 = 64位数值位模式, 1 = 字符串 */
    uint64_t u64_val;
    char* str_val;
    uint32_t str_len;
} YkVmConstEntry;

typedef struct YkVmExternalImport {
    char* dll_name;
    char* symbol_name;
} YkVmExternalImport;

typedef struct YkVmCoroState {
    YkCoroFrameDesc desc;
    uint32_t checkpoint_pc;
    uint32_t resume_pc;
    uint32_t cancel_pc;
    uint32_t result_local;
} YkVmCoroState;

typedef struct YkVmCoroFunction {
    uint32_t state_count;
    YkVmCoroState* states;
} YkVmCoroFunction;

typedef struct YkVmFunction {
    char* name;
    char* closure_type_sig;
    uint32_t file_index;
    YkFuncInfo func_info;
    uint32_t ret_type_idx;
    uint8_t first_param_mut_ref;
    uint8_t is_native;
    uint32_t native_index;
    uint8_t is_external;
    uint32_t external_index;
    uint8_t* external_param_modes;
    uint16_t param_count;
    uint16_t reg_count;
    uint32_t* local_type_indices;
    size_t* reg_agg_offsets;
    size_t agg_frame_size;
    size_t agg_frame_align;
    uint32_t insn_count;
    uint32_t line_count;
    uint64_t* insns;
    YkVmLineEntry* lines;
    uint8_t mig_closure_kind;
    uint8_t mig_flags;
    char* mig_primary_key;
    char* mig_fallback_key;
    uint64_t mig_call_sig_hash;
    uint64_t mig_vslot_sig_hash;
    uint32_t mig_closure_env_type_idx;
    uint64_t mig_closure_env_layout_hash;
    uint32_t mig_owner_type_idx;
    uint64_t mig_self_body_hash;
    uint64_t mig_outer_body_hash;
    YkVmCoroFunction* coro;
} YkVmFunction;

static inline int32_t lookup_line(const YkVmFunction* fn, uint32_t pc) {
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

static inline int ykvm_is_call_checkpoint(const YkVmFunction* fn, uint32_t pc) {
    return fn->coro && pc < fn->insn_count && yk_insn_op(fn->insns[pc]) == YK_OP_CORO_CHECK;
}

typedef struct YkVmCallSig {
    uint32_t ret_type_idx;
    uint8_t param_count;
    uint8_t is_suspend;
    uint32_t* param_type_indices;
} YkVmCallSig;

typedef struct YkVmExportFunc {
    char* symbol_key;
    uint64_t sig_hash;
    uint32_t func_idx;
} YkVmExportFunc;

typedef struct YkVmImportFunc {
    char* module_name;
    char* symbol_key;
    uint64_t sig_hash;
    uint32_t call_sig_idx;
    uint8_t first_param_mut_ref;
    uint32_t mut_ptr_mask;
} YkVmImportFunc;

typedef struct YkVmContractEntry {
    char* module_name;
    char* key;
    uint64_t hash;
} YkVmContractEntry;

typedef struct YkVmGlobalDesc {
    char* name;
    uint8_t is_native_val;
    uint8_t allows_null;
    char* native_name;
    char* type_sig;
    uint8_t mig_flags;
    char* mig_primary_key;
    char* mig_fallback_key;
    char* mig_type_key;
    uint64_t mig_layout_hash;
} YkVmGlobalDesc;

typedef struct YkVmTestEntry {
    char* symbol;
    uint32_t func_idx;
} YkVmTestEntry;

typedef struct YkVmModule {
    uint16_t format_major;
    uint16_t format_minor;
    uint8_t has_hotswap_meta;
    char* name;
    uint32_t file_count;
    char** files;
    uint32_t type_count;
    YkVmTypeEntry* types;
    uint32_t const_count;
    YkVmConstEntry* consts;
    uint32_t native_count;
    YkNativeReqDesc* natives;
    uint32_t external_count;
    YkVmExternalImport* externals;
    uint32_t global_count;
    uint32_t* global_type_indices;
    uint32_t* global_explicit_aligns;
    YkVmGlobalDesc* global_descs;
    size_t* global_agg_offsets;
    size_t global_agg_size;
    size_t global_agg_align;
    uint32_t func_count;
    YkVmFunction* funcs;
    uint32_t coro_entry_count;
    YkCoroEntryReads* coro_entries;
    uint32_t singleton_count;
    YkVmSingleton* singletons;
    uint32_t call_sig_count;
    YkVmCallSig* call_sigs;
    uint32_t dep_count;
    char** dep_names;
    uint32_t export_func_count;
    YkVmExportFunc* export_funcs;
    uint32_t import_func_count;
    YkVmImportFunc* import_funcs;
    uint32_t export_type_contract_count;
    YkVmContractEntry* export_type_contracts;
    uint32_t import_type_contract_count;
    YkVmContractEntry* import_type_contracts;
    uint32_t export_body_contract_count;
    YkVmContractEntry* export_body_contracts;
    uint32_t import_body_contract_count;
    YkVmContractEntry* import_body_contracts;
    uint32_t host_type_count;
    YkTypeContractDesc* host_types;
    uint32_t value_array_desc_count;
    YkValueArrayDesc* value_array_descs;
    uint32_t callback_sig_count;
    YkCallbackSigDesc* callback_sigs;
    YkCallbackParamDesc** callback_sig_params;
    uint32_t host_func_count;
    YkHostExportFuncDesc* host_funcs;
    uint32_t test_entry_count;
    YkVmTestEntry* test_entries;
    /* 本模块引入的名义类型表示（D11），名称借用类型条目中的迁移键 */
    uint32_t type_rep_count;
    YkTypeRepDesc* type_reps;
    int32_t init_func_index;
    int32_t main_func_index;
} YkVmModule;

YkVmModule* ykvm_load_module(const uint8_t* data, size_t size, char* err_buf, size_t err_cap);
void ykvm_free_module(YkVmModule* mod);

#ifdef __cplusplus
}
#endif

#endif
