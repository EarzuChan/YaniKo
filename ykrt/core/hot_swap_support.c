#include "core/module_instance.h"
#include "core/space_internal.h"

#include <stdlib.h>
#include <string.h>

/* 热替换候选视图在运行时核心一侧的存量堆迁移与撤销日志、AOT 导入方路由快照，以及安全点存活条件查询 */

static int type_desc_tree_mentions(const YkTypeDesc* root, const YkTypeDesc* target, uint32_t depth) {
    if (root == NULL || target == NULL || depth > 32u) {
        return 0;
    }
    if (root == target) {
        return 1;
    }
    if (root->elem_desc != NULL && type_desc_tree_mentions(root->elem_desc, target, depth + 1u)) {
        return 1;
    }
    for (uint32_t si = 0u; root->sub_fields != NULL && si < root->sub_field_count; ++si) {
        if (type_desc_tree_mentions(root->sub_fields[si].desc, target, depth + 1u)) {
            return 1;
        }
    }
    for (uint32_t vi = 0u; root->enum_variants != NULL && vi < root->enum_variant_count; ++vi) {
        const YkEnumVariantGcDesc* ev = &root->enum_variants[vi];
        for (uint32_t si = 0u; ev->sub_fields != NULL && si < ev->sub_field_count; ++si) {
            if (type_desc_tree_mentions(ev->sub_fields[si].desc, target, depth + 1u)) {
                return 1;
            }
        }
    }
    return 0;
}

int ykrt_space_has_live_instances_of_desc(const YkSpace* space, const YkTypeDesc* td) {
    if (space == NULL || td == NULL) {
        return 0;
    }
    for (const YkObjHeader* cur = space->gc_objects; cur != NULL; cur = ykrt_gc_next(cur)) {
        const YkTypeDesc* cur_td = ykrt_obj_type_desc(cur);
        if (cur_td != NULL && type_desc_tree_mentions(cur_td, td, 0u)) {
            return 1;
        }
    }
    for (const YkValueRoot* vr = space->value_roots; vr != NULL; vr = vr->next) {
        if (vr->gc_desc != NULL && type_desc_tree_mentions(vr->gc_desc, td, 0u)) {
            return 1;
        }
    }
    return 0;
}

int ykrt_space_has_live_implementor_of_iface(const YkSpace* space, uint64_t iface_id) {
    if (space == NULL || iface_id == 0ULL) {
        return 0;
    }
    for (const YkObjHeader* cur = space->gc_objects; cur != NULL; cur = ykrt_gc_next(cur)) {
        const YkTypeDesc* cur_td = ykrt_obj_type_desc(cur);
        for (uint32_t i = 0u; cur_td != NULL && cur_td->interface_ids != NULL && i < cur_td->interface_count; ++i) {
            if (cur_td->interface_ids[i] == iface_id) {
                return 1;
            }
        }
    }
    return 0;
}

static const YkTypeDesc* lookup_migrated_desc(const YkDescMigrationPair* td_pairs, size_t td_pair_count, const YkTypeDesc* cur_td) {
    for (size_t i = 0u; cur_td != NULL && td_pairs != NULL && i < td_pair_count; ++i) {
        if (td_pairs[i].old_td == cur_td) {
            return td_pairs[i].new_td;
        }
    }
    return NULL;
}

/* 日志先保留所有候选入口，全部就绪后逐项交换为旧入口。撤销时再交换一次，不分配内存 */
static void exchange_entry(YkHeapUndoEntry* e) {
    if (e->obj) {
        if (e->old_binding) {
            YkConcreteBinding* current = ykrt_obj_binding(e->obj);
            ykrt_obj_set_binding(e->obj, e->old_binding);
            e->old_binding = current;
            e->old_desc = current->layout;
        } else if (e->old_desc) {
            const YkTypeDesc* current = ykrt_obj_type_desc(e->obj);
            ykrt_obj_set_desc(e->obj, e->old_desc);
            e->old_desc = current;
        }
        if (e->old_vm_ctx) {
            YkClosure* clo = (YkClosure*)e->obj;
            void* vm_ctx = clo->vm_ctx;
            const char* type_sig = clo->type_sig;
            clo->vm_ctx = e->old_vm_ctx;
            clo->type_sig = e->old_type_sig;
            e->old_vm_ctx = vm_ctx;
            e->old_type_sig = type_sig;
        }
    } else {
        const YkTypeDesc** field = e->value_root ? &e->value_root->gc_desc : &e->owned_desc->elem_desc;
        const YkTypeDesc* current = *field;
        *field = e->old_desc;
        e->old_desc = current;
    }
}

