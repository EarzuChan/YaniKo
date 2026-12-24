#include "core/module_instance.h"
#include "core/hot_swap_txn.h"
#include "core/space_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define YKRT_GC_MIN_THRESHOLD (128u * 1024u)
#define YKRT_GC_SMALL_SLAB_BYTES (32u * 1024u)
#define YKRT_GC_MEDIUM_SLAB_BYTES (64u * 1024u)

_Static_assert(sizeof(YkObjHeader) == 16u, "YkObjHeader must be 16 bytes");
_Static_assert(_Alignof(YkTypeDesc) >= 4u, "YkTypeDesc must be at least 4-byte aligned");
_Static_assert((offsetof(YkGcSlabBlock, data) % 16u) == 0u, "YkGcSlabBlock payload must be 16-byte aligned");

static const uint32_t g_gc_size_classes[YKRT_GC_NUM_SIZE_CLASSES] = {
    16u, 32u, 48u, 64u, 80u, 96u, 112u, 128u, 160u, 192u, 224u, 256u, 320u, 384u, 448u, 512u, 640u, 768u, 1024u, 1536u, 2048u, 3072u, 4096u,
};

static void str_vwrap_to_string(YkSpace* space, uint32_t inst_id, void* args, void* ret) {
    (void)inst_id;
    (void)space;
    const YkString* self = NULL;
    if (args != NULL) {
        memcpy(&self, args, sizeof(self));
    }
    if (ret != NULL) {
        memcpy(ret, &self, sizeof(self));
    }
}

static void str_vwrap_hash_code(YkSpace* space, uint32_t inst_id, void* args, void* ret) {
    (void)inst_id;
    (void)space;
    const YkString* self = NULL;
    if (args != NULL) {
        memcpy(&self, args, sizeof(self));
    }
    int32_t h = yk_string_hash(self);
    if (ret != NULL) {
        memcpy(ret, &h, sizeof(h));
    }
}

static void str_vwrap_equals(YkSpace* space, uint32_t inst_id, void* args, void* ret) {
    (void)inst_id;
    (void)space;
    struct {
        const YkString* self;
        const YkString* other;
    } a = {NULL, NULL};
    if (args != NULL) {
        memcpy(&a, args, sizeof(a));
    }
    uint8_t eq = (uint8_t)(yk_string_equals(a.self, a.other) != 0);
    if (ret != NULL) {
        memcpy(ret, &eq, sizeof(eq));
    }
}

static void str_vwrap_compare_to(YkSpace* space, uint32_t inst_id, void* args, void* ret) {
    (void)inst_id;
    (void)space;
    struct {
        const YkString* self;
        const YkString* other;
    } a = {NULL, NULL};
    if (args != NULL) {
        memcpy(&a, args, sizeof(a));
    }
    int32_t cmp = ykrt_string_cmp(a.self, a.other);
    if (ret != NULL) {
        memcpy(ret, &cmp, sizeof(cmp));
    }
}

static void default_vwrap_to_string(YkSpace* space, uint32_t inst_id, void* args, void* ret) {
    (void)inst_id;
    void* self = NULL;
    if (args != NULL) {
        memcpy(&self, args, sizeof(self));
    }
    YkString* out = yk_default_to_string(space, self);
    if (ret != NULL) {
        memcpy(ret, &out, sizeof(out));
    }
}

static void default_vwrap_hash_code(YkSpace* space, uint32_t inst_id, void* args, void* ret) {
    (void)inst_id;
    void* self = NULL;
    if (args != NULL) {
        memcpy(&self, args, sizeof(self));
    }
    int32_t h = yk_object_identity_hash(space, self);
    if (ret != NULL) {
        memcpy(ret, &h, sizeof(h));
    }
}

static void default_vwrap_equals(YkSpace* space, uint32_t inst_id, void* args, void* ret) {
    (void)inst_id;
    (void)space;
    struct {
        void* self;
        void* other;
    } a = {NULL, NULL};
    if (args != NULL) {
        memcpy(&a, args, sizeof(a));
    }
    uint8_t eq = (uint8_t)(a.self == a.other);
    if (ret != NULL) {
        memcpy(ret, &eq, sizeof(eq));
    }
}

static const YkVMethodEntry g_yk_string_base_vtable[YK_BASE_VTABLE_COUNT] = {
    {str_vwrap_to_string, UINT32_MAX, 0u},
    {str_vwrap_hash_code, UINT32_MAX, 0u},
    {str_vwrap_equals, UINT32_MAX, 0u},
};

static const YkVMethodEntry g_yk_string_comparable_methods[1] = {
    {str_vwrap_compare_to, UINT32_MAX, 0u},
};

static const uint64_t g_yk_string_interface_ids[1] = {
    YKRT_COMPARABLE_ANYREF_TYPE_HASH,
};

static const YkITableEntry g_yk_string_itable[1] = {
    {YKRT_COMPARABLE_ANYREF_TYPE_HASH, 1u, 0u, g_yk_string_comparable_methods},
};

const YkVMethodEntry g_yk_default_base_vtable[YK_BASE_VTABLE_COUNT] = {
    {default_vwrap_to_string, UINT32_MAX, 0u},
    {default_vwrap_hash_code, UINT32_MAX, 0u},
    {default_vwrap_equals, UINT32_MAX, 0u},
};

const YkTypeDesc g_yk_anyref_slot_type_desc = {YK_ANYREF_TYPE_ID, "AnyRef", YK_TYPE_ANYREF, (uint32_t)sizeof(void*), (uint32_t)sizeof(void*), 0u, NULL, 0u, 0u, 0u, NULL, NULL, 0u, NULL, NULL, 0u, NULL, 0u, 0u, 0u, NULL, 0u, NULL, 0ULL};

const YkTypeDesc g_yk_host_closure_env_type_desc = {
    0ULL, "<host_closure_env>", YK_TYPE_HOST_CLOSURE_ENV, (uint32_t)sizeof(YkHostClosureEnv), (uint32_t)sizeof(void*), 0u, NULL, 0u, 0u, 0u, NULL, NULL, 0u, NULL, NULL, 0u, NULL, 0u, 0u, 0u, NULL, 0u, NULL, 0ULL};

static const uint32_t g_yk_callback_handle_ref_offsets[1] = {(uint32_t)offsetof(YkCallbackHandle, closure)};
const YkTypeDesc g_yk_callback_handle_type_desc = {0ULL,
                                                   "<callback_handle>",
                                                   YK_TYPE_CALLBACK_HANDLE,
                                                   (uint32_t)sizeof(void*),
                                                   (uint32_t)sizeof(void*),
                                                   1u,
                                                   g_yk_callback_handle_ref_offsets,
                                                   (uint32_t)sizeof(YkCallbackHandle),
                                                   (uint32_t)sizeof(void*),
                                                   0u,
                                                   NULL,
                                                   g_yk_default_base_vtable,
                                                   0u,
                                                   NULL,
                                                   NULL,
                                                   0u,
                                                   NULL,
                                                   0u,
                                                   0u,
                                                   0u,
                                                   NULL,
                                                   0u,
                                                   NULL,
                                                   0ULL};

static const YkTypeDesc g_yk_opaque_type_desc = {0ULL, "Opaque", YK_TYPE_UNIT, (uint32_t)sizeof(YkObjHeader), (uint32_t)sizeof(void*), 0u, NULL, 0u, 0u, 0u, NULL, NULL, 0u, NULL, NULL, 0u, NULL, 0u, 0u, 0u, NULL, 0u, NULL};
static const YkTypeDesc g_yk_string_type_desc = {YK_STRING_TYPE_ID,
                                                 "String",
                                                 YK_TYPE_STRING,
                                                 (uint32_t)sizeof(void*),
                                                 (uint32_t)sizeof(void*),
                                                 0u,
                                                 NULL,
                                                 0u,
                                                 0u,
                                                 1u,
                                                 g_yk_string_interface_ids,
                                                 g_yk_string_base_vtable,
                                                 1u,
                                                 g_yk_string_itable,
                                                 NULL,
                                                 0u,
                                                 NULL,
                                                 0u,
                                                 0u,
                                                 0u,
                                                 NULL,
                                                 0u,
                                                 NULL};
static const YkTypeDesc g_yk_native_wrapper_type_desc = {YK_NATIVE_HANDLE_TYPE_ID,
                                                         "NativeHandle",
                                                         YK_TYPE_NATIVE_WRAPPER,
                                                         (uint32_t)sizeof(void*),
                                                         (uint32_t)sizeof(void*),
                                                         0u,
                                                         NULL,
                                                         (uint32_t)sizeof(YkNativeHandle),
                                                         (uint32_t)sizeof(void*),
                                                         0u,
                                                         NULL,
                                                         g_yk_default_base_vtable,
                                                         0u,
                                                         NULL,
                                                         NULL,
                                                         0u,
                                                         NULL,
                                                         0u,
                                                         0u,
                                                         0u,
                                                         NULL,
                                                         0u,
                                                         NULL,
                                                         0ULL};
static const uint32_t g_yk_closure_ref_offsets[1] = {(uint32_t)offsetof(YkClosure, env)};
static const YkTypeDesc g_yk_closure_type_desc = {
    YK_CLOSURE_TYPE_ID, "<lambda>", YK_TYPE_CLOSURE, (uint32_t)sizeof(YkClosure), (uint32_t)sizeof(void*), 1u, g_yk_closure_ref_offsets, 0u, 0u, 0u, NULL, g_yk_default_base_vtable, 0u, NULL, NULL, 0u, NULL, 0u, 0u, 0u, NULL, 0u, NULL};

static size_t align_up_size(size_t v, size_t align) {
    return (v + align - 1u) & ~(align - 1u);
}

static int find_size_class(size_t aligned_size, uint32_t* out_cls) {
    for (uint32_t i = 0u; i < YKRT_GC_NUM_SIZE_CLASSES; ++i) {
        if (aligned_size <= (size_t)g_gc_size_classes[i]) {
            *out_cls = i;
            return 1;
        }
    }
    return 0;
}

static size_t slab_alloc_bytes_for_class(uint32_t slot_size, uint32_t slot_count) {
    return offsetof(YkGcSlabBlock, data) + (size_t)slot_count * (size_t)slot_size;
}

static void gc_mark_object(YkSpace* space, void* ptr) {
    if (ptr == NULL) {
        return;
    }
    YkObjHeader* hdr = (YkObjHeader*)ptr;
    if (ykrt_obj_mark(hdr) != 0u) {
        return;
    }
    ykrt_obj_set_mark(hdr, 1u);
    if (space->gc_mark_top >= space->gc_mark_cap) {
        size_t new_cap = (space->gc_mark_cap == 0u) ? 256u : (space->gc_mark_cap * 2u);
        YkObjHeader** grown = (YkObjHeader**)realloc(space->gc_mark_stack, sizeof(YkObjHeader*) * new_cap);
        if (grown == NULL) {
            yk_panic(space, "out of memory expanding GC mark stack");
        }
        space->gc_mark_stack = grown;
        space->gc_mark_cap = new_cap;
    }
    space->gc_mark_stack[space->gc_mark_top++] = hdr;
}

