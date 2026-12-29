#ifndef YKRT_CORE_TYPE_SIG_H
#define YKRT_CORE_TYPE_SIG_H

#include "core/space_internal.h"
#include "yaniko/detail/type_id.h"

#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 跨界类型签名的结构化表示：宿主与模块契约中的签名文本统一先解析为节点树，
 * ABI 布局、值核验、闭包签名与宿主类型绑定都在同一棵树上工作，不再各自切字符串
 */

#define YKRT_SIG_NONE 0xFFFFu
#define YKRT_SIG_RECEIVER 1u
#define YKRT_SIG_SUSPEND 2u
#define YKRT_SIG_BOOLEAN 4u
#define YKRT_SIG_CHAR 8u

typedef enum YkSigKind {
    YK_SIGK_UNIT = 1,
    YK_SIGK_NOTHING = 2,
    YK_SIGK_PRIM = 3,
    YK_SIGK_STRING = 4,
    YK_SIGK_ANYREF = 5,
    YK_SIGK_NATIVE_HANDLE = 6,
    YK_SIGK_NULLABLE = 7,
    YK_SIGK_FN = 8,
    YK_SIGK_ARRAY = 9,
    YK_SIGK_RAW_ARRAY = 10,
    YK_SIGK_INLINE_ARRAY = 11,
    YK_SIGK_RANGE = 12,
    YK_SIGK_GENERIC = 13,
    YK_SIGK_NOMINAL = 14
} YkSigKind;

/* 节点覆盖签名文本中的一段；函数类型的子节点依次为各参数，最后一个为返回类型 */
typedef struct YkSigNode {
    uint8_t kind;
    uint8_t prim_size;
    uint8_t prim_align;
    uint8_t flags;
    uint16_t text_off;
    uint16_t text_len;
    uint16_t name_len;
    uint16_t first_child;
    uint16_t next_sibling;
    uint16_t child_count;
    uint32_t array_len;
} YkSigNode;

/* 数值原语的任意位模式都可传入，Char 和 Boolean 仍需检查取值 */
static inline int ykrt_sig_accepts_all_bits(const YkSigNode* node) {
    return node->kind == YK_SIGK_PRIM && !node->flags;
}

typedef struct YkTypeSig {
    const char* text;
    uint32_t len;
    uint32_t node_count;
    YkSigNode nodes[YK_TYPE_MAX_NODES];
} YkTypeSig;

/* 解析期装载中的模块契约（宿主类型尚未进入空间时用于名义类型查找） */
typedef struct YkContractScope {
    const char* loading_mod;
    uint32_t loading_type_count;
    const YkTypeContractDesc* loading_types;
} YkContractScope;

/* 值核验选项：允许尚未装载的名义类型；仅接受对象引用槽（@Native val 引用注入） */
#define YKRT_SIG_ALLOW_UNLOADED 1u
#define YKRT_SIG_REF_SLOT_ONLY 2u

/* 解析成功返回 1；签名须为唯一规范形式（无空白，可空函数写作 (Fn(...)->R)?） */
int ykrt_type_sig_parse(const char* text, size_t len, YkTypeSig* out);
/* 内部结构编码另允许模块限定、局部及私有声明名，不接受为宿主签名 */
int ykrt_type_sig_parse_internal(const char* text, size_t len, YkTypeSig* out);
int ykrt_type_sig_well_formed(const char* text, size_t len);
/* 规范形式唯一，因此结构相同等价于两段文本都合法且逐字节相同 */
int ykrt_type_sig_same(const char* a, size_t a_len, const char* b, size_t b_len);
static inline int ykrt_type_sig_same_cstr(const char* a, const char* b) {
    return a != NULL && b != NULL && ykrt_type_sig_same(a, strlen(a), b, strlen(b));
}
static inline const YkSigNode* ykrt_type_sig_child(const YkTypeSig* sig, const YkSigNode* node, uint32_t index) {
    uint32_t cur = node->first_child;
    while (cur != YKRT_SIG_NONE && index > 0u) {
        cur = sig->nodes[cur].next_sibling;
        --index;
    }
    return (cur != YKRT_SIG_NONE) ? &sig->nodes[cur] : NULL;
}

/* 与编译器的可空值布局一致：Unit? 只有标志，其他零大小值保留一个占位字节 */
static inline uint32_t ykrt_nullable_has_offset(const YkSigNode* inner, uint32_t size) {
    return inner->kind == YK_SIGK_UNIT ? 0u : (size ? size : 1u);
}

int ykrt_type_sig_node_layout(const YkSpace* space, const YkContractScope* scope, const YkTypeSig* sig, const YkSigNode* node, uint32_t depth, YkSigAbiLayout* out);
YkStatus ykrt_type_sig_validate_node(YkSpace* space, const YkContractScope* scope, const YkTypeSig* sig, const YkSigNode* node, const void* val_ptr, uint32_t flags, char* err_buf, size_t err_cap, uint32_t depth);
YkStatus ykrt_validate_host_node(YkSpace* space, const char* label, const YkTypeSig* sig, const YkSigNode* node, const void* value);

/* 跨界签名准入内部三态：未取得声明（仅装载前登记使用）不等于执行权限，合并遵循 REJECT > PENDING > ALLOW */
typedef enum YkAdmitResult {
    YK_ADMIT_ALLOW = 0,
    YK_ADMIT_PENDING = 1,
    YK_ADMIT_REJECT = 2
} YkAdmitResult;

YkStatus ykrt_admit_value_sig_in_scope(YkSpace* space, const char* context_label, const YkContractScope* scope, const char* sig, size_t sig_len, uint32_t flow, int allow_pending);
YkStatus ykrt_parse_host_sig(YkSpace* space, const char* context_label, const YkContractScope* scope, const char* text, uint32_t flow, YkTypeSig* out);
YkStatus ykrt_admit_func_sig_in_scope(YkSpace* space, const char* context_label, const YkContractScope* scope, uint32_t param_count, const char* const* param_types, const char* return_type, int host_calls, int allow_pending);

/* 宿主类型绑定：枚举签名中按值嵌入（不经引用、闭包或数组间接）的名义类型 */
typedef YkStatus (*YkSigValueNominalFn)(void* ctx, const char* qname, size_t qname_len);
YkStatus ykrt_type_sig_visit_value_nominals(const YkTypeSig* sig, const YkSigNode* node, YkSigValueNominalFn fn, void* ctx);

#ifdef __cplusplus
}
#endif

#endif