static YkStatus prepare_pass(YkSpace* space, const YkDescMigrationPair* td_pairs, size_t td_pair_count, YkClosureMigrateFn clo_fn, void* clo_ctx, YkHeapMigrationUndo* undo) {
    YkHeapUndoEntry* log = undo->entries;
    undo->count = 0;
    for (YkObjHeader* cur = space->gc_objects; cur != NULL; cur = ykrt_gc_next(cur)) {
        const YkTypeDesc* cur_td = ykrt_obj_type_desc(cur);
        if (!cur_td)
            continue;
        const YkTypeDesc* new_td = lookup_migrated_desc(td_pairs, td_pair_count, cur_td);
        void* new_vm_ctx = NULL;
        const char* new_type_sig = NULL;
        if (clo_fn && cur_td->kind == YK_TYPE_CLOSURE) {
            YkClosure* clo = (YkClosure*)cur;
            if (clo->origin == YK_CLOSURE_ORIGIN_VM && clo->vm_ctx)
                new_vm_ctx = clo_fn(clo_ctx, clo->vm_ctx, &new_type_sig);
            if (new_vm_ctx && !new_type_sig)
                new_type_sig = clo->type_sig;
        }
        if (!new_td && !new_vm_ctx)
            continue;
        if (log) {
            YkHeapUndoEntry* e = &log[undo->count];
            e->obj = cur;
            e->old_desc = new_td;
            e->old_vm_ctx = new_vm_ctx;
            e->old_type_sig = new_type_sig;
            YkConcreteBinding* current = ykrt_obj_binding(cur);
            if (new_td) {
                /* 普通类的固定接口投影也可能只更改逻辑实参，物理布局不变 */
                const char* before = cur_td->projection_sig ? cur_td->projection_sig : "";
                const char* after = new_td->projection_sig ? new_td->projection_sig : "";
                if (strcmp(before, after) != 0 ||
                    (*before && (cur_td->interface_count != new_td->interface_count || (cur_td->interface_count && memcmp(cur_td->interface_ids, new_td->interface_ids, sizeof(*cur_td->interface_ids) * cur_td->interface_count) != 0)))) {
                    ykrt_space_set_error(space, "incompatible concrete interface projection");
                    return YK_ERR_BAD_MODULE;
                }
            }
            if (new_td && current) {
                YkStatus status = ykrt_acquire_binding(space, current->type, new_td, &e->old_binding);
                if (status != YK_OK)
                    return status;
            }
        }
        ++undo->count;
    }
    for (YkValueRoot* vr = space->value_roots; vr; vr = vr->next) {
        const YkTypeDesc* new_gc = lookup_migrated_desc(td_pairs, td_pair_count, vr->gc_desc);
        if (new_gc) {
            if (log) {
                log[undo->count].value_root = vr;
                log[undo->count].old_desc = new_gc;
            }
            ++undo->count;
        }
        for (uint32_t oi = 0u; vr->owned_descs && oi < vr->owned_desc_count; ++oi) {
            const YkTypeDesc* new_elem = lookup_migrated_desc(td_pairs, td_pair_count, vr->owned_descs[oi].elem_desc);
            if (new_elem) {
                if (log) {
                    log[undo->count].owned_desc = &vr->owned_descs[oi];
                    log[undo->count].old_desc = new_elem;
                }
                ++undo->count;
            }
        }
    }
    return YK_OK;
}