static void gc_root_visitor(void* ctx, void* obj) {
    gc_mark_object((YkSpace*)ctx, obj);
}

static void gc_push_version_work(YkSpace* space, void* vm_version, uint32_t aot_inst_id) {
    if (space->gc_version_top >= space->gc_version_cap) {
        size_t new_cap = (space->gc_version_cap == 0u) ? 16u : (space->gc_version_cap * 2u);
        YkGcVersionWork* grown = (YkGcVersionWork*)realloc(space->gc_version_stack, sizeof(YkGcVersionWork) * new_cap);
        if (grown == NULL) {
            yk_panic(space, "out of memory expanding GC version stack");
        }
        space->gc_version_stack = grown;
        space->gc_version_cap = new_cap;
    }
    space->gc_version_stack[space->gc_version_top].vm_version = vm_version;
    space->gc_version_stack[space->gc_version_top].aot_inst_id = aot_inst_id;
    ++space->gc_version_top;
}

/* 执行版本可达性：本轮首次标记的 AOT 实例追踪其导入目标，首次标记的退役 VM 版本再追踪常量、导入与转发目标 */
static void gc_mark_aot_instance(YkSpace* space, uint32_t inst_id) {
    YkAotModuleInstance* inst = ykrt_aot_instance_at(space, inst_id);
    if (inst == NULL || inst->gc_epoch == space->gc_version_epoch) {
        return;
    }
    inst->gc_epoch = space->gc_version_epoch;
    gc_push_version_work(space, NULL, inst_id);
}

static void gc_mark_vm_version(YkSpace* space, void* version) {
    YkVmVersionHeader* vh = (YkVmVersionHeader*)version;
    if (vh == NULL || vh->gc_epoch == space->gc_version_epoch) {
        return;
    }
    vh->gc_epoch = space->gc_version_epoch;
    if (vh->retired != 0u) {
        gc_push_version_work(space, version, 0u);
    }
}

/* 宿主自建的可空值或内联数组包装节点没有版本归属，沿元素描述符找到模块描述符后保活其执行版本 */
static void gc_mark_desc_versions(YkSpace* space, const YkTypeDesc* td) {
    for (uint32_t depth = 0u; td != NULL && depth < 64u; ++depth) {
        if (td->aot_inst_id != 0u) {
            gc_mark_aot_instance(space, td->aot_inst_id);
            return;
        }
        if (td->vm_module != NULL) {
            gc_mark_vm_version(space, td->vm_module);
            return;
        }
        td = td->elem_desc;
    }
}

static void gc_version_visitor(void* ctx, void* vm_version, uint32_t aot_inst_id) {
    YkSpace* space = (YkSpace*)ctx;
    if (vm_version != NULL) {
        gc_mark_vm_version(space, vm_version);
    }
    if (aot_inst_id != 0u) {
        gc_mark_aot_instance(space, aot_inst_id);
    }
}

static void gc_scan_sub_fields(const void* base, uint32_t sub_count, const YkGcSubField* subs, YkRootVisitFn visitor, void* ctx) {
    if (base == NULL || subs == NULL || sub_count == 0u || visitor == NULL) {
        return;
    }
    for (uint32_t si = 0u; si < sub_count; ++si) {
        const YkGcSubField* sf = &subs[si];
        if (sf->desc == NULL) {
            continue;
        }
        uint32_t count = (sf->count > 0u) ? sf->count : 1u;
        for (uint32_t idx = 0u; idx < count; ++idx) {
            const uint8_t* elem = (const uint8_t*)base + sf->offset + ((size_t)idx * (size_t)sf->stride);
            ykrt_gc_scan_value(elem, sf->desc, visitor, ctx);
        }
    }
}

void ykrt_gc_scan_value(const void* base, const YkTypeDesc* td, YkRootVisitFn visitor, void* ctx) {
    if (base == NULL || td == NULL || visitor == NULL) {
        return;
    }
    switch (td->kind) {
    case YK_TYPE_STRING:
    case YK_TYPE_ANYREF:
    case YK_TYPE_NATIVE_WRAPPER:
    case YK_TYPE_INTERFACE:
    case YK_TYPE_CLASS:
    case YK_TYPE_CLOSURE:
    case YK_TYPE_RAW_ARRAY:
    case YK_TYPE_CALLBACK_HANDLE: {
        void* obj = NULL;
        memcpy(&obj, base, sizeof(void*));
        if (obj != NULL) {
            visitor(ctx, obj);
        }
        break;
    }
    case YK_TYPE_NULLABLE_VALUE: {
        uint8_t has = *((const uint8_t*)base + td->nullable_has_offset);
        if (has != 0u && td->elem_desc != NULL) {
            ykrt_gc_scan_value(base, td->elem_desc, visitor, ctx);
        }
        break;
    }
    case YK_TYPE_ENUM: {
        uint32_t tag = 0u;
        memcpy(&tag, base, sizeof(uint32_t));
        if (tag < td->enum_variant_count && td->enum_variants != NULL) {
            const YkEnumVariantGcDesc* ev = &td->enum_variants[tag];
            for (uint32_t ri = 0u; ri < ev->ref_offset_count; ++ri) {
                void* obj = NULL;
                memcpy(&obj, (const uint8_t*)base + ev->ref_offsets[ri], sizeof(void*));
                if (obj != NULL) {
                    visitor(ctx, obj);
                }
            }
            gc_scan_sub_fields(base, ev->sub_field_count, ev->sub_fields, visitor, ctx);
        }
        break;
    }
    case YK_TYPE_ARRAY: {
        if (td->elem_desc != NULL && td->array_len > 0u && td->elem_stride > 0u) {
            for (uint32_t idx = 0u; idx < td->array_len; ++idx) {
                ykrt_gc_scan_value((const uint8_t*)base + ((size_t)idx * (size_t)td->elem_stride), td->elem_desc, visitor, ctx);
            }
        } else {
            for (uint32_t ri = 0u; ri < td->ref_offset_count; ++ri) {
                void* obj = NULL;
                memcpy(&obj, (const uint8_t*)base + td->ref_offsets[ri], sizeof(void*));
                if (obj != NULL) {
                    visitor(ctx, obj);
                }
            }
            gc_scan_sub_fields(base, td->sub_field_count, td->sub_fields, visitor, ctx);
        }
        break;
    }
    case YK_TYPE_STRUCT: {
        for (uint32_t ri = 0u; ri < td->ref_offset_count; ++ri) {
            void* obj = NULL;
            memcpy(&obj, (const uint8_t*)base + td->ref_offsets[ri], sizeof(void*));
            if (obj != NULL) {
                visitor(ctx, obj);
            }
        }
        gc_scan_sub_fields(base, td->sub_field_count, td->sub_fields, visitor, ctx);
        break;
    }
    default:
        break;
    }
}

static void gc_mark_children(YkSpace* space, const YkObjHeader* hdr) {
    const YkTypeDesc* td = ykrt_obj_type_desc(hdr);
    if (td == NULL) {
        return;
    }
    if (td->aot_inst_id != 0u) {
        gc_mark_aot_instance(space, td->aot_inst_id);
    } else if (td->vm_module != NULL) {
        gc_mark_vm_version(space, td->vm_module);
    }
    if (td->kind == YK_TYPE_CLOSURE) {
        const YkClosure* c = (const YkClosure*)hdr;
        if (c->origin == YK_CLOSURE_ORIGIN_AOT) {
            gc_mark_aot_instance(space, c->aot_inst_id);
        } else if (c->origin == YK_CLOSURE_ORIGIN_VM && c->vm_ctx != NULL) {
            gc_mark_vm_version(space, ((const YkVmClosureCtxHeader*)c->vm_ctx)->version);
        }
    }
    if (td->kind == YK_TYPE_HOST_CLOSURE_ENV) {
        const YkHostClosureEnv* env = (const YkHostClosureEnv*)hdr;
        for (uint32_t idx = 0u; idx < env->captured_ref_count; ++idx) {
            gc_mark_object(space, env->captured_refs[idx]);
        }
        return;
    }
    if (td->kind == YK_TYPE_RAW_ARRAY) {
        const YkRawArray* arr = (const YkRawArray*)hdr;
        if (arr->length > 0u && td->elem_desc != NULL && td->elem_stride > 0u) {
            const uint8_t* data = (const uint8_t*)arr + arr->data_offset;
            for (uint32_t idx = 0u; idx < arr->length; ++idx) {
                ykrt_gc_scan_value(data + ((size_t)idx * (size_t)td->elem_stride), td->elem_desc, gc_root_visitor, space);
            }
        }
        return;
    }
    if (td->ref_offset_count > 0u && td->ref_offsets != NULL) {
        for (uint32_t ri = 0u; ri < td->ref_offset_count; ++ri) {
            void* child = NULL;
            memcpy(&child, (const uint8_t*)hdr + td->ref_offsets[ri], sizeof(void*));
            gc_mark_object(space, child);
        }
    }
    if (td->sub_field_count > 0u && td->sub_fields != NULL) {
        gc_scan_sub_fields((const uint8_t*)hdr, td->sub_field_count, td->sub_fields, gc_root_visitor, space);
    }
}

static void gc_drain_mark_stack(YkSpace* space) {
    for (;;) {
        while (space->gc_mark_top > 0u) {
            const YkObjHeader* hdr = space->gc_mark_stack[--space->gc_mark_top];
            gc_mark_children(space, hdr);
        }
        if (space->gc_version_top == 0u) {
            break;
        }
        YkGcVersionWork w = space->gc_version_stack[--space->gc_version_top];
        if (w.aot_inst_id != 0u) {
            const YkAotModuleInstance* inst = ykrt_aot_instance_at(space, w.aot_inst_id);
            if (inst != NULL) {
                ykrt_aot_instance_trace(inst, gc_version_visitor, space);
            }
        } else if (w.vm_version != NULL) {
            ykrt_trace_retired_vm_version(space, w.vm_version, gc_root_visitor, gc_version_visitor, space);
        }
    }
}

int ykrt_gc_owns_object(const YkSpace* space, const void* ptr) {
    if (space == NULL || ptr == NULL) {
        return 0;
    }
    uintptr_t addr = (uintptr_t)ptr;
    if ((addr & ((uintptr_t)_Alignof(void*) - 1u)) != 0u) {
        return 0;
    }
    for (uint32_t cls = 0u; cls < YKRT_GC_NUM_SIZE_CLASSES; ++cls) {
        const YkGcSlabBlock* lists[2] = {space->gc_partial_slabs[cls], space->gc_full_slabs[cls]};
        for (int li = 0; li < 2; ++li) {
            const YkGcSlabBlock* blk = lists[li];
            while (blk != NULL) {
                uintptr_t base = (uintptr_t)blk->data;
                size_t active_bytes = (size_t)blk->bump_idx * (size_t)blk->slot_size;
                if (addr >= base && addr < base + active_bytes) {
                    if (((addr - base) % (size_t)blk->slot_size) != 0u) {
                        return 0;
                    }
                    const YkObjHeader* hdr = (const YkObjHeader*)ptr;
                    return (hdr->desc_and_mark & YKRT_GC_DESC_MASK) != 0u ? 1 : 0;
                }
                blk = blk->next;
            }
        }
    }
    const YkGcLargeBlock* lg = space->gc_large_blocks;
    while (lg != NULL) {
        if ((const void*)lg->payload == ptr) {
            return (lg->payload->desc_and_mark & YKRT_GC_DESC_MASK) != 0u ? 1 : 0;
        }
        lg = lg->next;
    }
    return 0;
}

