#include "core/coro_internal.h"
#include "core/module_instance.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* B9-3 的空间安全点。只从实际挂起的状态出发，不把任务结果、宿主根或其他堆对象当作执行依赖 */
typedef struct YkUpdateCheck {
    YkSpace* space;
    const YkHotSwapOverlayOps* overlay;
    YkStatus status;
    const char** modules;
    size_t module_count;
    size_t module_cap;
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

/* 帧本身按状态检查。转入外部模块后仅有 M6 模块级证据，沿实际导入契约继续闭包 */
static void dependency(YkUpdateCheck* check, const char* name) {
    if (!unmodified(check, name))
        return;
    for (size_t i = 0; i < check->module_count; ++i)
        if (strcmp(name, check->modules[i]) == 0)
            return;
    if (check->module_count == check->module_cap) {
        size_t cap = check->module_cap ? 2 * check->module_cap : 16u;
        const char** names = (const char**)realloc(check->modules, cap * sizeof(*names));
        if (!names) {
            out_of_memory(check);
            return;
        }
        check->module_cap = cap;
        check->modules = names;
    }
    check->modules[check->module_count++] = name;
}

static void check_imports(YkUpdateCheck* check) {
    const YkVmHooks* hooks = ykrt_vm_hooks();
    for (size_t i = 0; i < check->module_count && check->status == YK_OK; ++i) {
        const char* name = check->modules[i];
        const YkAotModuleInstance* inst = ykrt_aot_instance_find_active(check->space, name);
        uint32_t count;
        const char* const* names;
        if (inst) {
            count = inst->desc->dep_count;
            names = inst->desc->dep_names;
        } else if (!hooks || !hooks->coro_module_deps || !hooks->coro_module_deps(check->space->vm_state, name, &count, &names)) {
            reject(check, NULL);
            return;
        }
        for (uint32_t j = 0; j < count; ++j)
            dependency(check, names[j]);
    }
}

/* 纯数据的描述符归属只约束该模块。闭包与有动态分派入口的对象可能转入其他执行体 */
static int can_dispatch(const YkTypeDesc* td) {
    if (td->kind == YK_TYPE_CLOSURE || td->itable_count)
        return 1;
    if (td->base_vtable) {
        for (uint32_t i = 0; i < YK_BASE_VTABLE_COUNT; ++i) {
            const YkVMethodEntry* entry = td->base_vtable + i;
            if (entry->aot_fn || entry->vm_func_idx != UINT32_MAX)
                return 1;
        }
    }
    return 0;
}

static void captured_layout(void* ctx, void* version, uint32_t inst_id) {
    YkUpdateCheck* check = (YkUpdateCheck*)ctx;
    unmodified(check, owner_name(check, (const YkVmVersionHeader*)version, inst_id));
}

static void captured_version(void* ctx, void* version, uint32_t inst_id) {
    YkUpdateCheck* check = (YkUpdateCheck*)ctx;
    dependency(check, owner_name(check, (const YkVmVersionHeader*)version, inst_id));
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

static void check_witness(void* ctx, const void* slot) {
    YkUpdateCheck* check = (YkUpdateCheck*)ctx;
    YkTypeWitness witness;
    memcpy(&witness, slot, sizeof(witness));
#ifdef YK_M6EX2
    const char* affected = check->overlay->patched_witness(check->overlay->ctx, ykrt_context_type_id(witness));
#else
    const char* affected = check->overlay->patched_witness(check->overlay->ctx, witness.target_type_id);
#endif
    if (affected)
        reject(check, affected);
}

/* 见证不是 GC 引用，隐藏捕获可在外部泛型调用结束后单独留在闭包环境中 */
static void check_witness_fields(YkUpdateCheck* check, const YkTypeDesc* td, const YkObjHeader* obj) {
    if (td->vm_module) {
        ykrt_vm_hooks()->coro_visit_witnesses(td, obj, check_witness, check);
    } else if (td->aot_inst_id) {
        const YkAotModuleInstance* inst = ykrt_aot_instance_at(check->space, td->aot_inst_id);
        const YkImageWitnessTable* table = inst ? ykrt_image_witnesses(inst->image) : NULL;
        if (!table) {
            /* 旧映像缺少字段证明，不能假定它没有隐藏见证 */
            reject(check, NULL);
            return;
        }
        for (uint32_t i = 0; i < table->count; ++i) {
            const YkImageWitnessField* field = table->fields + i;
            if (field->type_index != td->module_td_index)
                continue;
            check_witness(check, (const uint8_t*)obj + field->offset);
        }
    }
}

static void check_chain(YkUpdateCheck* check, YkCoroFrame* frame) {
    for (; frame && check->status == YK_OK; frame = frame->parent) {
        const char* owner = owner_name(check, frame->vm_version, frame->inst_id);
        if (!unmodified(check, owner))
            return;
        const YkCoroFrameDesc* desc = frame->desc;
        for (uint32_t i = 0; i < desc->dependency_count; ++i)
            dependency(check, desc->dependencies[i]);
        for (uint32_t i = 0; i < desc->slot_count; ++i) {
            const YkCoroSlot* slot = &desc->slots[i];
            if (slot->is_witness)
                check_witness(check, (uint8_t*)ykrt_coro_payload(frame) + slot->offset);
        }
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
    for (YkCoroTask* task = space->scheduler->tasks; task && check.status == YK_OK; task = task->next) {
        check_chain(&check, task->top);
        check_chain(&check, task->pending);
    }
    for (size_t i = 0; i < check.count && check.status == YK_OK; ++i) {
        const YkObjHeader* obj = check.objects[i];
        const YkTypeDesc* td = ykrt_obj_type_desc(obj);
        if (!td) {
            reject(&check, NULL);
            break;
        }
        int dispatch = can_dispatch(td);
        if (td->decl_module) {
            if (dispatch)
                dependency(&check, td->decl_module);
            else
                unmodified(&check, td->decl_module);
        }
        if (td->kind == YK_TYPE_CLASS)
            check_witness_fields(&check, td, obj);
        ykrt_gc_scan_object(obj, add_object, dispatch ? captured_version : captured_layout, &check);
    }
    check_imports(&check);
    free(check.modules);
    free(check.objects);
    return check.status;
}
