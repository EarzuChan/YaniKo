#ifndef YKRT_CORE_CONCRETE_H
#define YKRT_CORE_CONCRETE_H

#include "yaniko/aot.h"

#ifdef __cplusplus
extern "C" {
#endif

/* M6ex2.0 同口径探针，仅统计表、节点及名称请求的字节数，不含分配器附加开销 */
typedef struct YkConcreteStats {
    size_t node_count, node_bytes, name_bytes, binding_count, binding_bytes, table_bytes;
    size_t rep_count, rep_table_bytes, rep_name_bytes;
    size_t intern_count, intern_bytes;
} YkConcreteStats;

YkConcreteStats ykrt_concrete_stats(const YkSpace* space);
const void* ykrt_concrete_identity(const void* obj);

#ifdef YK_M6EX2
struct YkTypeSig;
struct YkSigNode;
typedef struct YkConcreteNode YkConcreteNode;

/* 只有活对象及撤销日志引用绑定，空间驻留的类型本身不保活执行版本 */
typedef struct YkConcreteBinding {
    const YkTypeDesc* layout;
    YkConcreteNode* type;
    struct YkConcreteBinding* next;
    size_t refs;
} YkConcreteBinding;

/* 三个低位均已占用。仅实验版利用 Windows 64 位用户地址的最高位，避免改变已有描述符对齐及大小 */
#define YKRT_CONCRETE_BIT ((uintptr_t)1u << 63u)
static inline YkConcreteBinding* ykrt_obj_binding(const YkObjHeader* hdr) {
    if (hdr == NULL || !(hdr->desc_and_mark & YKRT_CONCRETE_BIT))
        return NULL;
    return (YkConcreteBinding*)(hdr->desc_and_mark & YK_OBJ_DESC_MASK & ~YKRT_CONCRETE_BIT);
}

static inline void ykrt_obj_set_binding(YkObjHeader* hdr, YkConcreteBinding* binding) {
    hdr->desc_and_mark = (uintptr_t)binding | YKRT_CONCRETE_BIT | (hdr->desc_and_mark & ~YK_OBJ_DESC_MASK);
}

void* ykrt_alloc_context(YkSpace* space, const YkTypeDesc* td, size_t size, YkTypeWitness arg);
int ykrt_is_concrete_node(const YkSpace* space, const void* obj, const struct YkTypeSig* sig, const struct YkSigNode* node);
int ykrt_matches_context(const void* obj, YkTypeWitness witness);
int ykrt_context_nullable(YkTypeWitness context);
const char* ykrt_context_base_name(YkTypeWitness context);
uint64_t ykrt_context_type_id(YkTypeWitness context);
YkConcreteBinding* ykrt_acquire_binding(YkConcreteNode* type, const YkTypeDesc* layout);
void ykrt_release_binding(YkConcreteBinding* binding);
void ykrt_concrete_measure(const YkSpace* space, YkConcreteStats* stats);
void ykrt_concrete_destroy(YkSpace* space);
#endif

#ifdef __cplusplus
}
#endif

#endif