/* 一条执行自身持有的根：帧链、活跃原生回调、未完成构造、作用域清理登记与协程入口引用 */
static void gc_mark_exec_roots(YkSpace* space, const YkExecState* exec) {
    /* AOT 与 VM 共用的统一帧链 Shadow Stack（无条件指针槽 + 条件值类型根槽） */
    for (const YkFrame* frame = exec->top_frame; frame != NULL; frame = frame->prev) {
        if (frame->inst_id != 0u) {
            gc_mark_aot_instance(space, frame->inst_id);
        }
        for (uint32_t i = 0u; i < frame->nroots; ++i) {
            gc_mark_object(space, frame->roots[i]);
        }
        if (frame->typed_roots != NULL) {
            for (uint32_t i = 0u; i < frame->ntyped_roots; ++i) {
                ykrt_gc_scan_value(frame->typed_roots[i].ptr, frame->typed_roots[i].desc, gc_root_visitor, space);
            }
        }
    }
    /* 活跃执行中的原生回调仅在 active_calls > 0 期间临时保活句柄与闭包，平时零全局强根 */
    for (const YkActiveCallbackCall* ac = exec->active_callbacks; ac != NULL; ac = ac->prev) {
        gc_mark_object(space, ac->handle);
        gc_mark_object(space, ac->closure);
    }
    for (uint32_t i = 0u; i < exec->ctor_len; ++i) {
        gc_mark_object(space, exec->ctor_stack[i]);
    }
    for (uint32_t i = 0u; i < exec->cleanup_len; ++i) {
        gc_mark_object(space, exec->cleanups[i].ref);
    }
    gc_mark_object(space, exec->entry_ref);
}

static void gc_mark_all_roots(YkSpace* space) {
    /* 1. 当前执行与全部停放执行的根；停放执行的 VM 寄存器、聚合帧与执行版本一并遍历 */
    gc_mark_exec_roots(space, &space->exec);
    for (const YkParkedExec* parked = space->parked_execs; parked != NULL; parked = parked->next) {
        gc_mark_exec_roots(space, &parked->core);
        ykrt_scan_vm_exec_roots(&parked->vm, gc_root_visitor, gc_version_visitor, space);
    }

    /* 2. 遍历活跃 AOT 实例的全局引用偏移、条件全局子字段与 object 单例槽（失败实例的状态已清零，仅按可达性保留） */
    {
        for (uint32_t mi = 0u; mi < space->aot_active_count; ++mi) {
            const YkAotModuleInstance* inst = space->aot_active[mi];
            gc_mark_aot_instance(space, inst->inst_id);
            const YkModuleDesc* desc = inst->desc;
            const uint8_t* globals = (const uint8_t*)inst->globals;
            if (desc != NULL && globals != NULL) {
                if (desc->global_ref_count > 0u && desc->global_ref_offsets != NULL) {
                    for (uint32_t gi = 0u; gi < desc->global_ref_count; ++gi) {
                        void* obj = NULL;
                        memcpy(&obj, globals + desc->global_ref_offsets[gi], sizeof(void*));
                        gc_mark_object(space, obj);
                    }
                }
                if (desc->global_sub_field_count > 0u && desc->global_sub_fields != NULL) {
                    gc_scan_sub_fields(globals, desc->global_sub_field_count, desc->global_sub_fields, gc_root_visitor, space);
                }
            }
            if (desc != NULL && inst->singletons != NULL) {
                for (uint32_t si = 0u; si < desc->singleton_count; ++si) {
                    gc_mark_object(space, inst->singletons[si].instance);
                }
            }
        }
    }

    /* 3. 遍历宿主显式根表、复合值托管根槽与空间级 @Native val 提供项中的 GC 对象引用 */
    for (uint32_t i = 0u; i < space->explicit_root_count; ++i) {
        gc_mark_object(space, space->explicit_roots[i].obj);
    }
    {
        const YkValueRoot* vr = space->value_roots;
        while (vr != NULL) {
            if (vr->gc_desc != NULL && vr->data != NULL) {
                gc_mark_desc_versions(space, vr->gc_desc);
                ykrt_gc_scan_value(vr->data, vr->gc_desc, gc_root_visitor, space);
            }
            vr = vr->next;
        }
    }
    for (uint32_t pi = 0u; pi < space->val_provider_count; ++pi) {
        const YkNativeValProvider* vp = &space->val_providers[pi];
        if (vp->kind == YK_PROVIDE_REF && vp->ref_obj != NULL) {
            gc_mark_object(space, vp->ref_obj);
        } else if (vp->kind == YK_PROVIDE_VALUE && vp->val_bytes != NULL && vp->val_size >= sizeof(void*)) {
            for (size_t off = 0u; off + sizeof(void*) <= vp->val_size; off += _Alignof(void*)) {
                void* cand = NULL;
                memcpy(&cand, vp->val_bytes + off, sizeof(void*));
                if (cand != NULL && ykrt_gc_owns_object(space, cand)) {
                    gc_mark_object(space, cand);
                }
            }
        } else if (vp->kind == YK_PROVIDE_CONSTRUCT && vp->ctor_args != NULL) {
            for (uint32_t ai = 0u; ai < vp->ctor_arg_count; ++ai) {
                const YkStoredHostArg* arg = &vp->ctor_args[ai];
                if (arg->kind == YK_ARG_REF && arg->ref_obj != NULL) {
                    gc_mark_object(space, arg->ref_obj);
                } else if (arg->kind == YK_ARG_VALUE && arg->val_bytes != NULL && arg->val_size >= sizeof(void*)) {
                    for (size_t off = 0u; off + sizeof(void*) <= arg->val_size; off += _Alignof(void*)) {
                        void* cand = NULL;
                        memcpy(&cand, arg->val_bytes + off, sizeof(void*));
                        if (cand != NULL && ykrt_gc_owns_object(space, cand)) {
                            gc_mark_object(space, cand);
                        }
                    }
                }
            }
        }
    }

    /* 3b. 热替换候选期间撤销日志中的存量对象与闭包是临时根，保证失败回滚时写回的仍是原对象 */
    if (space->hot_swap_undo != NULL) {
        for (size_t ui = 0u; ui < space->hot_swap_undo->count; ++ui) {
            gc_mark_object(space, space->hot_swap_undo->entries[ui].obj);
        }
    }

    /* 4. 回调 VM 扫描常量串表、VM 全局变量与活跃寄存器/聚合帧根 */
    ykrt_scan_vm_roots(space, gc_root_visitor, gc_version_visitor, space);
}

int ykrt_gc_reserve_host_cleanup(YkSpace* space) {
    if (space == NULL) {
        return 0;
    }
    uint32_t live_cleanups = space->pending_host_cleanup_count + 1u;
    const YkObjHeader* cur = space->gc_objects;
    while (cur != NULL) {
        const YkTypeDesc* td = ykrt_obj_type_desc(cur);
        if (td != NULL && td->kind == YK_TYPE_HOST_CLOSURE_ENV) {
            const YkHostClosureEnv* env = (const YkHostClosureEnv*)cur;
            if (env->cleanup != NULL) {
                ++live_cleanups;
            }
        }
        cur = cur->gc_next;
    }
    if (live_cleanups <= space->pending_host_cleanup_cap) {
        return 1;
    }
    uint32_t new_cap = (space->pending_host_cleanup_cap == 0u) ? 16u : space->pending_host_cleanup_cap;
    while (new_cap < live_cleanups) {
        new_cap *= 2u;
    }
    YkPendingHostCleanup* grown = (YkPendingHostCleanup*)realloc(space->pending_host_cleanups, sizeof(YkPendingHostCleanup) * (size_t)new_cap);
    if (grown == NULL) {
        return 0;
    }
    space->pending_host_cleanups = grown;
    space->pending_host_cleanup_cap = new_cap;
    return 1;
}

static void gc_enqueue_host_cleanup(YkSpace* space, YkHostCleanupFn cleanup, void* user_data) {
    if (space == NULL || cleanup == NULL) {
        return;
    }
    if (space->pending_host_cleanup_count >= space->pending_host_cleanup_cap) {
        uint32_t new_cap = (space->pending_host_cleanup_cap == 0u) ? 16u : (space->pending_host_cleanup_cap * 2u);
        YkPendingHostCleanup* grown = (YkPendingHostCleanup*)realloc(space->pending_host_cleanups, sizeof(YkPendingHostCleanup) * (size_t)new_cap);
        if (grown == NULL) {
            yk_panic(space, "out of memory queuing host closure cleanup");
        }
        space->pending_host_cleanups = grown;
        space->pending_host_cleanup_cap = new_cap;
    }
    space->pending_host_cleanups[space->pending_host_cleanup_count].cleanup = cleanup;
    space->pending_host_cleanups[space->pending_host_cleanup_count].user_data = user_data;
    ++space->pending_host_cleanup_count;
}

static void gc_run_pending_host_cleanups(YkSpace* space) {
    if (space == NULL || space->pending_host_cleanup_count == 0u) {
        return;
    }
    int prev = space->in_host_cleanup;
    space->in_host_cleanup = 1;
    uint32_t idx = 0u;
    while (idx < space->pending_host_cleanup_count) {
        YkPendingHostCleanup item = space->pending_host_cleanups[idx++];
        if (item.cleanup != NULL) {
            item.cleanup(item.user_data);
        }
    }
    space->pending_host_cleanup_count = 0u;
    space->in_host_cleanup = prev;
}

static void gc_finalize_one_native_wrapper(YkSpace* space, YkNativeWrapper* w) {
    if (w->type_tag != 0ULL) {
        void* nptr = InterlockedExchangePointer(&w->native_ptr, NULL);
        YkFinalizerFn fn = w->finalizer;
        w->finalizer = NULL;
        if (fn != NULL && nptr != NULL) {
            space->in_finalizer = 1;
            fn(nptr);
            space->in_finalizer = 0;
        }
    } else if (w->finalizer != NULL) {
        YkFinalizerFn fn = w->finalizer;
        void* nptr = w->native_ptr;
        w->finalizer = NULL;
        space->in_finalizer = 1;
        fn(nptr);
        space->in_finalizer = 0;
    }
}

