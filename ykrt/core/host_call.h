#ifndef YKRT_CORE_HOST_CALL_H
#define YKRT_CORE_HOST_CALL_H

#include "core/space_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

struct YkImplicitCallBinding {
    char* module_name;
    char* qualified_name;
    char* short_name;
    uint8_t is_root_ns;
    uint32_t param_count;
    char** param_type_sigs;
    char* ret_type_sig;
    char* export_symbol_key;
    uint64_t sig_hash;
    /* 在热替换候选初始化期间登记时为该事务号，提交后清零，回滚时整体撤销 */
    uint64_t txn_id;
};

int ykrt_is_valid_fn_type_sig(const char* sig, size_t sig_len, const char** out_ret_sig, size_t* out_ret_len);
char* ykrt_format_canonical_fn_sig(const YkHostFuncSig* sig);
YkStatus ykrt_validate_value_against_sig(YkSpace* space, const char* loading_mod, uint32_t loading_type_count, const YkTypeContractDesc* loading_types, const char* sig, size_t sig_len, const void* val_ptr, int allow_unloaded_nominal,
                                         int ref_slot_only, char* err_buf, size_t err_cap, uint32_t depth);
YkStatus ykrt_validate_host_arg_or_error(YkSpace* space, const char* context_label, const char* sig, size_t sig_len, const void* val_ptr);
void ykrt_host_destroy_space_bindings(YkSpace* space);
/* 热替换事务结束：本批取得的显式句柄与隐式引用在提交后转正，回滚后永久失效（D2） */
void ykrt_host_bindings_end_txn(YkSpace* space, uint64_t txn_id, int commit);

#ifdef __cplusplus
}
#endif

#endif
