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

/*
 * 跨界签名准入（D10、LANG §9）：按流向递归判定每个位置能否跨界，与值核验分开进行；
 * 流向以值的去向区分：宿主流向脚本或脚本流向宿主；函数类型的参数反转流向，可空包装、按值字段与返回值保持流向
 */
#define YKRT_FLOW_HOST_TO_SCRIPT 1u
#define YKRT_FLOW_SCRIPT_TO_HOST 2u
YkStatus ykrt_admit_value_sig(YkSpace* space, const char* context_label, const char* sig, size_t sig_len, uint32_t flow);
/* host_calls 非零：宿主调用脚本（参数宿主流向脚本、返回脚本流向宿主）；为零：脚本调用宿主实现（原生函数、宿主闭包） */
YkStatus ykrt_admit_func_sig(YkSpace* space, const char* context_label, uint32_t param_count, const char* const* param_types, const char* return_type, int host_calls);
void ykrt_host_destroy_space_bindings(YkSpace* space);
/* 热替换事务结束：本批取得的显式句柄与隐式引用在提交后转正，回滚后永久失效（D2） */
void ykrt_host_bindings_end_txn(YkSpace* space, uint64_t txn_id, int commit);

#ifdef __cplusplus
}
#endif

#endif