static void gc_finalize_dead_wrappers(YkSpace* space) {
    YkObjHeader* cur = space->gc_objects;
    while (cur != NULL) {
        if (ykrt_obj_mark(cur) == 0u) {
            const YkTypeDesc* td = ykrt_obj_type_desc(cur);
            if (td != NULL && td->kind == YK_TYPE_NATIVE_WRAPPER) {
                gc_finalize_one_native_wrapper(space, (YkNativeWrapper*)cur);
            } else if (td != NULL && td->kind == YK_TYPE_HOST_CLOSURE_ENV) {
                YkHostClosureEnv* env = (YkHostClosureEnv*)cur;
                free(env->owned_type_sig);
                env->owned_type_sig = NULL;
                if (env->cleanup != NULL) {
                    gc_enqueue_host_cleanup(space, env->cleanup, env->user_data);
                    env->cleanup = NULL;
                    env->user_data = NULL;
                }
            }
        }
        cur = cur->gc_next;
    }
}

static void gc_sweep_slab_list(YkSpace* space, uint32_t cls, YkGcSlabBlock* list, size_t* io_live_objs, size_t* io_live_bytes, size_t* io_freed_bytes, size_t* io_heap_bytes) {
    YkGcSlabBlock* blk = list;
    while (blk != NULL) {
        YkGcSlabBlock* next = blk->next;
        blk->free_head = NULL;
        blk->prev = NULL;
        blk->next = NULL;

        uint32_t i = blk->bump_idx;
        while (i > 0u) {
            --i;
            uint8_t* slot_ptr = blk->data + ((size_t)i * (size_t)blk->slot_size);
            YkObjHeader* hdr = (YkObjHeader*)slot_ptr;
            if (hdr->desc_and_mark == 0u) {
                YkGcFreeSlot* fs = (YkGcFreeSlot*)slot_ptr;
                fs->zero_tag = 0u;
                fs->next = blk->free_head;
                blk->free_head = fs;
            } else if (ykrt_obj_mark(hdr) != 0u) {
                ykrt_obj_set_mark(hdr, 0u);
                hdr->gc_next = space->gc_objects;
                space->gc_objects = hdr;
                ++(*io_live_objs);
                *io_live_bytes += (size_t)blk->slot_size;
            } else {
                const YkTypeDesc* dead_td = ykrt_obj_type_desc(hdr);
                if (dead_td != NULL && dead_td->kind == YK_TYPE_CALLBACK_HANDLE) {
                    ykrt_callback_sweep_orphan(space, (YkCallbackHandle*)hdr);
                }
                memset(slot_ptr, 0, blk->slot_size);
                YkGcFreeSlot* fs = (YkGcFreeSlot*)slot_ptr;
                fs->zero_tag = 0u;
                fs->next = blk->free_head;
                blk->free_head = fs;
                if (blk->live_count > 0u) {
                    --blk->live_count;
                }
                *io_freed_bytes += (size_t)blk->slot_size;
            }
        }

        if (blk->live_count == 0u) {
            free(blk);
        } else {
            *io_heap_bytes += slab_alloc_bytes_for_class(blk->slot_size, blk->slot_count);
            if (blk->free_head != NULL || blk->bump_idx < blk->slot_count) {
                blk->next = space->gc_partial_slabs[cls];
                if (blk->next != NULL) {
                    blk->next->prev = blk;
                }
                space->gc_partial_slabs[cls] = blk;
            } else {
                blk->next = space->gc_full_slabs[cls];
                if (blk->next != NULL) {
                    blk->next->prev = blk;
                }
                space->gc_full_slabs[cls] = blk;
            }
        }
        blk = next;
    }
}

static void gc_sweep(YkSpace* space) {
    space->gc_objects = NULL;
    size_t new_live_objs = 0u;
    size_t new_live_bytes = 0u;
    size_t freed_bytes = 0u;
    size_t new_heap_bytes = 0u;

    for (uint32_t cls = 0u; cls < YKRT_GC_NUM_SIZE_CLASSES; ++cls) {
        YkGcSlabBlock* partial = space->gc_partial_slabs[cls];
        YkGcSlabBlock* full = space->gc_full_slabs[cls];
        space->gc_partial_slabs[cls] = NULL;
        space->gc_full_slabs[cls] = NULL;
        gc_sweep_slab_list(space, cls, partial, &new_live_objs, &new_live_bytes, &freed_bytes, &new_heap_bytes);
        gc_sweep_slab_list(space, cls, full, &new_live_objs, &new_live_bytes, &freed_bytes, &new_heap_bytes);
    }

    YkGcLargeBlock** link = &space->gc_large_blocks;
    while (*link != NULL) {
        YkGcLargeBlock* lb = *link;
        YkObjHeader* hdr = lb->payload;
        if (ykrt_obj_mark(hdr) != 0u) {
            ykrt_obj_set_mark(hdr, 0u);
            hdr->gc_next = space->gc_objects;
            space->gc_objects = hdr;
            ++new_live_objs;
            new_live_bytes += lb->payload_size;
            new_heap_bytes += lb->alloc_bytes;
            link = &lb->next;
        } else {
            const YkTypeDesc* dead_td = ykrt_obj_type_desc(hdr);
            if (dead_td != NULL && dead_td->kind == YK_TYPE_CALLBACK_HANDLE) {
                ykrt_callback_sweep_orphan(space, (YkCallbackHandle*)hdr);
            }
            freed_bytes += lb->payload_size;
            *link = lb->next;
            free(lb);
        }
    }

    space->gc_live_objects = new_live_objs;
    space->gc_live_bytes = new_live_bytes;
    space->gc_total_freed_bytes += freed_bytes;
    space->gc_heap_blocks_bytes = new_heap_bytes;
    ++space->gc_count;

    size_t next_thresh = new_live_bytes * 2u;
    if (next_thresh < YKRT_GC_MIN_THRESHOLD) {
        next_thresh = YKRT_GC_MIN_THRESHOLD;
    }
    space->gc_threshold_bytes = next_thresh;
}

static void gc_collect_locked(YkSpace* space) {
    space->gc_mark_top = 0u;
    space->gc_version_top = 0u;
    if (++space->gc_version_epoch == 0u) {
        space->gc_version_epoch = 1u;
    }
    gc_mark_all_roots(space);
    gc_drain_mark_stack(space);
    gc_finalize_dead_wrappers(space);
    gc_sweep(space);
    gc_run_pending_host_cleanups(space);
    /* 依赖旧描述符的清扫、Finalizer 与宿主清理全部结束后，才物理释放本轮不可达的退役执行版本；
     * 热替换事务进行中时回滚记录可能引用退役版本的导入槽，物理释放推迟到事务结束后的下一轮收集 */
    if (ykrt_hot_swap_txn_id(space) == 0u) {
        ykrt_release_unmarked_vm_versions(space, space->gc_version_epoch);
        ykrt_aot_instances_release_unmarked(space, space->gc_version_epoch);
    }
}

void ykrt_gc_init_space(YkSpace* space) {
    if (space == NULL) {
        return;
    }
    space->gc_threshold_bytes = YKRT_GC_MIN_THRESHOLD;
    space->native_handle_desc = g_yk_native_wrapper_type_desc;
    char env_buf[16];
    DWORD len = GetEnvironmentVariableA("YK_GC_STRESS", env_buf, (DWORD)sizeof(env_buf));
    if (len > 0u && len < (DWORD)sizeof(env_buf) && strcmp(env_buf, "1") == 0) {
        space->gc_stress = 1;
    }
}

void ykrt_gc_destroy_space(YkSpace* space) {
    if (space == NULL) {
        return;
    }

    /* 兜底注销该空间名下全部剩余的 std.ffi 原生回调蹦床槽 */
    ykrt_callback_destroy_space(space);

    /* 销毁空间前对仍存活的原生包装对象统一执行一次 Finalizer 兜底清理，并在退出 in_finalizer 后执行宿主闭包清理队列 */
    YkObjHeader* cur = space->gc_objects;
    while (cur != NULL) {
        const YkTypeDesc* td = ykrt_obj_type_desc(cur);
        if (td != NULL && td->kind == YK_TYPE_NATIVE_WRAPPER) {
            gc_finalize_one_native_wrapper(space, (YkNativeWrapper*)cur);
        } else if (td != NULL && td->kind == YK_TYPE_HOST_CLOSURE_ENV) {
            YkHostClosureEnv* env = (YkHostClosureEnv*)cur;
            free(env->owned_type_sig);
            env->owned_type_sig = NULL;
            if (env->cleanup != NULL) {
                gc_enqueue_host_cleanup(space, env->cleanup, env->user_data);
                env->cleanup = NULL;
                env->user_data = NULL;
            }
        }
        cur = cur->gc_next;
    }
    gc_run_pending_host_cleanups(space);

    for (uint32_t cls = 0u; cls < YKRT_GC_NUM_SIZE_CLASSES; ++cls) {
        YkGcSlabBlock* b = space->gc_partial_slabs[cls];
        while (b != NULL) {
            YkGcSlabBlock* next = b->next;
            free(b);
            b = next;
        }
        space->gc_partial_slabs[cls] = NULL;

        b = space->gc_full_slabs[cls];
        while (b != NULL) {
            YkGcSlabBlock* next = b->next;
            free(b);
            b = next;
        }
        space->gc_full_slabs[cls] = NULL;
    }

    YkGcLargeBlock* lb = space->gc_large_blocks;
    while (lb != NULL) {
        YkGcLargeBlock* next = lb->next;
        free(lb);
        lb = next;
    }
    space->gc_large_blocks = NULL;
    space->gc_objects = NULL;
    free(space->gc_mark_stack);
    space->gc_mark_stack = NULL;
    space->gc_mark_cap = 0u;
    space->gc_mark_top = 0u;
    free(space->gc_version_stack);
    space->gc_version_stack = NULL;
    space->gc_version_cap = 0u;
    space->gc_version_top = 0u;
    free(space->pending_host_cleanups);
    space->pending_host_cleanups = NULL;
    space->pending_host_cleanup_count = 0u;
    space->pending_host_cleanup_cap = 0u;
    space->gc_live_objects = 0u;
    space->gc_live_bytes = 0u;
    space->gc_heap_blocks_bytes = 0u;
}

/* 空间销毁的最后一步：宿主上下文、带载荷原生绑定与宿主闭包的 cleanup 全部结束后才释放显式根与复合值根，cleanup 中仍可释放先前持有的根 */
void ykrt_gc_destroy_roots(YkSpace* space) {
    if (space == NULL) {
        return;
    }
    while (space->value_roots != NULL) {
        YkValueRoot* vr = space->value_roots;
        space->value_roots = vr->next;
        vr->prev = NULL;
        vr->next = NULL;
        vr->space = NULL;
        ykrt_value_root_free_node(vr);
    }
    free(space->explicit_roots);
    space->explicit_roots = NULL;
    space->explicit_root_count = 0u;
    space->explicit_root_cap = 0u;
}

