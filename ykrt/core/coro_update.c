#include "core/coro_internal.h"
#include "core/module_instance.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct YkReadWork {
    const YkVmVersionHeader* vm;
    uint32_t inst_id;
    uint32_t count;
    const YkCoroRead* reads;
} YkReadWork;

/* 从排队入口和暂停链追踪执行依赖。已完成任务的结果仅在这些路径仍可访问时参与检查 */
typedef struct YkUpdateCheck {
    YkSpace* space;
    const YkHotSwapOverlayOps* overlay;
    YkStatus status;
    YkReadWork* work;
    size_t work_count;
    size_t work_cap;
    /* 字段引用可以有环。独立工作表，不触碰 GC 标志位，也不沿引用递归占用原生栈 */
    const YkObjHeader** objects;
    const YkObjHeader** seen;
    size_t count;
    size_t capacity;
} YkUpdateCheck;

static void reject(YkUpdateCheck* check, const char* module) {
    if (check->status != YK_OK)
        return;
    char msg[256];
    if (module)
        snprintf(msg, sizeof(msg), "hot-replace blocked by suspended execution depending on module '%s'", module);
    else
        snprintf(msg, sizeof(msg), "cannot verify dependencies of suspended execution");
    ykrt_space_set_error(check->space, msg);
    check->status = YK_ERR_DENIED;
}

static void out_of_memory(YkUpdateCheck* check) {
    ykrt_space_set_error(check->space, "out of memory checking suspended execution dependencies");
    check->status = YK_ERR_OOM;
}

static const char* owner_name(YkUpdateCheck* check, const YkVmVersionHeader* vm, uint32_t inst_id) {
    if (vm)
        return vm->module_name;
    const YkAotModuleInstance* inst = ykrt_aot_instance_at(check->space, inst_id);
    return inst ? inst->module_name : NULL;
}

static int unmodified(YkUpdateCheck* check, const char* name) {
    if (check->status != YK_OK)
        return 0;
    if (!name || !name[0] || check->overlay->has_patched_module(check->overlay->ctx, name)) {
        reject(check, name);
        return 0;
    }
    return 1;
}

static void captured_layout(void* ctx, void* version, uint32_t inst_id) {
    YkUpdateCheck* check = (YkUpdateCheck*)ctx;
    unmodified(check, owner_name(check, (const YkVmVersionHeader*)version, inst_id));
}

static int insert_object(YkUpdateCheck* check, const YkObjHeader* object) {
    size_t mask = check->capacity * 2u - 1u;
    size_t pos = (((uintptr_t)object >> 3) * 2654435761u) & mask;
    while (check->seen[pos]) {
        if (check->seen[pos] == object)
            return 0;
        pos = (pos + 1u) & mask;
    }
    check->seen[pos] = object;
    return 1;
}

static void add_object(void* ctx, void* obj) {
    YkUpdateCheck* check = (YkUpdateCheck*)ctx;
    if (!obj || check->status != YK_OK)
        return;
    if (check->count == check->capacity) {
        size_t cap = check->capacity ? 2u * check->capacity : 32u;
        const YkObjHeader** table = (const YkObjHeader**)calloc(3u * cap, sizeof(*table));
        if (!table) {
            out_of_memory(check);
            return;
        }
        check->seen = table + cap;
        check->capacity = cap;
        for (size_t i = 0; i < check->count; ++i) {
            table[i] = check->objects[i];
            insert_object(check, table[i]);
        }
        free(check->objects);
        check->objects = table;
    }
    if (insert_object(check, (const YkObjHeader*)obj))
        check->objects[check->count++] = (const YkObjHeader*)obj;
}

static void check_context_module(void* ctx, const char* module, uint64_t type_id) {
    YkUpdateCheck* check = (YkUpdateCheck*)ctx;
    if (module) {
        unmodified(check, module);
        return;
    }
    if (!type_id) {
        reject(check, NULL);
        return;
    }
    const char* affected = check->overlay->patched_witness(check->overlay->ctx, type_id);
    if (affected)
        reject(check, affected);
}

static void check_context_slot(void* ctx, const void* slot) {
    YkTypeContext witness;
    memcpy(&witness, slot, sizeof(witness));
    ykrt_visit_context(witness, check_context_module, ctx);
}

/* 上下文不参与 GC。闭包可在外部调用结束后继续持有它，两个后端共用描述符中的槽位置 */
static void check_context_fields(YkUpdateCheck* check, const YkTypeDesc* td, const YkObjHeader* obj) {
    const uint32_t* offsets = td->context_offsets;
    if (offsets)
        for (uint32_t i = 1; i <= *offsets; ++i)
            check_context_slot(check, (const uint8_t*)obj + offsets[i]);
}

