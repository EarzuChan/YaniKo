#include "core/module_instance.h"
#include "core/space_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * 执行资格与构造边界（D9、D12）：
 * - 对象状态位在对象头中，成员入口、inline 成员展开点与字段访问经编译器生成的守卫读取，VM 与 AOT 共用同一组位；
 * - 来源失败按对象类型的声明模块判定：失败装载给描述符属于该实例且声明于该模块的对象置位，失败候选给事务期间分配、声明于本批模块的对象置位；
 * - 闭包按创建它的实例或执行版本判定；
 * - 构造栈登记尚未完成的构造调用，回卷越过登记时对象被标记为构造失败
 */

static const char* desc_name_or(const YkTypeDesc* td, const char* fallback) {
    return (td != NULL && td->name != NULL && td->name[0] != '\0') ? td->name : fallback;
}

void yk_obj_guard_failed(YkSpace* space, const void* obj, const char* member) {
    const YkObjHeader* hdr = (const YkObjHeader*)obj;
    const YkTypeDesc* td = ykrt_obj_type_desc(hdr);
    const char* tname = desc_name_or(td, "<object>");
    char msg[512];
    if (hdr != NULL && (hdr->desc_and_mark & YK_OBJ_FLAG_CTOR_FAILED) != 0u) {
        if (member != NULL) {
            snprintf(msg, sizeof(msg), "cannot call member '%s': construction of this '%s' object failed", member, tname);
        } else {
            snprintf(msg, sizeof(msg), "cannot access fields of a '%s' object whose construction failed", tname);
        }
    } else {
        const char* mod = (td != NULL && td->decl_module != NULL) ? td->decl_module : "<module>";
        snprintf(msg, sizeof(msg), "cannot call member '%s' of a '%s' object from failed module '%s'", member != NULL ? member : "<member>", tname, mod);
    }
    yk_panic(space, msg);
}

/* ---- 构造栈 ---- */

void yk_ctor_enter(YkSpace* space, void* obj) {
    if (space == NULL || obj == NULL) {
        return;
    }
    if (space->ctor_len >= space->ctor_cap) {
        uint32_t new_cap = (space->ctor_cap == 0u) ? 16u : space->ctor_cap * 2u;
        YkObjHeader** grown = (YkObjHeader**)realloc(space->ctor_stack, sizeof(YkObjHeader*) * (size_t)new_cap);
        if (grown == NULL || new_cap <= space->ctor_cap) {
            yk_panic(space, "out of memory recording a constructor call");
        }
        space->ctor_stack = grown;
        space->ctor_cap = new_cap;
    }
    space->ctor_stack[space->ctor_len++] = (YkObjHeader*)obj;
}

void yk_ctor_leave(YkSpace* space) {
    if (space != NULL && space->ctor_len > 0u) {
        --space->ctor_len;
    }
}

void ykrt_ctor_unwind_to(YkSpace* space, uint32_t watermark) {
    while (space->ctor_len > watermark) {
        YkObjHeader* hdr = space->ctor_stack[--space->ctor_len];
        if (hdr != NULL) {
            hdr->desc_and_mark |= YK_OBJ_FLAG_CTOR_FAILED;
        }
    }
}

void ykrt_ctor_visit_roots(YkSpace* space, YkRootVisitFn visitor, void* ctx) {
    for (uint32_t i = 0u; i < space->ctor_len; ++i) {
        visitor(ctx, space->ctor_stack[i]);
    }
}

void ykrt_eligibility_destroy_space(YkSpace* space) {
    free(space->ctor_stack);
    space->ctor_stack = NULL;
    space->ctor_len = 0u;
    space->ctor_cap = 0u;
}

/* ---- 来源失败 ---- */

void ykrt_mark_failed_source_objects(YkSpace* space, YkFailedDescPredFn pred, void* ctx) {
    for (YkObjHeader* cur = space->gc_objects; cur != NULL; cur = ykrt_gc_next(cur)) {
        const YkTypeDesc* td = ykrt_obj_type_desc(cur);
        if (td != NULL && td->kind == YK_TYPE_CLASS && pred(ctx, td)) {
            cur->desc_and_mark |= YK_OBJ_FLAG_SOURCE_FAILED;
        }
    }
}

static uint32_t* obj_id_word(YkObjHeader* hdr) {
    return (uint32_t*)((uint8_t*)hdr + sizeof(YkObjHeader));
}

void ykrt_txn_born_note_alloc(YkSpace* space, YkObjHeader* hdr, const YkTypeDesc* td) {
    if (space->hot_swap_txn_id != 0u && td != NULL && td->kind == YK_TYPE_CLASS && td->heap_size >= (uint32_t)(sizeof(YkObjHeader) + sizeof(uint32_t))) {
        *obj_id_word(hdr) |= YKRT_OBJ_ID_TXN_BORN;
    }
}

void ykrt_txn_born_clear_all(YkSpace* space) {
    for (YkObjHeader* cur = space->gc_objects; cur != NULL; cur = ykrt_gc_next(cur)) {
        const YkTypeDesc* td = ykrt_obj_type_desc(cur);
        if (td != NULL && td->kind == YK_TYPE_CLASS) {
            *obj_id_word(cur) &= ~YKRT_OBJ_ID_TXN_BORN;
        }
    }
}

void ykrt_mark_txn_born_failed(YkSpace* space, const char* const* module_names, size_t module_count) {
    for (YkObjHeader* cur = space->gc_objects; cur != NULL; cur = ykrt_gc_next(cur)) {
        const YkTypeDesc* td = ykrt_obj_type_desc(cur);
        if (td == NULL || td->kind != YK_TYPE_CLASS || (*obj_id_word(cur) & YKRT_OBJ_ID_TXN_BORN) == 0u || td->decl_module == NULL) {
            continue;
        }
        for (size_t i = 0u; i < module_count; ++i) {
            if (module_names[i] != NULL && strcmp(module_names[i], td->decl_module) == 0) {
                cur->desc_and_mark |= YK_OBJ_FLAG_SOURCE_FAILED;
                break;
            }
        }
    }
}

/* ---- 闭包 ---- */

void ykrt_closure_check_eligible(YkSpace* space, const YkClosure* closure) {
    const char* failed_mod = NULL;
    if (closure->origin == YK_CLOSURE_ORIGIN_AOT) {
        const YkAotModuleInstance* inst = ykrt_aot_instance_at(space, closure->aot_inst_id);
        if (inst != NULL && inst->failed != 0u) {
            failed_mod = inst->module_name;
        }
    } else if (closure->origin == YK_CLOSURE_ORIGIN_VM && closure->vm_ctx != NULL) {
        const YkVmVersionHeader* ver = ((const YkVmClosureCtxHeader*)closure->vm_ctx)->version;
        if (ver != NULL && ver->failed != 0u) {
            failed_mod = ver->module_name;
        }
    }
    if (failed_mod != NULL) {
        char msg[384];
        snprintf(msg, sizeof(msg), "cannot call a closure created by failed module '%s'", failed_mod);
        yk_panic(space, msg);
    }
}