YkStatus yk_gc_collect(YkSpace* space) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    ykrt_space_enter(space);
    gc_collect_locked(space);
    ykrt_space_leave(space);
    return YK_OK;
}

int yk_gc_step(YkSpace* space, size_t work_budget) {
    (void)work_budget;
    if (space == NULL) {
        return 0;
    }
    if (ykrt_space_check_thread_access(space) != YK_OK) {
        return -1;
    }
    ykrt_space_enter(space);
    int collected = 0;
    if (space->gc_stress || space->gc_live_bytes >= space->gc_threshold_bytes) {
        gc_collect_locked(space);
        collected = 1;
    }
    ykrt_space_leave(space);
    return collected;
}

void yk_gc_stats(const YkSpace* space, YkGcStats* out_stats) {
    if (out_stats == NULL) {
        return;
    }
    memset(out_stats, 0, sizeof(*out_stats));
    if (space == NULL) {
        return;
    }
    out_stats->live_objects = space->gc_live_objects;
    out_stats->live_bytes = space->gc_live_bytes;
    out_stats->total_alloc_bytes = space->gc_total_alloc_bytes;
    out_stats->total_freed_bytes = space->gc_total_freed_bytes;
    out_stats->gc_count = space->gc_count;
    out_stats->threshold_bytes = space->gc_threshold_bytes;
    out_stats->heap_blocks_bytes = space->gc_heap_blocks_bytes;
}

YkStatus yk_space_set_gc_stress(YkSpace* space, int enabled) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    space->gc_stress = (enabled != 0) ? 1 : 0;
    return YK_OK;
}

int yk_space_get_gc_stress(const YkSpace* space) {
    return (space != NULL) ? space->gc_stress : 0;
}

void* yk_alloc(YkSpace* space, const YkTypeDesc* type_desc, size_t size) {
    if (space == NULL) {
        yk_panic(NULL, "cannot allocate GC object without active space");
    }
    if (space->in_finalizer || space->in_host_cleanup) {
        yk_panic(space, "GC allocation is forbidden inside a finalizer");
    }

    size_t min_size = sizeof(YkObjHeader);
    if (size < min_size) {
        size = min_size;
    }
    size_t heap_align = (type_desc != NULL && type_desc->heap_align > 16u) ? (size_t)type_desc->heap_align : 16u;
    if ((heap_align & (heap_align - 1u)) != 0u || heap_align > 4096u) {
        heap_align = 16u;
    }
    if (size > (SIZE_MAX - heap_align)) {
        yk_panic(space, "out of memory allocating GC object");
    }
    size_t aligned = align_up_size(size, 16u);

    if (space->gc_stress || (space->gc_live_bytes + aligned) >= space->gc_threshold_bytes) {
        gc_collect_locked(space);
        if ((space->gc_live_bytes + aligned) >= space->gc_threshold_bytes) {
            size_t bumped = (space->gc_live_bytes + aligned) * 2u;
            if (bumped > space->gc_threshold_bytes) {
                space->gc_threshold_bytes = bumped;
            }
        }
    }

    void* ptr = NULL;
    size_t slot_sz = aligned;
    uint32_t cls = 0u;
    if (heap_align <= 16u && find_size_class(aligned, &cls)) {
        slot_sz = (size_t)g_gc_size_classes[cls];
        YkGcSlabBlock* blk = space->gc_partial_slabs[cls];
        if (blk == NULL) {
            size_t data_cap = (slot_sz <= 1024u) ? YKRT_GC_SMALL_SLAB_BYTES : YKRT_GC_MEDIUM_SLAB_BYTES;
            uint32_t slot_count = (uint32_t)(data_cap / slot_sz);
            size_t alloc_sz = slab_alloc_bytes_for_class((uint32_t)slot_sz, slot_count);
            blk = (YkGcSlabBlock*)malloc(alloc_sz);
            if (blk == NULL) {
                yk_panic(space, "out of memory allocating GC slab block");
            }
            blk->next = NULL;
            blk->prev = NULL;
            blk->free_head = NULL;
            blk->class_idx = cls;
            blk->slot_size = (uint32_t)slot_sz;
            blk->slot_count = slot_count;
            blk->live_count = 0u;
            blk->bump_idx = 0u;
            blk->pad = 0u;
            space->gc_partial_slabs[cls] = blk;
            space->gc_heap_blocks_bytes += alloc_sz;
        }

        if (blk->free_head != NULL) {
            YkGcFreeSlot* fs = blk->free_head;
            blk->free_head = fs->next;
            ptr = (void*)fs;
        } else {
            ptr = blk->data + ((size_t)blk->bump_idx * slot_sz);
            ++blk->bump_idx;
        }
        ++blk->live_count;

        if (blk->free_head == NULL && blk->bump_idx >= blk->slot_count) {
            space->gc_partial_slabs[cls] = blk->next;
            if (blk->next != NULL) {
                blk->next->prev = NULL;
            }
            blk->prev = NULL;
            blk->next = space->gc_full_slabs[cls];
            if (blk->next != NULL) {
                blk->next->prev = blk;
            }
            space->gc_full_slabs[cls] = blk;
        }
    } else {
        size_t header_padded = align_up_size(sizeof(YkGcLargeBlock), 16u);
        size_t align_slack = (heap_align > 16u) ? (heap_align - 1u) : 0u;
        if (aligned > (SIZE_MAX - header_padded - align_slack)) {
            yk_panic(space, "out of memory allocating GC large object");
        }
        size_t alloc_sz = header_padded + align_slack + aligned;
        YkGcLargeBlock* lb = (YkGcLargeBlock*)malloc(alloc_sz);
        if (lb == NULL) {
            yk_panic(space, "out of memory allocating GC large object");
        }
        uintptr_t base_addr = (uintptr_t)lb + header_padded;
        uintptr_t aligned_addr = (heap_align > 16u) ? ((base_addr + (uintptr_t)(heap_align - 1u)) & ~(uintptr_t)(heap_align - 1u)) : base_addr;
        ptr = (void*)aligned_addr;
        lb->payload_size = aligned;
        lb->alloc_bytes = alloc_sz;
        lb->payload = (YkObjHeader*)ptr;
        lb->next = space->gc_large_blocks;
        space->gc_large_blocks = lb;
        space->gc_heap_blocks_bytes += alloc_sz;
    }

    memset(ptr, 0, slot_sz);

    const YkTypeDesc* desc = (type_desc != NULL) ? type_desc : &g_yk_opaque_type_desc;
    YkObjHeader* hdr = (YkObjHeader*)ptr;
    hdr->desc_and_mark = ((uintptr_t)desc) & YKRT_GC_DESC_MASK;
    hdr->gc_next = space->gc_objects;
    space->gc_objects = hdr;
    ykrt_txn_born_note_alloc(space, hdr, desc);
    ++space->gc_live_objects;
    space->gc_live_bytes += slot_sz;
    space->gc_total_alloc_bytes += slot_sz;
    return ptr;
}

YkNativeWrapper* yk_native_wrapper_new(YkSpace* space, void* native_ptr, YkFinalizerFn finalizer) {
    YkNativeWrapper* w = (YkNativeWrapper*)yk_alloc(space, &space->native_handle_desc, sizeof(YkNativeWrapper));
    w->id_hash = 0u;
    w->type_tag = 0ULL;
    w->native_ptr = native_ptr;
    w->finalizer = finalizer;
    return w;
}

void* yk_native_wrapper_ptr(const YkNativeWrapper* wrapper) {
    return (wrapper != NULL) ? InterlockedCompareExchangePointer((void* volatile*)&wrapper->native_ptr, NULL, NULL) : NULL;
}

YkNativeHandle* yk_native_handle_new(YkSpace* space, uint64_t type_tag, void* native_ptr, YkFinalizerFn finalizer) {
    if (space == NULL || ykrt_space_check_thread_access(space) != YK_OK) {
        return NULL;
    }
    if (type_tag == 0ULL) {
        ykrt_space_set_error(space, "yk_native_handle_new requires a non-zero type_tag");
        return NULL;
    }
    YkNativeHandle* h = (YkNativeHandle*)yk_alloc(space, &space->native_handle_desc, sizeof(YkNativeHandle));
    h->id_hash = 0u;
    h->type_tag = type_tag;
    h->native_ptr = native_ptr;
    h->finalizer = (native_ptr != NULL) ? finalizer : NULL;
    return h;
}

/* 对象级 NativeHandle 入口：先过门禁，再核对句柄由该空间创建且类型标识一致 */
static YkStatus native_handle_access(YkSpace* space, const YkNativeHandle* handle, uint64_t expected_type_tag, int check_tag, void** out_ptr) {
    if (out_ptr != NULL) {
        *out_ptr = NULL;
    }
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (handle == NULL || out_ptr == NULL || (check_tag && expected_type_tag == 0ULL)) {
        ykrt_space_set_error(space, "invalid arguments for NativeHandle access");
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_obj_type_desc(&handle->header) != &space->native_handle_desc) {
        ykrt_space_set_error(space, "NativeHandle does not belong to this space");
        return YK_ERR_INVALID_ARG;
    }
    if (check_tag && handle->type_tag != expected_type_tag) {
        ykrt_space_set_error(space, "NativeHandle type tag mismatch");
        return YK_ERR_INVALID_ARG;
    }
    return YK_OK;
}

YkStatus yk_native_handle_get(YkSpace* space, const YkNativeHandle* handle, uint64_t expected_type_tag, void** out_native_ptr) {
    YkStatus st = native_handle_access(space, handle, expected_type_tag, 1, out_native_ptr);
    if (st == YK_OK) {
        *out_native_ptr = InterlockedCompareExchangePointer((void* volatile*)&handle->native_ptr, NULL, NULL);
    }
    return st;
}

YkStatus yk_native_handle_take(YkSpace* space, YkNativeHandle* handle, uint64_t expected_type_tag, void** out_native_ptr) {
    YkStatus st = native_handle_access(space, handle, expected_type_tag, 1, out_native_ptr);
    if (st == YK_OK) {
        void* ptr = InterlockedExchangePointer(&handle->native_ptr, NULL);
        if (ptr != NULL) {
            handle->finalizer = NULL;
        }
        *out_native_ptr = ptr;
    }
    return st;
}

YkStatus yk_native_handle_tag(YkSpace* space, const YkNativeHandle* handle, uint64_t* out_type_tag) {
    if (out_type_tag != NULL) {
        *out_type_tag = 0ULL;
    }
    void* unused = NULL;
    YkStatus st = native_handle_access(space, handle, 0ULL, 0, out_type_tag != NULL ? &unused : NULL);
    if (st == YK_OK) {
        *out_type_tag = handle->type_tag;
    }
    return st;
}

