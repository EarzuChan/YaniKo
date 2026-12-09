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
} YkSpaceModuleSlot;

typedef struct YkUnwindEntry {
    jmp_buf buf;
    struct YkUnwindEntry* prev;
    YkFrame* frame_watermark;
    size_t enter_depth;
    uint32_t native_depth_watermark;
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
    uint32_t owner_thread_id;
    uint32_t enter_depth;
    uint32_t native_depth;
    void* vm_state;
    YkSpaceModuleSlot* modules;
    uint32_t module_cap;
    YkUnwindEntry* unwind_top;

    /* GC 骨架：本空间内存块与分配对象链表 */
    YkGcArena* gc_arenas;
    YkObjHeader* gc_objects;
    YkExplicitRoot* explicit_roots;
    uint32_t explicit_root_count;
    uint32_t explicit_root_cap;
};

void ykrt_gc_destroy_space(YkSpace* space);

#ifdef __cplusplus
}
#endif

#endif
