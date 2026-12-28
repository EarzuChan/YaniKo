#ifndef YKRT_CORE_CONCRETE_H
#define YKRT_CORE_CONCRETE_H

#include "yaniko/aot.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 只统计表、节点及名称请求的字节数，不含分配器附加开销 */
typedef struct YkConcreteStats {
    size_t node_count, node_bytes, name_bytes, binding_count, binding_bytes, table_bytes;
    size_t rep_count, rep_table_bytes, rep_name_bytes;
} YkConcreteStats;

YkConcreteStats ykrt_concrete_stats(const YkSpace* space);
const void* ykrt_concrete_identity(const void* obj);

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

/* GC 链上的对象均按至少 8 字节对齐。重建链时保留描述符入口的种类 */
#define YKRT_CONCRETE_BIT ((uintptr_t)1u)
static inline YkObjHeader* ykrt_gc_next(const YkObjHeader* hdr) {
    return (YkObjHeader*)(hdr->gc_link & ~YKRT_CONCRETE_BIT);
}

static inline void ykrt_gc_set_next(YkObjHeader* hdr, YkObjHeader* next) {
    hdr->gc_link = (uintptr_t)next | (hdr->gc_link & YKRT_CONCRETE_BIT);
}

static inline YkConcreteBinding* ykrt_obj_binding(const YkObjHeader* hdr) {
    if (hdr == NULL || !(hdr->gc_link & YKRT_CONCRETE_BIT))
        return NULL;
    return (YkConcreteBinding*)(hdr->desc_and_mark & YK_OBJ_DESC_MASK);
}

static inline void ykrt_obj_set_binding(YkObjHeader* hdr, YkConcreteBinding* binding) {
    hdr->gc_link |= YKRT_CONCRETE_BIT;
    hdr->desc_and_mark = (uintptr_t)binding | (hdr->desc_and_mark & ~YK_OBJ_DESC_MASK);
}

int ykrt_validate_projection(const YkTypeDesc* td);
int ykrt_validate_context_expr(const char* text, size_t len, uint32_t arity);
YkStatus ykrt_register_concrete(YkSpace* space, const char* text, size_t len, YkConcreteNode** out);
YkStatus ykrt_bind_host_array(YkSpace* space, void* obj, const struct YkTypeSig* sig, const struct YkSigNode* node);
void* ykrt_alloc_context(YkSpace* space, const YkTypeDesc* td, size_t size, YkTypeContext arg);
int ykrt_is_concrete_node(const YkSpace* space, const void* obj, const struct YkTypeSig* sig, const struct YkSigNode* node);
int ykrt_equality_compatible(const YkTypeDesc* ta, const YkTypeDesc* tb, const void* a, const void* b);
int ykrt_matches_context(const void* obj, YkTypeContext witness);
int ykrt_context_nullable(YkTypeContext context);
void ykrt_context_display(YkTypeContext context, int nullable, char* dst, size_t cap);
typedef void (*YkContextVisitFn)(void* ctx, const char* module, uint64_t type_id);
void ykrt_visit_context(YkTypeContext context, YkContextVisitFn visit, void* ctx);
void ykrt_visit_object_context(const YkObjHeader* obj, YkContextVisitFn visit, void* ctx);
YkStatus ykrt_acquire_binding(YkSpace* space, YkConcreteNode* type, const YkTypeDesc* layout, YkConcreteBinding** out);
void ykrt_release_binding(YkConcreteBinding* binding);
void ykrt_concrete_measure(const YkSpace* space, YkConcreteStats* stats);
void ykrt_concrete_destroy(YkSpace* space);

#ifdef __cplusplus
}
#endif

#endif