static YkClosure* closure_new_with_origin(YkSpace* space, uint32_t origin, uint32_t aot_inst_id, YkClosureEntryFn entry, void* env, void* vm_ctx, uint32_t param_count, const char* type_sig) {
    YkClosure* c = (YkClosure*)yk_alloc(space, &g_yk_closure_type_desc, sizeof(YkClosure));
    c->id_hash = 0u;
    c->param_count = param_count;
    c->entry = entry;
    c->env = env;
    c->vm_ctx = vm_ctx;
    c->type_sig = type_sig;
    c->origin = origin;
    c->aot_inst_id = aot_inst_id;
    return c;
}

YkClosure* yk_closure_new(YkSpace* space, YkClosureEntryFn entry, void* env, uint32_t param_count, const char* type_sig) {
    return closure_new_with_origin(space, YK_CLOSURE_ORIGIN_HOST, 0u, entry, env, NULL, param_count, type_sig);
}

YkClosure* yk_aot_closure_new(YkSpace* space, uint32_t inst_id, YkClosureEntryFn entry, void* env, uint32_t param_count, const char* type_sig) {
    return closure_new_with_origin(space, YK_CLOSURE_ORIGIN_AOT, inst_id, entry, env, (void*)(uintptr_t)inst_id, param_count, type_sig);
}

YkClosure* ykrt_vm_closure_new(YkSpace* space, void* env, void* vm_ctx, uint32_t param_count, const char* type_sig) {
    return closure_new_with_origin(space, YK_CLOSURE_ORIGIN_VM, 0u, ykrt_vm_closure_trampoline, env, vm_ctx, param_count, type_sig);
}

int32_t yk_object_identity_hash(YkSpace* space, void* obj) {
    if (obj == NULL) {
        return 0;
    }
    const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
    if (td != NULL && td->kind == YK_TYPE_STRING) {
        return yk_string_hash((const YkString*)obj);
    }
    uint32_t h = 0u;
    if (td != NULL && (td->kind == YK_TYPE_CLASS || td->kind == YK_TYPE_CLOSURE || td->kind == YK_TYPE_NATIVE_WRAPPER)) {
        memcpy(&h, (const uint8_t*)obj + sizeof(YkObjHeader), sizeof(uint32_t));
    }
    uint32_t born = h & YKRT_OBJ_ID_TXN_BORN;
    h &= YKRT_OBJ_ID_HASH_MASK;
    if (h == 0u) {
        uint64_t z = 0ULL;
        if (space != NULL) {
            z = (space->identity_rng_state += 0x9E3779B97F4A7C15ULL);
        } else {
            z = 0x9E3779B97F4A7C15ULL;
        }
        z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27u)) * 0x94D049BB133111EBULL;
        z = z ^ (z >> 31u);
        h = (uint32_t)(z & 0x7FFFFFFFu);
        if (h == 0u) {
            h = 1u;
        }
        if (td != NULL && (td->kind == YK_TYPE_CLASS || td->kind == YK_TYPE_CLOSURE || td->kind == YK_TYPE_NATIVE_WRAPPER)) {
            uint32_t word = h | born;
            memcpy((uint8_t*)obj + sizeof(YkObjHeader), &word, sizeof(uint32_t));
        }
    }
    return (int32_t)h;
}

YkString* yk_default_to_string(YkSpace* space, void* obj) {
    if (obj == NULL) {
        return yk_string_new(space, "null", 4u);
    }
    const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
    if (td != NULL && td->kind == YK_TYPE_STRING) {
        return (YkString*)obj;
    }
    const char* name = (td != NULL && td->name != NULL) ? td->name : "Object";
    uint32_t h = (uint32_t)yk_object_identity_hash(space, obj);
    char buf[256];
    size_t name_len = strlen(name);
    if (name_len < 240u) {
        int n = snprintf(buf, sizeof(buf), "%s@%x", name, h);
        return yk_string_new(space, buf, (uint32_t)(n > 0 ? n : 0));
    }
    size_t cap = name_len + 16u;
    char* big = (char*)malloc(cap);
    if (big == NULL) {
        yk_panic(space, "out of memory formatting object toString");
    }
    int n = snprintf(big, cap, "%s@%x", name, h);
    YkString* res = yk_string_new(space, big, (uint32_t)(n > 0 ? n : 0));
    free(big);
    return res;
}

int32_t yk_is_instance(const void* obj, uint64_t target_type_id) {
    if (obj == NULL) {
        return 0;
    }
    if (target_type_id == YK_ANYREF_TYPE_ID) {
        return 1;
    }
    const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
    if (td == NULL) {
        return 0;
    }
    if (td->type_id == target_type_id) {
        return 1;
    }
    for (uint32_t i = 0u; i < td->interface_count; ++i) {
        if (td->interface_ids[i] == target_type_id) {
            return 1;
        }
    }
    return 0;
}

void* yk_check_cast(YkSpace* space, void* obj, uint64_t target_type_id, const char* target_type_name) {
    const char* target = (target_type_name != NULL) ? target_type_name : "<type>";
    if (obj == NULL) {
        yk_panic_cast(space, "null", target);
    }
    if (!yk_is_instance(obj, target_type_id)) {
        const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
        const char* actual = (td != NULL && td->name != NULL) ? td->name : "Object";
        yk_panic_cast(space, actual, target);
    }
    return obj;
}

void* yk_check_cast_nullable(YkSpace* space, void* obj, uint64_t target_type_id, const char* target_type_name) {
    if (obj == NULL) {
        return NULL;
    }
    if (!yk_is_instance(obj, target_type_id)) {
        const char* target = (target_type_name != NULL) ? target_type_name : "<type>";
        const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
        const char* actual = (td != NULL && td->name != NULL) ? td->name : "Object";
        yk_panic_cast(space, actual, target);
    }
    return obj;
}

int32_t yk_is_instance_witness(const void* obj, YkTypeWitness witness, uint8_t site_nullable) {
    uint8_t allow_null = (uint8_t)((witness.allows_null != 0u || site_nullable != 0u) ? 1u : 0u);
    if (obj == NULL) {
        return allow_null != 0u ? 1 : 0;
    }
    return yk_is_instance(obj, witness.target_type_id);
}

void* yk_check_cast_witness(YkSpace* space, void* obj, YkTypeWitness witness, uint8_t site_nullable) {
    uint8_t allow_null = (uint8_t)((witness.allows_null != 0u || site_nullable != 0u) ? 1u : 0u);
    const char* base_name = (witness.base_type_name != NULL) ? witness.base_type_name : "<type>";
    if (obj == NULL) {
        if (allow_null != 0u) {
            return NULL;
        }
        yk_panic_cast(space, "null", base_name);
    }
    if (!yk_is_instance(obj, witness.target_type_id)) {
        const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
        const char* actual = (td != NULL && td->name != NULL) ? td->name : "Object";
        if (allow_null != 0u) {
            char target_buf[480];
            snprintf(target_buf, sizeof(target_buf), "%s?", base_name);
            yk_panic_cast(space, actual, target_buf);
        }
        yk_panic_cast(space, actual, base_name);
    }
    return obj;
}

void* yk_try_cast_witness(const void* obj, YkTypeWitness witness) {
    if (obj == NULL) {
        return NULL;
    }
    return yk_is_instance(obj, witness.target_type_id) != 0 ? (void*)obj : NULL;
}

const YkVMethodEntry* yk_itable_lookup(const YkObjHeader* obj, uint64_t iface_id, uint32_t slot_idx) {
    if (obj == NULL) {
        return NULL;
    }
    const YkTypeDesc* td = ykrt_obj_type_desc(obj);
    if (td == NULL || td->itable == NULL) {
        return NULL;
    }
    for (uint32_t i = 0u; i < td->itable_count; ++i) {
        if (td->itable[i].iface_id == iface_id) {
            if (slot_idx < td->itable[i].method_count && td->itable[i].methods != NULL) {
                return &td->itable[i].methods[slot_idx];
            }
            return NULL;
        }
    }
    return NULL;
}

void yk_vcall(YkSpace* space, void* obj, uint64_t iface_id, uint32_t slot_idx, void* args, void* ret) {
    if (obj == NULL) {
        yk_panic(space, "missing virtual dispatch target");
    }
    const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
    const YkVMethodEntry* entry = yk_itable_lookup((const YkObjHeader*)obj, iface_id, slot_idx);
    if (entry == NULL) {
        yk_panic(space, "missing virtual dispatch target");
    }
    if (entry->aot_fn != NULL) {
        entry->aot_fn(space, td->aot_inst_id, args, ret);
    } else if (entry->vm_func_idx != UINT32_MAX && td != NULL && td->vm_module != NULL) {
        ykrt_call_vm_vmethod(space, td->vm_module, entry->vm_func_idx, args, ret);
    } else {
        yk_panic(space, "missing virtual dispatch target");
    }
}

YkString* yk_any_to_string(YkSpace* space, void* obj) {
    if (obj == NULL) {
        return yk_string_new(space, "null", 4u);
    }
    const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
    if (td != NULL && td->base_vtable != NULL) {
        const YkVMethodEntry* entry = &td->base_vtable[YK_BASE_VSLOT_TO_STRING];
        if (entry->aot_fn != NULL) {
            YkString* out = NULL;
            entry->aot_fn(space, td->aot_inst_id, &obj, &out);
            return out;
        }
        if (entry->vm_func_idx != UINT32_MAX && td->vm_module != NULL) {
            YkString* out = NULL;
            ykrt_call_vm_vmethod(space, td->vm_module, entry->vm_func_idx, &obj, &out);
            return out;
        }
    }
    return yk_default_to_string(space, obj);
}

int32_t yk_any_hash_code(YkSpace* space, void* obj) {
    if (obj == NULL) {
        return 0;
    }
    const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
    if (td != NULL && td->base_vtable != NULL) {
        const YkVMethodEntry* entry = &td->base_vtable[YK_BASE_VSLOT_HASH_CODE];
        if (entry->aot_fn != NULL) {
            int32_t out = 0;
            entry->aot_fn(space, td->aot_inst_id, &obj, &out);
            return out;
        }
        if (entry->vm_func_idx != UINT32_MAX && td->vm_module != NULL) {
            int32_t out = 0;
            ykrt_call_vm_vmethod(space, td->vm_module, entry->vm_func_idx, &obj, &out);
            return out;
        }
    }
    return yk_object_identity_hash(space, obj);
}

uint8_t yk_any_equals(YkSpace* space, void* a, void* b) {
    if (a == NULL || b == NULL) {
        return (uint8_t)(a == b);
    }
    const YkTypeDesc* ta = ykrt_obj_type_desc((const YkObjHeader*)a);
    const YkTypeDesc* tb = ykrt_obj_type_desc((const YkObjHeader*)b);
    if (ta == NULL || tb == NULL || ta->type_id != tb->type_id || ta->equality_key != tb->equality_key) {
        return 0u;
    }
    if (ta->base_vtable != NULL) {
        const YkVMethodEntry* entry = &ta->base_vtable[YK_BASE_VSLOT_EQUALS];
        struct {
            void* a;
            void* b;
        } args = {a, b};
        if (entry->aot_fn != NULL) {
            uint8_t out = 0u;
            entry->aot_fn(space, ta->aot_inst_id, &args, &out);
            return out;
        }
        if (entry->vm_func_idx != UINT32_MAX && ta->vm_module != NULL) {
            uint8_t out = 0u;
            ykrt_call_vm_vmethod(space, ta->vm_module, entry->vm_func_idx, &args, &out);
            return out;
        }
    }
    return (uint8_t)(a == b);
}