YkStatus ykrt_space_begin_candidate_migrations(YkSpace* space, const YkDescMigrationPair* td_pairs, size_t td_pair_count, YkClosureMigrateFn clo_fn, void* clo_ctx, YkHeapMigrationUndo** out_undo) {
    *out_undo = NULL;
    YkHeapMigrationUndo* undo = (YkHeapMigrationUndo*)calloc(1u, sizeof(*undo));
    if (undo) {
        prepare_pass(space, td_pairs, td_pair_count, clo_fn, clo_ctx, undo);
        if (undo->count)
            undo->entries = (YkHeapUndoEntry*)calloc(undo->count, sizeof(*undo->entries));
    }
    if (!undo || (undo->count && !undo->entries)) {
        free(undo);
        ykrt_space_set_error(space, "out of memory reserving hot-replace rollback log");
        return YK_ERR_OOM;
    }
    if (undo->count) {
        YkStatus status = prepare_pass(space, td_pairs, td_pair_count, clo_fn, clo_ctx, undo);
        if (status != YK_OK) {
            ykrt_space_end_candidate_migrations(space, undo, 0);
            return status;
        }
        for (size_t i = 0; i < undo->count; ++i)
            exchange_entry(&undo->entries[i]);
    }
    space->hot_swap_undo = undo;
    *out_undo = undo;
    return YK_OK;
}

/* 日志只含存量对象。候选期间新建的对象即使失败也继续归候选所有 */
void ykrt_space_end_candidate_migrations(YkSpace* space, YkHeapMigrationUndo* undo, int rollback) {
    if (!undo)
        return;
    for (size_t i = undo->count; i > 0; --i) {
        YkHeapUndoEntry* e = &undo->entries[i - 1u];
        if (rollback)
            exchange_entry(e);
        ykrt_release_binding(e->old_binding);
    }
    if (space && space->hot_swap_undo == undo)
        space->hot_swap_undo = NULL;
    free(undo->entries);
    free(undo);
}

struct YkAotVmImportSnapshot {
    uint32_t count;
    YkAotModuleInstance** insts;
    YkVmImportTarget** saved;
};

/* 候选视图：先快照全部活跃 AOT 实例的 VM 导入目标，再按候选模块槽重新绑定 */
YkStatus ykrt_space_begin_candidate_aot_vm_imports(YkSpace* space, YkAotVmImportSnapshot** out_snap) {
    *out_snap = NULL;
    YkAotVmImportSnapshot* snap = (YkAotVmImportSnapshot*)calloc(1u, sizeof(YkAotVmImportSnapshot));
    uint32_t n = space->aot_active_count;
    if (snap != NULL && n > 0u) {
        snap->insts = (YkAotModuleInstance**)calloc(n, sizeof(YkAotModuleInstance*));
        snap->saved = (YkVmImportTarget**)calloc(n, sizeof(YkVmImportTarget*));
    }
    int oom = (snap == NULL || (n > 0u && (snap->insts == NULL || snap->saved == NULL)));
    if (snap != NULL) {
        snap->count = oom ? 0u : n;
    }
    for (uint32_t i = 0u; !oom && i < n; ++i) {
        YkAotModuleInstance* inst = space->aot_active[i];
        uint32_t ic = inst->desc->import_func_count;
        snap->insts[i] = inst;
        if (inst->import_vm_targets != NULL && ic > 0u) {
            snap->saved[i] = (YkVmImportTarget*)malloc(sizeof(YkVmImportTarget) * ic);
            oom = (snap->saved[i] == NULL);
            if (!oom) {
                memcpy(snap->saved[i], inst->import_vm_targets, sizeof(YkVmImportTarget) * ic);
            }
        }
    }
    if (oom) {
        ykrt_space_end_candidate_aot_vm_imports(space, snap, 0);
        ykrt_space_set_error(space, "out of memory reserving hot-replace import snapshot");
        return YK_ERR_OOM;
    }
    ykrt_space_rebind_aot_vm_imports(space);
    *out_snap = snap;
    return YK_OK;
}

void ykrt_space_end_candidate_aot_vm_imports(YkSpace* space, YkAotVmImportSnapshot* snap, int rollback) {
    (void)space;
    if (snap == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < snap->count && snap->insts != NULL && snap->saved != NULL; ++i) {
        if (rollback && snap->saved[i] != NULL && snap->insts[i] != NULL) {
            memcpy(snap->insts[i]->import_vm_targets, snap->saved[i], sizeof(YkVmImportTarget) * snap->insts[i]->desc->import_func_count);
        }
        free(snap->saved[i]);
    }
    free(snap->insts);
    free(snap->saved);
    free(snap);
}
