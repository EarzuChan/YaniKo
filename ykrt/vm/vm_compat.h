#ifndef YKRT_VM_VM_COMPAT_H
#define YKRT_VM_VM_COMPAT_H

#include "vm/ykb_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 热替换静态兼容判定：只比较同一模块的新旧 .ykb 产物，不接受也不读写空间；ykdev 预检与 VM 安全点提交共用 */

/* 判定类型键是否属于本批替换的模块（未带模块前缀的键归入 default_module） */
typedef int (*YkVmCompatScopeFn)(void* ctx, const char* type_key, const char* default_module);

typedef struct YkVmCompatTdPair {
    uint32_t old_type_idx;
    uint32_t new_type_idx;
} YkVmCompatTdPair;

/* 需要运行时在安全点按存活堆核对的条件（判定器只给出条件，不访问堆） */
typedef enum YkVmCompatLiveKind {
    YK_VM_COMPAT_LIVE_DELETED_IFACE = 1,
    YK_VM_COMPAT_LIVE_DELETED_TYPE = 2,
    YK_VM_COMPAT_LIVE_SPLIT_DESC = 3
} YkVmCompatLiveKind;

typedef struct YkVmCompatLiveCheck {
    uint8_t kind;
    uint32_t old_type_idx;
    uint32_t new_type_idx;
} YkVmCompatLiveCheck;

typedef struct YkVmCompatPlan {
    uint32_t* closure_func_map;
    uint32_t* func_forward;
    uint32_t* global_forward;
    uint32_t* new_global_from_old;
    uint32_t* singleton_forward;
    uint32_t* new_singleton_from_old;
    YkVmCompatTdPair* td_pairs;
    uint32_t td_pair_count;
    uint32_t td_pair_cap;
    YkVmCompatLiveCheck* live_checks;
    uint32_t live_check_count;
    uint32_t live_check_cap;
} YkVmCompatPlan;

typedef enum YkVmCompatStatus {
    YK_VM_COMPAT_OK = 0,
    YK_VM_COMPAT_INCOMPATIBLE = 1,
    YK_VM_COMPAT_OOM = 2
} YkVmCompatStatus;

YkVmCompatStatus ykvm_compat_build_plan(const YkVmModule* old_mod, const YkVmModule* new_mod, YkVmCompatScopeFn in_scope, void* scope_ctx, YkVmCompatPlan* out_plan, char* reason, size_t reason_cap);
void ykvm_compat_free_plan(YkVmCompatPlan* plan);
/* 存活条件不满足时的统一英文诊断 */
void ykvm_compat_format_live_reason(const YkVmModule* old_mod, const YkVmModule* new_mod, const YkVmCompatLiveCheck* check, char* reason, size_t reason_cap);
int ykvm_compat_type_key_owned_by(const char* type_key, const char* default_module, const char* module_name);

#ifdef __cplusplus
}
#endif

#endif
