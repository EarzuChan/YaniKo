#ifndef YKRT_CORE_SPACE_INTERNAL_H
#define YKRT_CORE_SPACE_INTERNAL_H

#include "core/vm_bridge.h"

#include <setjmp.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct YkSpaceModuleSlot {
    const YkModuleDesc* desc;
    void* globals;
    YkNativeFn* natives;
} YkSpaceModuleSlot;

typedef struct YkNativeEntry {
    char* name;
    YkNativeFn fn;
} YkNativeEntry;

typedef struct YkUnwindEntry {
    jmp_buf buf;
    struct YkUnwindEntry* prev;
    YkFrame* frame_watermark;
    size_t enter_depth;
    uint32_t native_depth_watermark;
    void* vm_frame_watermark;
} YkUnwindEntry;

typedef struct YkGcArena {
    struct YkGcArena* next;
    size_t used;
    size_t cap;
    uint8_t data[1];
} YkGcArena;

typedef struct YkExplicitRoot {
    void* obj;
    uint32_t ref_count;
} YkExplicitRoot;

struct YkSpace {
    char last_error[512];
    YkFrame* top_frame;
    volatile long owner_thread_id;
    uint32_t enter_depth;
    uint32_t native_depth;
    uint32_t vm_max_frames;
    uintptr_t stack_low_limit;
    uintptr_t stack_high_limit;
    void* vm_state;
    YkSpaceModuleSlot* modules;
    uint32_t module_cap;
    YkUnwindEntry* unwind_top;

    /* 原生函数按空间注册表 */
    YkNativeEntry* natives;
    uint32_t native_count;
    uint32_t native_cap;

    /* 宿主 panic 钩子 */
    YkPanicHookFn panic_hook;
    void* panic_hook_user_data;

    /* GC 骨架：本空间内存块与分配对象链表 */
    YkGcArena* gc_arenas;
    YkObjHeader* gc_objects;
    YkExplicitRoot* explicit_roots;
    uint32_t explicit_root_count;
    uint32_t explicit_root_cap;
};

#define YKRT_GC_MARK_MASK ((uintptr_t)0x3u)
#define YKRT_GC_DESC_MASK (~YKRT_GC_MARK_MASK)

static inline const YkTypeDesc* ykrt_obj_type_desc(const YkObjHeader* hdr) {
    return (hdr != NULL) ? (const YkTypeDesc*)(hdr->desc_and_mark & YKRT_GC_DESC_MASK) : NULL;
}

static inline uint8_t ykrt_obj_mark(const YkObjHeader* hdr) {
    return (hdr != NULL) ? (uint8_t)(hdr->desc_and_mark & YKRT_GC_MARK_MASK) : 0u;
}

static inline void ykrt_obj_set_mark(YkObjHeader* hdr, uint8_t mark) {
    if (hdr != NULL) {
        hdr->desc_and_mark = (hdr->desc_and_mark & YKRT_GC_DESC_MASK) | ((uintptr_t)mark & YKRT_GC_MARK_MASK);
    }
}

void ykrt_gc_destroy_space(YkSpace* space);

#ifdef __cplusplus
}
#endif

#endif
