#ifndef YKRT_CORE_CORO_H
#define YKRT_CORE_CORO_H

#include "core/space_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 宿主契约已核验。入口、参数和签名只借用到首次驱动返回 */
typedef struct YkTaskTarget {
    const YkModuleDesc* aot_desc;
    const char* module_name;
    const char* symbol_key;
    YkClosure* closure;
    const YkMainEntry* main;
    void* args;
    const char* return_type;
    YkSigAbiLayout layout;
    int aggregate;
} YkTaskTarget;

/* 源码位置只借用该帧持有的模块版本，不保留活动栈帧和根槽地址 */
typedef struct YkCoroFrame {
    YkObjHeader header;
    struct YkCoroFrame* parent;
    const YkCoroFrameDesc* desc;
    YkVmVersionHeader* vm_version;
    uint32_t inst_id;
    uint32_t payload_offset;
} YkCoroFrame;

const YkCoroFrame* ykrt_coro_trace(const YkSpace* space);
YkStatus ykrt_coro_begin(YkSpace* space, YkTask** out_task);
YkStatus ykrt_coro_launch(YkSpace* space, const YkTaskTarget* target, YkTask** out_task);
YkStatus ykrt_coro_call_main(YkSpace* space, YkMainEntry* entry);
YkStatus ykrt_coro_register_primitives(YkSpace* space);
YkStatus ykrt_coro_finish(YkSpace* space, YkStatus status);
void ykrt_coro_native(YkSpace* space, YkNativeBinding* binding, void* args, void* ret, const YkTypeDesc* gc_type);
/* 单帧内存上限，零恢复默认值。超限与分配失败走同一受保护退出 */
YkStatus ykrt_coro_set_frame_limit(YkSpace* space, size_t bytes);

/* 稀疏读取表按种类、槽和虚方法严格排序 */
static inline int ykrt_coro_read_before(const YkCoroRead* a, const YkCoroRead* b) {
    if (a->kind != b->kind)
        return a->kind < b->kind;
    if (a->index != b->index)
        return a->index < b->index;
    if (a->kind != YK_CORO_READ_DISPATCH)
        return 0;
    if (a->iface_id != b->iface_id)
        return a->iface_id < b->iface_id;
    return a->method < b->method;
}

/* 入口表在装载时检查，恢复点的读取表在安全点检查。含一个引用的结构体与引用本身可以等宽 */
static inline const YkGlobalSlotDesc* ykrt_coro_aot_global(const YkModuleDesc* desc, const YkCoroRead* read) {
    if ((read->kind != YK_CORO_READ_GLOBAL && read->kind != YK_CORO_READ_DISPATCH) || !desc->global_slots || read->index >= desc->global_slot_count)
        return NULL;
    const YkGlobalSlotDesc* slot = desc->global_slots + read->index;
    if (slot->byte_offset > desc->globals_size || slot->size > desc->globals_size - slot->byte_offset || (slot->is_ref && slot->size != sizeof(void*)))
        return NULL;
    if (read->kind == YK_CORO_READ_DISPATCH)
        return slot->is_ref && (read->iface_id || read->method < YK_BASE_VTABLE_COUNT) ? slot : NULL;
    const YkTypeDesc* td = read->gc_type;
    if (!td || td->size != slot->size || ykrt_is_ref_kind(td->kind) != slot->is_ref)
        return NULL;
    if (!slot->is_ref && td->kind != YK_TYPE_STRUCT && td->kind != YK_TYPE_ARRAY && td->kind != YK_TYPE_NULLABLE_VALUE && td->kind != YK_TYPE_ENUM)
        return NULL;
    return slot;
}

/* 核心与装载器内部使用 */
YkStatus ykrt_coro_check_updates(YkSpace* space, const YkHotSwapOverlayOps* overlay);
YkStatus ykrt_coro_close_space(YkSpace* space);
void ykrt_coro_destroy_space(YkSpace* space);
void ykrt_coro_scan_roots(YkSpace* space, YkRootVisitFn visit, YkRootVisitFn visit_native, YkVersionVisitFn version, void* ctx);
YkCoroSignal ykrt_coro_aot_checkpoint(YkSpace* space, uint32_t inst_id, const YkCoroFrameDesc* desc, void** payload);
int ykrt_coro_valid_frame(const YkCoroFrameDesc* desc);

#ifdef __cplusplus
}
#endif
#endif