YkStatus yk_root_add(YkSpace* space, void* obj) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (obj == NULL) {
        ykrt_space_set_error(space, "explicit root object cannot be null");
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0; i < space->explicit_root_count; ++i) {
        if (space->explicit_roots[i].obj == obj) {
            ++space->explicit_roots[i].ref_count;
            return YK_OK;
        }
    }
    if (!ykrt_gc_owns_object(space, obj)) {
        ykrt_space_set_error(space, "explicit root object does not belong to this space");
        return YK_ERR_INVALID_ARG;
    }
    if (space->explicit_root_count >= space->explicit_root_cap) {
        uint32_t new_cap = (space->explicit_root_cap == 0) ? 16u : (space->explicit_root_cap * 2u);
        YkExplicitRoot* grown = (YkExplicitRoot*)realloc(space->explicit_roots, sizeof(YkExplicitRoot) * new_cap);
        if (grown == NULL) {
            ykrt_space_set_error(space, "out of memory growing explicit root table");
            return YK_ERR_OOM;
        }
        space->explicit_roots = grown;
        space->explicit_root_cap = new_cap;
    }
    space->explicit_roots[space->explicit_root_count].obj = obj;
    space->explicit_roots[space->explicit_root_count].ref_count = 1u;
    ++space->explicit_root_count;
    return YK_OK;
}

YkStatus yk_root_remove(YkSpace* space, void* obj) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YkStatus gst = ykrt_space_check_release_access(space);
    if (gst != YK_OK) {
        return gst;
    }
    if (obj == NULL) {
        ykrt_space_set_error(space, "explicit root object cannot be null");
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0; i < space->explicit_root_count; ++i) {
        if (space->explicit_roots[i].obj == obj) {
            if (space->explicit_roots[i].ref_count > 1u) {
                --space->explicit_roots[i].ref_count;
            } else {
                space->explicit_roots[i] = space->explicit_roots[space->explicit_root_count - 1u];
                --space->explicit_root_count;
            }
            return YK_OK;
        }
    }
    if (!ykrt_gc_owns_object(space, obj)) {
        ykrt_space_set_error(space, "explicit root object does not belong to this space");
        return YK_ERR_INVALID_ARG;
    }
    return YK_ERR_NOT_FOUND;
}

static uint32_t utf8_step(const uint8_t* bytes, uint32_t len, uint32_t pos, int* out_valid) {
    uint8_t b0 = bytes[pos];
    if (b0 <= 0x7Fu) {
        *out_valid = 1;
        return 1u;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if (pos + 1u < len) {
            uint8_t b1 = bytes[pos + 1u];
            if (b1 >= 0x80u && b1 <= 0xBFu) {
                *out_valid = 1;
                return 2u;
            }
        }
        *out_valid = 0;
        return 1u;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu) {
        if (pos + 1u < len) {
            uint8_t b1 = bytes[pos + 1u];
            int b1_ok = (b0 == 0xE0u) ? (b1 >= 0xA0u && b1 <= 0xBFu) : ((b0 == 0xEDu) ? (b1 >= 0x80u && b1 <= 0x9Fu) : (b1 >= 0x80u && b1 <= 0xBFu));
            if (b1_ok) {
                if (pos + 2u < len) {
                    uint8_t b2 = bytes[pos + 2u];
                    if (b2 >= 0x80u && b2 <= 0xBFu) {
                        *out_valid = 1;
                        return 3u;
                    }
                }
                *out_valid = 0;
                return 2u;
            }
        }
        *out_valid = 0;
        return 1u;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u) {
        if (pos + 1u < len) {
            uint8_t b1 = bytes[pos + 1u];
            int b1_ok = (b0 == 0xF0u) ? (b1 >= 0x90u && b1 <= 0xBFu) : ((b0 == 0xF4u) ? (b1 >= 0x80u && b1 <= 0x8Fu) : (b1 >= 0x80u && b1 <= 0xBFu));
            if (b1_ok) {
                if (pos + 2u < len) {
                    uint8_t b2 = bytes[pos + 2u];
                    if (b2 >= 0x80u && b2 <= 0xBFu) {
                        if (pos + 3u < len) {
                            uint8_t b3 = bytes[pos + 3u];
                            if (b3 >= 0x80u && b3 <= 0xBFu) {
                                *out_valid = 1;
                                return 4u;
                            }
                        }
                        *out_valid = 0;
                        return 3u;
                    }
                }
                *out_valid = 0;
                return 2u;
            }
        }
        *out_valid = 0;
        return 1u;
    }
    *out_valid = 0;
    return 1u;
}

YkString* yk_string_new(YkSpace* space, const char* utf8, uint32_t byte_len) {
    if (space == NULL) {
        yk_panic(NULL, "cannot create String without active space");
    }
    if (ykrt_space_check_thread_access(space) != YK_OK) {
        return NULL;
    }
    if (utf8 == NULL || byte_len == 0) {
        YkString* empty = (YkString*)yk_alloc(space, &g_yk_string_type_desc, offsetof(YkString, data) + 1u);
        empty->byte_len = 0;
        empty->data[0] = '\0';
        return empty;
    }

    const uint8_t* src = (const uint8_t*)utf8;
    const uint64_t max_str_bytes = (uint64_t)UINT32_MAX - (uint64_t)offsetof(YkString, data) - 1ULL;
    uint64_t out_len64 = 0ULL;
    int all_valid = 1;
    uint32_t pos = 0;
    while (pos < byte_len) {
        int valid = 0;
        uint32_t step = utf8_step(src, byte_len, pos, &valid);
        uint64_t add_len = valid ? (uint64_t)step : 3ULL; /* U+FFFD (EF BF BD) */
        if (add_len > max_str_bytes - out_len64) {
            yk_panic(space, "out of memory");
        }
        out_len64 += add_len;
        if (!valid) {
            all_valid = 0;
        }
        pos += step;
    }
    uint32_t out_len = (uint32_t)out_len64;

    YkString* str = (YkString*)yk_alloc(space, &g_yk_string_type_desc, offsetof(YkString, data) + (size_t)out_len + 1u);
    str->byte_len = out_len;
    if (all_valid) {
        memcpy(str->data, src, byte_len);
    } else {
        uint32_t w = 0;
        pos = 0;
        while (pos < byte_len) {
            int valid = 0;
            uint32_t step = utf8_step(src, byte_len, pos, &valid);
            if (valid) {
                memcpy(str->data + w, src + pos, step);
                w += step;
            } else {
                str->data[w++] = (char)0xEFu;
                str->data[w++] = (char)0xBFu;
                str->data[w++] = (char)0xBDu;
            }
            pos += step;
        }
    }
    str->data[out_len] = '\0';
    return str;
}

YkString* yk_string_from_cstr(YkSpace* space, const char* cstr) {
    if (cstr == NULL) {
        return yk_string_new(space, "", 0u);
    }
    size_t len = strlen(cstr);
    if (len > (size_t)(UINT32_MAX - (uint32_t)offsetof(YkString, data) - 1u)) {
        yk_panic(space, "out of memory");
    }
    return yk_string_new(space, cstr, (uint32_t)len);
}

const char* yk_string_data(const YkString* str) {
    return (str != NULL) ? str->data : "";
}

uint32_t yk_string_len(const YkString* str) {
    return (str != NULL) ? str->byte_len : 0u;
}

YkString* yk_string_concat(YkSpace* space, const YkString* a, const YkString* b) {
    uint32_t alen = (a != NULL) ? a->byte_len : 0u;
    uint32_t blen = (b != NULL) ? b->byte_len : 0u;
    uint64_t total64 = (uint64_t)alen + (uint64_t)blen;
    const uint64_t max_str_bytes = (uint64_t)UINT32_MAX - (uint64_t)offsetof(YkString, data) - 1ULL;
    if (total64 > max_str_bytes) {
        yk_panic(space, "out of memory");
    }
    uint32_t total = (uint32_t)total64;
    YkString* out = (YkString*)yk_alloc(space, &g_yk_string_type_desc, offsetof(YkString, data) + (size_t)total + 1u);
    out->byte_len = total;
    if (alen > 0) {
        memcpy(out->data, a->data, alen);
    }
    if (blen > 0) {
        memcpy(out->data + alen, b->data, blen);
    }
    out->data[total] = '\0';
    return out;
}

int32_t yk_string_equals(const YkString* a, const YkString* b) {
    if (a == b) {
        return 1;
    }
    if (a == NULL || b == NULL) {
        return 0;
    }
    if (a->byte_len != b->byte_len) {
        return 0;
    }
    if (a->byte_len == 0) {
        return 1;
    }
    return memcmp(a->data, b->data, a->byte_len) == 0 ? 1 : 0;
}

int32_t ykrt_string_cmp(const YkString* a, const YkString* b) {
    if (a == b) {
        return 0;
    }
    uint32_t alen = (a != NULL) ? a->byte_len : 0u;
    uint32_t blen = (b != NULL) ? b->byte_len : 0u;
    uint32_t minlen = (alen < blen) ? alen : blen;
    if (minlen > 0u) {
        int r = memcmp(a->data, b->data, (size_t)minlen);
        if (r != 0) {
            return (r < 0) ? -1 : 1;
        }
    }
    if (alen < blen) {
        return -1;
    }
    if (alen > blen) {
        return 1;
    }
    return 0;
}

int32_t yk_string_hash(const YkString* str) {
    if (str == NULL) {
        return 0;
    }
    uint32_t h = 0;
    for (uint32_t i = 0; i < str->byte_len; ++i) {
        h = h * 31u + (uint32_t)(uint8_t)str->data[i];
    }
    return (int32_t)h;
}

int32_t yk_string_decode_next(const YkString* str, uint32_t* cursor, uint32_t* out_codepoint) {
    if (str == NULL || cursor == NULL || out_codepoint == NULL || *cursor >= str->byte_len) {
        return 0;
    }
    const uint8_t* p = (const uint8_t*)str->data + *cursor;
    uint32_t avail = str->byte_len - *cursor;
    uint8_t b0 = p[0];
    if (b0 <= 0x7Fu) {
        *out_codepoint = (uint32_t)b0;
        *cursor += 1u;
        return 1;
    }
    if (b0 <= 0xDFu && avail >= 2u) {
        *out_codepoint = (((uint32_t)(b0 & 0x1Fu)) << 6u) | (uint32_t)(p[1] & 0x3Fu);
        *cursor += 2u;
        return 1;
    }
    if (b0 <= 0xEFu && avail >= 3u) {
        *out_codepoint = (((uint32_t)(b0 & 0x0Fu)) << 12u) | (((uint32_t)(p[1] & 0x3Fu)) << 6u) | (uint32_t)(p[2] & 0x3Fu);
        *cursor += 3u;
        return 1;
    }
    if (avail >= 4u) {
        *out_codepoint = (((uint32_t)(b0 & 0x07u)) << 18u) | (((uint32_t)(p[1] & 0x3Fu)) << 12u) | (((uint32_t)(p[2] & 0x3Fu)) << 6u) | (uint32_t)(p[3] & 0x3Fu);
        *cursor += 4u;
        return 1;
    }
    *out_codepoint = 0xFFFDu;
    *cursor = str->byte_len;
    return 1;
}

