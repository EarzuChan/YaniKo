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
    for (const YkObjHeader* cur = space->gc_objects; cur != NULL; cur = cur->gc_next) {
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
    for (const YkObjHeader* cur = space->gc_objects; cur != NULL; cur = cur->gc_next) {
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

static void set_obj_desc(YkObjHeader* obj, const YkTypeDesc* td) {
    ykrt_obj_set_desc(obj, td);
}

/* 第一遍只统计，第二遍才改写。原型为每种布局预留新绑定，失败时撤销已改写的前缀 */
static size_t migrate_pass(YkSpace* space, const YkDescMigrationPair* td_pairs, size_t td_pair_count, YkClosureMigrateFn clo_fn, void* clo_ctx, YkHeapUndoEntry* log) {
    size_t n = 0u;
    for (YkObjHeader* cur = space->gc_objects; cur != NULL; cur = cur->gc_next) {
        const YkTypeDesc* cur_td = ykrt_obj_type_desc(cur);
        if (cur_td == NULL) {
            continue;
        }
        const YkTypeDesc* new_td = lookup_migrated_desc(td_pairs, td_pair_count, cur_td);
        void* new_vm_ctx = NULL;
        const char* new_type_sig = NULL;
        if (clo_fn != NULL && cur_td->kind == YK_TYPE_CLOSURE) {
            YkClosure* clo = (YkClosure*)cur;
            if (clo->origin == YK_CLOSURE_ORIGIN_VM && clo->vm_ctx != NULL) {
                new_vm_ctx = clo_fn(clo_ctx, clo->vm_ctx, &new_type_sig);
            }
        }
        if (new_td == NULL && new_vm_ctx == NULL) {
            continue;
        }
        if (log != NULL) {
            YkHeapUndoEntry* e = &log[n];
            e->obj = cur;
            e->value_root = NULL;
            e->owned_desc = NULL;
            e->old_desc = cur_td;
            e->old_vm_ctx = NULL;
            e->old_type_sig = NULL;
            if (new_td != NULL) {
#ifdef YK_M6EX2
                e->old_binding = ykrt_obj_binding(cur);
                if (e->old_binding) {
                    YkConcreteBinding* candidate = ykrt_acquire_binding(e->old_binding->type, new_td);
                    if (!candidate)
                        return n;
                    /* 老绑定的引用交给日志，回滚不能把候选期间新生对象切到老描述符 */
                    ykrt_obj_set_binding(cur, candidate);
                } else
#endif
                    set_obj_desc(cur, new_td);
            }
            if (new_vm_ctx != NULL) {
                YkClosure* clo = (YkClosure*)cur;
                e->old_vm_ctx = clo->vm_ctx;
                e->old_type_sig = clo->type_sig;
                clo->vm_ctx = new_vm_ctx;
                if (new_type_sig != NULL) {
                    clo->type_sig = new_type_sig;
                }
            }
        }
        ++n;
    }
    for (YkValueRoot* vr = space->value_roots; vr != NULL; vr = vr->next) {
        const YkTypeDesc* new_gc = (vr->gc_desc != NULL) ? lookup_migrated_desc(td_pairs, td_pair_count, vr->gc_desc) : NULL;
        if (new_gc != NULL) {
            if (log != NULL) {
                log[n] = (YkHeapUndoEntry){NULL, vr, NULL, vr->gc_desc, NULL, NULL};
                vr->gc_desc = new_gc;
            }
            ++n;
        }
        for (uint32_t oi = 0u; vr->owned_descs != NULL && oi < vr->owned_desc_count; ++oi) {
            const YkTypeDesc* new_elem = (vr->owned_descs[oi].elem_desc != NULL) ? lookup_migrated_desc(td_pairs, td_pair_count, vr->owned_descs[oi].elem_desc) : NULL;
            if (new_elem != NULL) {
                if (log != NULL) {
                    log[n] = (YkHeapUndoEntry){NULL, NULL, &vr->owned_descs[oi], vr->owned_descs[oi].elem_desc, NULL, NULL};
                    vr->owned_descs[oi].elem_desc = new_elem;
                }
                ++n;
            }
        }
    }
    return n;
}

YkStatus ykrt_space_begin_candidate_migrations(YkSpace* space, const YkDescMigrationPair* td_pairs, size_t td_pair_count, YkClosureMigrateFn clo_fn, void* clo_ctx, YkHeapMigrationUndo** out_undo) {
    *out_undo = NULL;
    YkHeapMigrationUndo* undo = (YkHeapMigrationUndo*)calloc(1u, sizeof(YkHeapMigrationUndo));
    size_t count = migrate_pass(space, td_pairs, td_pair_count, clo_fn, clo_ctx, NULL);
    YkHeapUndoEntry* log = (count > 0u) ? (YkHeapUndoEntry*)calloc(count, sizeof(YkHeapUndoEntry)) : NULL;
    if (undo == NULL || (count > 0u && log == NULL)) {
        free(undo);
        free(log);
        ykrt_space_set_error(space, "out of memory reserving hot-replace rollback log");
        return YK_ERR_OOM;
    }
    undo->entries = log;
    undo->count = migrate_pass(space, td_pairs, td_pair_count, clo_fn, clo_ctx, log);
#ifdef YK_M6EX2
    if (undo->count != count) {
        ykrt_space_end_candidate_migrations(space, undo, 1);
        ykrt_space_set_error(space, "out of memory migrating concrete type bindings");
        return YK_ERR_OOM;
    }
#endif
    space->hot_swap_undo = undo;
    *out_undo = undo;
    return YK_OK;
}

/* 失败：存量对象、兼容闭包与复合值根回到旧描述符和旧闭包目标；候选期间新建的对象不在日志中，继续归失败候选所有 */
void ykrt_space_end_candidate_migrations(YkSpace* space, YkHeapMigrationUndo* undo, int rollback) {
    if (undo == NULL) {
        return;
    }
    if (rollback) {
        for (size_t i = undo->count; i > 0u; --i) {
            const YkHeapUndoEntry* e = &undo->entries[i - 1u];
            if (e->obj != NULL) {
#ifdef YK_M6EX2
                if (e->old_binding) {
                    ykrt_release_binding(ykrt_obj_binding(e->obj));
                    ykrt_obj_set_binding(e->obj, e->old_binding);
                    continue;
                }
#endif
                set_obj_desc(e->obj, e->old_desc);
                if (e->old_vm_ctx != NULL) {
                    ((YkClosure*)e->obj)->vm_ctx = e->old_vm_ctx;
                    ((YkClosure*)e->obj)->type_sig = e->old_type_sig;
                }
            } else if (e->value_root != NULL) {
                e->value_root->gc_desc = e->old_desc;
            } else if (e->owned_desc != NULL) {
                e->owned_desc->elem_desc = e->old_desc;
            }
        }
    }
#ifdef YK_M6EX2
    if (!rollback) {
        for (size_t i = 0u; i < undo->count; ++i)
            ykrt_release_binding(undo->entries[i].old_binding);
    }
#endif
    if (space != NULL && space->hot_swap_undo == undo) {
        space->hot_swap_undo = NULL;
    }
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