/* 模块状态可以反过来指向同一入口。每个实例中的同一读取表只处理一次 */
static void schedule_reads(YkUpdateCheck* check, const YkVmVersionHeader* vm, uint32_t inst_id, const YkCoroRead* reads, uint32_t count) {
    if (!count || check->status != YK_OK)
        return;
    for (size_t i = 0; i < check->work_count; ++i) {
        const YkReadWork* item = &check->work[i];
        if (item->reads == reads && item->vm == vm && item->inst_id == inst_id && item->count == count)
            return;
    }
    if (check->work_count == check->work_cap) {
        size_t cap = check->work_cap ? check->work_cap * 2u : 16u;
        YkReadWork* work = (YkReadWork*)realloc(check->work, cap * sizeof(*work));
        if (!work) {
            out_of_memory(check);
            return;
        }
        check->work = work;
        check->work_cap = cap;
    }
    check->work[check->work_count++] = (YkReadWork){vm, inst_id, count, reads};
}

static void check_entry(YkUpdateCheck* check, const YkVmVersionHeader* vm, uint32_t inst_id, uintptr_t key) {
    if (vm) {
        const YkVmHooks* hooks = ykrt_vm_hooks();
        if (!hooks || !hooks->coro_entry_reads) {
            reject(check, NULL);
            return;
        }
        const YkCoroEntryReads* entry = hooks->coro_entry_reads(vm, (uint32_t)key);
        if (entry)
            schedule_reads(check, vm, 0, entry->reads, entry->count);
        return;
    }
    const YkAotModuleInstance* inst = ykrt_aot_instance_at(check->space, inst_id);
    if (!inst) {
        reject(check, NULL);
        return;
    }
    /* 链接器可能合并内容相同的包装函数，保留相同地址对应的全部证据 */
    for (uint32_t i = 0; i < inst->desc->coro_entry_count; ++i) {
        const YkCoroEntryReads* entry = inst->desc->coro_entries + i;
        if (entry->entry == key)
            schedule_reads(check, NULL, inst_id, entry->reads, entry->count);
    }
}

static void check_methods(YkUpdateCheck* check, const YkTypeDesc* td, const YkVMethodEntry* methods, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        if (methods[i].aot_fn && td->aot_inst_id)
            check_entry(check, NULL, td->aot_inst_id, (uintptr_t)methods[i].aot_fn);
        else if (methods[i].vm_func_idx != UINT32_MAX && td->vm_module)
            check_entry(check, (const YkVmVersionHeader*)td->vm_module, 0, methods[i].vm_func_idx);
    }
}

static void check_dispatch(YkUpdateCheck* check, const YkTypeDesc* td, const YkObjHeader* obj) {
    if (td->kind == YK_TYPE_CLOSURE) {
        const YkClosure* closure = (const YkClosure*)obj;
        if (closure->origin == YK_CLOSURE_ORIGIN_VM && closure->vm_ctx) {
            const YkVmClosureCtxHeader* target = (const YkVmClosureCtxHeader*)closure->vm_ctx;
            check_entry(check, target->version, 0, target->func_idx);
        } else if (closure->origin == YK_CLOSURE_ORIGIN_AOT) {
            check_entry(check, NULL, closure->aot_inst_id, (uintptr_t)closure->entry);
        }
    }
    // 字符串、闭包等内建类型的对象协议由 core 直接实现，不访问脚本模块状态
    if (!td->aot_inst_id && !td->vm_module)
        return;
    if (td->base_vtable)
        check_methods(check, td, td->base_vtable, YK_BASE_VTABLE_COUNT);
    for (uint32_t i = 0; i < td->itable_count; ++i)
        check_methods(check, td, td->itable[i].methods, td->itable[i].method_count);
}

static void check_object(YkUpdateCheck* check, const YkObjHeader* obj, const YkCoroRead* receiver) {
    if (!obj)
        return;
    const YkTypeDesc* td = ykrt_obj_type_desc(obj);
    if (!td) {
        reject(check, NULL);
        return;
    }
    if (td->decl_module && !unmodified(check, td->decl_module))
        return;
    const YkVMethodEntry* method = NULL;
    if (receiver && receiver->iface_id) {
        method = yk_itable_lookup(obj, receiver->iface_id, receiver->method);
        if (!method) {
            reject(check, NULL);
            return;
        }
    } else if (receiver && td->base_vtable && receiver->method < YK_BASE_VTABLE_COUNT) {
        method = td->base_vtable + receiver->method;
        if (!method->aot_fn && method->vm_func_idx == UINT32_MAX)
            method = NULL;
    }
    // 只有实现不向外传递 this，才能排除外部模块再次分派到同一对象的其他方法
    if (!receiver || (method && method->keeps_receiver_local != 1u))
        check_dispatch(check, td, obj);
    else if (method)
        check_methods(check, td, method, 1);
    if (td->kind == YK_TYPE_CLASS)
        check_context_fields(check, td, obj);
    ykrt_visit_object_context(obj, check_context_module, check);
    ykrt_gc_scan_object(obj, add_object, captured_layout, check);
}

