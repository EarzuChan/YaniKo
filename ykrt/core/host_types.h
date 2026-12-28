#ifndef YKRT_CORE_HOST_TYPES_H
#define YKRT_CORE_HOST_TYPES_H

#include "core/type_sig.h"

#ifdef __cplusplus
extern "C" {
#endif

const char* ykrt_host_type_kind_name(uint8_t kind);
int ykrt_qualified_name_targets_module(const char* qualified_name, const char* module_name);
const YkHostTypeSpec* ykrt_find_registered_host_type_spec(const YkSpace* space, const char* qname, size_t qlen);
/* 装载阶段 ①：核对宿主为该模块登记的全部类型绑定 */
YkStatus ykrt_host_types_validate_module(YkSpace* space, const YkContractScope* scope);
/* 签名中按值嵌入的公开 struct / enum 须已登记原始布局且与模块契约一致 */
YkStatus ykrt_host_types_check_value_sig(YkSpace* space, const YkContractScope* scope, const char* context_kind, const char* context_name, const char* sig, size_t sig_len);
YkStatus ykrt_host_types_check_value_node(YkSpace* space, const YkContractScope* scope, const char* kind, const char* name, const YkTypeSig* sig, const YkSigNode* node);
void ykrt_host_types_destroy_space(YkSpace* space);

#ifdef __cplusplus
}
#endif

#endif