static int is_ascii_ws(char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\v' || ch == '\f';
}

typedef struct YkStrLineSlice {
    uint32_t start;
    uint32_t len;
    int is_blank;
    uint32_t indent;
} YkStrLineSlice;

YkString* yk_string_trim_indent(YkSpace* space, const YkString* str) {
    if (str == NULL || str->byte_len == 0) {
        return yk_string_new(space, "", 0u);
    }

    const char* s = str->data;
    uint32_t n = str->byte_len;
    uint32_t line_cap = 16u;
    uint32_t line_count = 0;
    YkStrLineSlice* lines = (YkStrLineSlice*)malloc(sizeof(YkStrLineSlice) * line_cap);
    if (lines == NULL) {
        yk_panic(space, "out of memory trimming string indent");
    }

    uint32_t line_start = 0;
    for (uint32_t i = 0; i <= n; ++i) {
        if (i == n || s[i] == '\n') {
            uint32_t line_end = i;
            if (line_end > line_start && s[line_end - 1u] == '\r') {
                --line_end;
            }
            uint32_t llen = line_end - line_start;
            uint32_t indent = 0;
            while (indent < llen && is_ascii_ws(s[line_start + indent])) {
                ++indent;
            }
            if (line_count >= line_cap) {
                line_cap *= 2u;
                YkStrLineSlice* grown = (YkStrLineSlice*)realloc(lines, sizeof(YkStrLineSlice) * line_cap);
                if (grown == NULL) {
                    free(lines);
                    yk_panic(space, "out of memory trimming string indent");
                }
                lines = grown;
            }
            lines[line_count].start = line_start;
            lines[line_count].len = llen;
            lines[line_count].is_blank = (indent == llen) ? 1 : 0;
            lines[line_count].indent = indent;
            ++line_count;
            line_start = i + 1u;
        }
    }

    uint32_t first = 0;
    uint32_t last = line_count;
    if (first < last && lines[first].is_blank) {
        ++first;
    }
    if (first < last && lines[last - 1u].is_blank) {
        --last;
    }
    if (first >= last) {
        free(lines);
        return yk_string_new(space, "", 0u);
    }

    uint32_t min_indent = UINT32_MAX;
    for (uint32_t i = first; i < last; ++i) {
        if (!lines[i].is_blank && lines[i].indent < min_indent) {
            min_indent = lines[i].indent;
        }
    }
    if (min_indent == UINT32_MAX) {
        min_indent = 0;
    }

    uint32_t out_len = 0;
    for (uint32_t i = first; i < last; ++i) {
        if (i > first) {
            out_len += 1u;
        }
        if (lines[i].len > min_indent) {
            out_len += (lines[i].len - min_indent);
        }
    }

    YkString* out = (YkString*)yk_alloc(space, &g_yk_string_type_desc, offsetof(YkString, data) + (size_t)out_len + 1u);
    out->byte_len = out_len;
    uint32_t w = 0;
    for (uint32_t i = first; i < last; ++i) {
        if (i > first) {
            out->data[w++] = '\n';
        }
        if (lines[i].len > min_indent) {
            uint32_t copy_len = lines[i].len - min_indent;
            memcpy(out->data + w, s + lines[i].start + min_indent, copy_len);
            w += copy_len;
        }
    }
    out->data[out_len] = '\0';
    free(lines);
    return out;
}

static int is_valid_unicode_scalar(int64_t code) {
    if (code < 0 || code > 0x10FFFFLL) {
        return 0;
    }
    if (code >= 0xD800LL && code <= 0xDFFFLL) {
        return 0;
    }
    return 1;
}

uint32_t yk_char_from_i32(YkSpace* space, int32_t code) {
    if (!is_valid_unicode_scalar((int64_t)code)) {
        yk_panic(space, "Char code out of valid Unicode scalar range");
    }
    return (uint32_t)code;
}

uint32_t yk_char_add_i32(YkSpace* space, uint32_t ch, int32_t delta) {
    int64_t res = (int64_t)ch + (int64_t)delta;
    if (!is_valid_unicode_scalar(res)) {
        yk_panic(space, "Char arithmetic out of valid Unicode scalar range");
    }
    return (uint32_t)res;
}

uint32_t yk_char_sub_i32(YkSpace* space, uint32_t ch, int32_t delta) {
    int64_t res = (int64_t)ch - (int64_t)delta;
    if (!is_valid_unicode_scalar(res)) {
        yk_panic(space, "Char arithmetic out of valid Unicode scalar range");
    }
    return (uint32_t)res;
}

void yk_bounds_check(YkSpace* space, int32_t index, uint32_t size) {
    if (index < 0 || (uint32_t)index >= size) {
        yk_panic(space, "InlineArray index out of bounds");
    }
}

YkRawArray* yk_raw_array_new(YkSpace* space, const YkTypeDesc* type_desc, int32_t length) {
    if (type_desc == NULL || type_desc->kind != YK_TYPE_RAW_ARRAY) {
        yk_panic(space, "invalid type descriptor for raw array allocation");
    }
    if (length < 0) {
        yk_panic(space, "negative raw array length");
    }
    size_t elem_align = (type_desc->heap_align > 8u) ? (size_t)type_desc->heap_align : 8u;
    if ((elem_align & (elem_align - 1u)) != 0u || elem_align > 4096u) {
        elem_align = 8u;
    }
    size_t data_off = align_up_size(sizeof(YkRawArray), elem_align);
    size_t elem_stride = (size_t)type_desc->elem_stride;
    size_t count = (size_t)(uint32_t)length;
    if (elem_stride > 0u && count > ((SIZE_MAX - data_off) / elem_stride)) {
        yk_panic(space, "raw array allocation size overflow");
    }
    size_t total_size = data_off + (count * elem_stride);
    YkRawArray* arr = (YkRawArray*)yk_alloc(space, type_desc, total_size);
    arr->length = (uint32_t)length;
    arr->data_offset = (uint32_t)data_off;
    return arr;
}

/* AOT 生成代码按映像内静态描述符的模块序号盖上当前实例的描述符副本 */
static const YkTypeDesc* aot_instance_desc(YkSpace* space, uint32_t inst_id, const YkTypeDesc* static_td) {
    const YkAotModuleInstance* inst = ykrt_aot_instance_at(space, inst_id);
    if (inst == NULL || inst->type_descs == NULL || static_td == NULL || static_td->module_td_index >= inst->desc->type_desc_count) {
        yk_panic(space, "invalid module instance type descriptor");
    }
    return &inst->type_descs[static_td->module_td_index];
}

void* yk_aot_alloc(YkSpace* space, uint32_t inst_id, const YkTypeDesc* type_desc, size_t size) {
    return yk_alloc(space, aot_instance_desc(space, inst_id, type_desc), size);
}

YkRawArray* yk_aot_raw_array_new(YkSpace* space, uint32_t inst_id, const YkTypeDesc* type_desc, int32_t length) {
    return yk_raw_array_new(space, aot_instance_desc(space, inst_id, type_desc), length);
}

int32_t yk_raw_array_len(const YkRawArray* arr) {
    if (arr == NULL) {
        return 0;
    }
    return (int32_t)arr->length;
}

int32_t yk_array_len(const YkArray* arr) {
    if (arr == NULL) {
        return 0;
    }
    return (int32_t)arr->length;
}

void* yk_raw_array_data(YkRawArray* arr) {
    if (arr == NULL) {
        return NULL;
    }
    return (uint8_t*)arr + arr->data_offset;
}

void yk_raw_array_copy(YkSpace* space, YkRawArray* dst, int32_t dst_off, const YkRawArray* src, int32_t src_off, int32_t count) {
    if (dst == NULL || src == NULL) {
        yk_panic(space, "null raw array in raw_array_copy");
    }
    const YkTypeDesc* dst_td = ykrt_obj_type_desc(&dst->header);
    const YkTypeDesc* src_td = ykrt_obj_type_desc(&src->header);
    if (dst_td == NULL || src_td == NULL || dst_td->kind != YK_TYPE_RAW_ARRAY || src_td->kind != YK_TYPE_RAW_ARRAY || dst_td->elem_stride != src_td->elem_stride || ((dst_td->elem_desc == NULL) != (src_td->elem_desc == NULL))) {
        yk_panic(space, "incompatible raw array types in raw_array_copy");
    }
    if (count < 0 || dst_off < 0 || src_off < 0) {
        yk_panic(space, "raw array copy index out of bounds");
    }
    uint64_t dst_end = (uint64_t)(uint32_t)dst_off + (uint64_t)(uint32_t)count;
    uint64_t src_end = (uint64_t)(uint32_t)src_off + (uint64_t)(uint32_t)count;
    if (dst_end > (uint64_t)dst->length || src_end > (uint64_t)src->length) {
        yk_panic(space, "raw array copy range out of bounds");
    }
    if (count == 0 || dst_td->elem_stride == 0u) {
        return;
    }
    size_t stride = (size_t)dst_td->elem_stride;
    uint8_t* dst_ptr = (uint8_t*)dst + dst->data_offset + ((size_t)(uint32_t)dst_off * stride);
    const uint8_t* src_ptr = (const uint8_t*)src + src->data_offset + ((size_t)(uint32_t)src_off * stride);
    memmove(dst_ptr, src_ptr, (size_t)(uint32_t)count * stride);
}

void yk_raw_array_clear(YkSpace* space, YkRawArray* arr, int32_t off, int32_t count) {
    if (arr == NULL) {
        yk_panic(space, "null raw array in raw_array_clear");
    }
    const YkTypeDesc* td = ykrt_obj_type_desc(&arr->header);
    if (td == NULL || td->kind != YK_TYPE_RAW_ARRAY) {
        yk_panic(space, "invalid raw array type in raw_array_clear");
    }
    if (count < 0 || off < 0) {
        yk_panic(space, "raw array clear index out of bounds");
    }
    uint64_t end = (uint64_t)(uint32_t)off + (uint64_t)(uint32_t)count;
    if (end > (uint64_t)arr->length) {
        yk_panic(space, "raw array clear range out of bounds");
    }
    if (count == 0 || td->elem_stride == 0u) {
        return;
    }
    size_t stride = (size_t)td->elem_stride;
    uint8_t* ptr = (uint8_t*)arr + arr->data_offset + ((size_t)(uint32_t)off * stride);
    memset(ptr, 0, (size_t)(uint32_t)count * stride);
}