static int aot_read(const YkAotModuleInstance* inst, const YkCoroRead* read, YkCoroReadTarget* target) {
    if (!inst)
        return 0;
    if (read->kind == YK_CORO_READ_MODULE) {
        if (read->index >= inst->desc->dep_count || !inst->desc->dep_names)
            return 0;
        target->imported.module_name = inst->desc->dep_names[read->index];
    } else if (read->kind == YK_CORO_READ_IMPORT) {
        if (read->index >= inst->desc->import_func_count || !inst->desc->import_funcs)
            return 0;
        target->imported = inst->desc->import_funcs[read->index];
    } else if (read->kind == YK_CORO_READ_SINGLETON) {
        if (read->index >= inst->desc->singleton_count || !inst->singletons || !inst->desc->singletons)
            return 0;
        target->singleton = inst->singletons + read->index;
        target->init = (uintptr_t)inst->desc->singletons[read->index].init_fn;
    } else {
        const YkGlobalSlotDesc* global = ykrt_coro_aot_global(inst->desc, read);
        if (!global || !inst->globals)
            return 0;
        target->slot = (const uint8_t*)inst->globals + global->byte_offset;
    }
    return 1;
}

/* 全局变量和单例可在暂停期间变化。只从恢复或清理的读取表出发，按安全点当下的值继续追踪 */
static void check_reads(YkUpdateCheck* check, YkReadWork work) {
    const YkVmHooks* hooks = ykrt_vm_hooks();
    const YkAotModuleInstance* inst = work.vm ? NULL : ykrt_aot_instance_at(check->space, work.inst_id);
    for (uint32_t i = 0; i < work.count && check->status == YK_OK; ++i) {
        const YkCoroRead* read = work.reads + i;
        YkCoroReadTarget target = {0};
        if (!(work.vm ? hooks && hooks->coro_read && hooks->coro_read(work.vm, read, &target) : aot_read(inst, read, &target))) {
            reject(check, NULL);
            return;
        }
        if (target.singleton) {
            // 已完成的初始化不会再次执行，未初始化时只追踪入口，避免提前产生副作用
            if (target.singleton->state == YK_SINGLETON_UNINIT)
                check_entry(check, work.vm, work.inst_id, target.init);
            else
                add_object(check, target.singleton->instance);
            continue;
        }
        if (target.slot) {
            if (read->kind == YK_CORO_READ_DISPATCH) {
                const YkObjHeader* receiver;
                memcpy(&receiver, target.slot, sizeof(receiver));
                check_object(check, receiver, read);
            } else {
                ykrt_gc_scan_value(target.slot, read->gc_type, add_object, check);
            }
            continue;
        }
        const YkImportFuncDesc imported = target.imported;
        if (!unmodified(check, imported.module_name))
            return;
        if (read->kind == YK_CORO_READ_MODULE)
            continue;
        int is_aot;
        YkAotFuncFn frame_entry;
        uint32_t inst_id, func_idx;
        void* vm;
        const char* name = owner_name(check, work.vm, work.inst_id);
        if (ykrt_space_resolve_import_func(check->space, name, imported.module_name, imported.symbol_key, imported.sig_hash, 1, &is_aot, &frame_entry, NULL, &inst_id, &vm, &func_idx) != YK_OK) {
            reject(check, NULL);
            return;
        }
        if (is_aot)
            check_entry(check, NULL, inst_id, (uintptr_t)frame_entry);
        else
            check_entry(check, (const YkVmVersionHeader*)vm, 0, func_idx);
    }
}

static void check_chain(YkUpdateCheck* check, YkCoroFrame* frame) {
    for (; frame && check->status == YK_OK; frame = frame->parent) {
        const char* owner = owner_name(check, frame->vm_version, frame->inst_id);
        if (!unmodified(check, owner))
            return;
        const YkCoroFrameDesc* desc = frame->desc;
        for (uint32_t i = 0; i < desc->dependency_count; ++i)
            unmodified(check, desc->dependencies[i]);
        for (uint32_t i = 0; i < desc->slot_count; ++i) {
            const YkCoroSlot* slot = &desc->slots[i];
            if (slot->is_witness)
                check_context_slot(check, (uint8_t*)ykrt_coro_payload(frame) + slot->offset);
        }
        schedule_reads(check, frame->vm_version, frame->inst_id, desc->reads, desc->read_count);
        ykrt_coro_scan_frame(frame, add_object, check);
    }
}

YkStatus ykrt_coro_check_updates(YkSpace* space, const YkHotSwapOverlayOps* overlay) {
    if (!space->scheduler || !space->scheduler->stats.active)
        return YK_OK;
    YkUpdateCheck check = {0};
    check.space = space;
    check.overlay = overlay;
    check.status = YK_OK;
    for (YkTask* task = space->scheduler->tasks; task && check.status == YK_OK; task = task->next) {
        check_chain(&check, task->top);
        check_chain(&check, task->pending);
        /* 排队尚未启动的闭包还没有续体，其捕获和入口读取同样是待执行依赖 */
        if (task->tree)
            add_object(&check, task->tree->entry);
    }
    size_t next_read = 0, next_object = 0;
    while (check.status == YK_OK && (next_read < check.work_count || next_object < check.count)) {
        if (next_read < check.work_count) {
            check_reads(&check, check.work[next_read++]);
            continue;
        }
        check_object(&check, check.objects[next_object++], NULL);
    }
    free(check.work);
    free(check.objects);
    return check.status;
}
