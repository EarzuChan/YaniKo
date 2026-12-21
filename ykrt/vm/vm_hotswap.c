#include "vm/vm_compat.h"
#include "vm/vm_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 安全点批量热替换：整批静态预检、候选执行视图与可逆路由事务、成功发布或失败回滚 */

typedef struct YkVmHotSwapPatchItem {
    uint32_t slot_idx;
    YkVmLoadedModule* old_lm;
    YkVmModule* new_mod;
    YkVmLoadedModule* new_lm;
    YkVmCompatPlan plan;
    YkVmForward* global_fwd;
    YkVmForward* singleton_fwd;
    YkVmForward* func_fwd;
} YkVmHotSwapPatchItem;

typedef struct YkVmHotSwapBatchCtx {
    YkSpace* space;
    YkVmSpaceState* st;
    YkVmHotSwapPatchItem* items;
    size_t count;
    uint32_t* exec_order;
    YkVmBoundImport** unpatched_imports;
    uint8_t* slot_is_patched;
    YkDescMigrationPair* td_pairs;
    size_t td_pair_count;
    size_t td_pair_cap;
} YkVmHotSwapBatchCtx;

static int vm_hs_append_td_pair(YkVmHotSwapBatchCtx* batch, const YkTypeDesc* old_td, const YkTypeDesc* new_td) {
    if (old_td == NULL || new_td == NULL || old_td == new_td) {
        return 1;
    }
    for (size_t i = 0u; i < batch->td_pair_count; ++i) {
        if (batch->td_pairs[i].old_td == old_td) {
            batch->td_pairs[i].new_td = new_td;
            return 1;
        }
    }
    if (batch->td_pair_count >= batch->td_pair_cap) {
        size_t new_cap = (batch->td_pair_cap == 0u) ? 32u : (batch->td_pair_cap * 2u);
        YkDescMigrationPair* grown = (YkDescMigrationPair*)calloc(new_cap, sizeof(YkDescMigrationPair));
        if (grown == NULL) {
            return 0;
        }
        if (batch->td_pairs != NULL && batch->td_pair_count > 0u) {
            memcpy(grown, batch->td_pairs, sizeof(YkDescMigrationPair) * batch->td_pair_count);
        }
        free(batch->td_pairs);
        batch->td_pairs = grown;
        batch->td_pair_cap = new_cap;
    }
    batch->td_pairs[batch->td_pair_count].old_td = old_td;
    batch->td_pairs[batch->td_pair_count].new_td = new_td;
    ++batch->td_pair_count;
    return 1;
}

static int vm_hs_overlay_has_patched_module(void* ctx_ptr, const char* module_name) {
    const YkVmHotSwapBatchCtx* batch = (const YkVmHotSwapBatchCtx*)ctx_ptr;
    if (batch == NULL || module_name == NULL) {
        return 0;
    }
    for (size_t i = 0u; i < batch->count; ++i) {
        if (batch->items[i].new_mod != NULL && strcmp(batch->items[i].new_mod->name, module_name) == 0) {
            return 1;
        }
    }
    return 0;
}

static int vm_hs_overlay_find_export_func(void* ctx_ptr, const char* module_name, const char* symbol_key, uint64_t* out_sig_hash, void** out_vm_module, uint32_t* out_vm_func_idx) {
    const YkVmHotSwapBatchCtx* batch = (const YkVmHotSwapBatchCtx*)ctx_ptr;
    if (batch == NULL || module_name == NULL || symbol_key == NULL) {
        return 0;
    }
    for (size_t i = 0u; i < batch->count; ++i) {
        const YkVmModule* mod = batch->items[i].new_mod;
        if (mod == NULL || strcmp(mod->name, module_name) != 0) {
            continue;
        }
        for (uint32_t ei = 0u; ei < mod->export_func_count; ++ei) {
            const YkVmExportFunc* ef = &mod->export_funcs[ei];
            if (ef->symbol_key != NULL && strcmp(ef->symbol_key, symbol_key) == 0) {
                if (out_sig_hash != NULL) {
                    *out_sig_hash = ef->sig_hash;
                }
                if (out_vm_module != NULL) {
                    *out_vm_module = batch->items[i].new_lm;
                }
                if (out_vm_func_idx != NULL) {
                    *out_vm_func_idx = ef->func_idx;
                }
                return 1;
            }
        }
        return 0;
    }
    return 0;
}

static int vm_hs_overlay_find_type_contract(void* ctx_ptr, const char* module_name, const char* type_key, uint64_t* out_hash) {
    const YkVmHotSwapBatchCtx* batch = (const YkVmHotSwapBatchCtx*)ctx_ptr;
    if (batch == NULL || module_name == NULL || type_key == NULL) {
        return 0;
    }
    for (size_t i = 0u; i < batch->count; ++i) {
        const YkVmModule* mod = batch->items[i].new_mod;
        if (mod == NULL || strcmp(mod->name, module_name) != 0) {
            continue;
        }
        for (uint32_t ci = 0u; ci < mod->export_type_contract_count; ++ci) {
            if (mod->export_type_contracts[ci].key != NULL && strcmp(mod->export_type_contracts[ci].key, type_key) == 0) {
                if (out_hash != NULL) {
                    *out_hash = mod->export_type_contracts[ci].hash;
                }
                return 1;
            }
        }
        return 0;
    }
    return 0;
}

static int vm_hs_overlay_find_body_contract(void* ctx_ptr, const char* module_name, const char* body_key, int* out_has_old, uint64_t* out_old_hash, uint64_t* out_new_hash) {
    const YkVmHotSwapBatchCtx* batch = (const YkVmHotSwapBatchCtx*)ctx_ptr;
    if (batch == NULL || module_name == NULL || body_key == NULL) {
        return 0;
    }
    for (size_t i = 0u; i < batch->count; ++i) {
        const YkVmModule* new_mod = batch->items[i].new_mod;
        const YkVmModule* old_mod = (batch->items[i].old_lm != NULL) ? batch->items[i].old_lm->module : NULL;
        if (new_mod == NULL || strcmp(new_mod->name, module_name) != 0) {
            continue;
        }
        int found_new = 0;
        for (uint32_t ci = 0u; ci < new_mod->export_body_contract_count; ++ci) {
            if (new_mod->export_body_contracts[ci].key != NULL && strcmp(new_mod->export_body_contracts[ci].key, body_key) == 0) {
                if (out_new_hash != NULL) {
                    *out_new_hash = new_mod->export_body_contracts[ci].hash;
                }
                found_new = 1;
                break;
            }
        }
        if (!found_new) {
            return 0;
        }
        int found_old = 0;
        uint64_t old_h = 0u;
        if (old_mod != NULL) {
            for (uint32_t ci = 0u; ci < old_mod->export_body_contract_count; ++ci) {
                if (old_mod->export_body_contracts[ci].key != NULL && strcmp(old_mod->export_body_contracts[ci].key, body_key) == 0) {
                    old_h = old_mod->export_body_contracts[ci].hash;
                    found_old = 1;
                    break;
                }
            }
        }
        if (out_has_old != NULL) {
            *out_has_old = found_old;
        }
        if (out_old_hash != NULL) {
            *out_old_hash = old_h;
        }
        return 1;
    }
    return 0;
}

static int vm_hs_overlay_find_host_type_contract(void* ctx_ptr, const char* module_name, const char* qualified_name, const YkTypeContractDesc** out_desc) {
    const YkVmHotSwapBatchCtx* batch = (const YkVmHotSwapBatchCtx*)ctx_ptr;
    if (batch == NULL || module_name == NULL || qualified_name == NULL) {
        return 0;
    }
    for (size_t i = 0u; i < batch->count; ++i) {
        const YkVmModule* mod = batch->items[i].new_mod;
        if (mod == NULL || strcmp(mod->name, module_name) != 0) {
            continue;
        }
        for (uint32_t ti = 0u; ti < mod->host_type_count; ++ti) {
            if (mod->host_types[ti].qualified_name != NULL && strcmp(mod->host_types[ti].qualified_name, qualified_name) == 0) {
                if (out_desc != NULL) {
                    *out_desc = &mod->host_types[ti];
                }
                return 1;
            }
        }
        return 0;
    }
    return 0;
}

static int vm_hs_overlay_find_host_export_funcs(void* ctx_ptr, const char* module_name, const YkHostExportFuncDesc** out_funcs, uint32_t* out_count) {
    const YkVmHotSwapBatchCtx* batch = (const YkVmHotSwapBatchCtx*)ctx_ptr;
    if (batch == NULL || module_name == NULL) {
        return 0;
    }
    for (size_t i = 0u; i < batch->count; ++i) {
        const YkVmModule* mod = batch->items[i].new_mod;
        if (mod == NULL || strcmp(mod->name, module_name) != 0) {
            continue;
        }
        if (out_funcs != NULL) {
            *out_funcs = mod->host_funcs;
        }
        if (out_count != NULL) {
            *out_count = mod->host_func_count;
        }
        return 1;
    }
    return 0;
}

/* 判定器回调：类型键是否属于本批任一被替换模块 */
static int vm_hs_compat_scope(void* ctx, const char* type_key, const char* default_module) {
    const YkVmHotSwapBatchCtx* batch = (const YkVmHotSwapBatchCtx*)ctx;
    for (size_t i = 0u; i < batch->count; ++i) {
        const YkVmModule* mod = batch->items[i].new_mod;
        if (mod != NULL && ykvm_compat_type_key_owned_by(type_key, default_module, mod->name)) {
            return 1;
        }
    }
    return 0;
}

static YkVmLoadedModule* vm_alloc_loaded_module_shell(YkVmModule* mod, YkBoundNative* natives, void** externals) {
    YkVmLoadedModule* lm = (YkVmLoadedModule*)calloc(1u, sizeof(YkVmLoadedModule));
    if (lm == NULL) {
        return NULL;
    }
    lm->module = mod;
    lm->ver.module_name = mod->name;
    lm->natives = natives;
    lm->externals = externals;

    if (mod->global_count > 0u) {
        lm->globals = (YkVmValue*)calloc(mod->global_count, sizeof(YkVmValue));
        lm->global_states = (uint8_t*)calloc(mod->global_count, sizeof(uint8_t));
        if (lm->globals == NULL || lm->global_states == NULL) {
            lm->module = NULL;
            lm->natives = NULL;
            lm->externals = NULL;
            ykvm_free_loaded_module(lm);
            return NULL;
        }
    }
    if (mod->global_agg_size > 0u) {
        size_t ga = (mod->global_agg_align > 16u) ? mod->global_agg_align : 16u;
        if (ga <= 16u) {
            lm->global_agg_alloc = (uint8_t*)calloc(1u, mod->global_agg_size);
            lm->global_agg_mem = lm->global_agg_alloc;
        } else if (mod->global_agg_size <= (SIZE_MAX - (ga - 1u))) {
            lm->global_agg_alloc = (uint8_t*)calloc(1u, mod->global_agg_size + (ga - 1u));
            if (lm->global_agg_alloc != NULL) {
                lm->global_agg_mem = (uint8_t*)(((uintptr_t)lm->global_agg_alloc + (uintptr_t)(ga - 1u)) & ~(uintptr_t)(ga - 1u));
            }
        }
        if (lm->global_agg_alloc == NULL) {
            lm->module = NULL;
            lm->natives = NULL;
            lm->externals = NULL;
            ykvm_free_loaded_module(lm);
            return NULL;
        }
    }
    if (mod->const_count > 0u) {
        lm->const_strings = (YkString**)calloc(mod->const_count, sizeof(YkString*));
        if (lm->const_strings == NULL) {
            lm->module = NULL;
            lm->natives = NULL;
            lm->externals = NULL;
            ykvm_free_loaded_module(lm);
            return NULL;
        }
    }
    if (mod->singleton_count > 0u) {
        lm->singletons = (YkSingletonSlot*)calloc(mod->singleton_count, sizeof(YkSingletonSlot));
        if (lm->singletons == NULL) {
            lm->module = NULL;
            lm->natives = NULL;
            lm->externals = NULL;
            ykvm_free_loaded_module(lm);
            return NULL;
        }
        for (uint32_t si = 0u; si < mod->singleton_count; ++si) {
            lm->singletons[si].name = mod->singletons[si].name;
            lm->singletons[si].state = YK_SINGLETON_UNINIT;
        }
    }
    if (mod->func_count > 0u) {
        lm->closure_targets = (YkVmTrampolineTarget*)calloc(mod->func_count, sizeof(YkVmTrampolineTarget));
        if (lm->closure_targets == NULL) {
            lm->module = NULL;
            lm->natives = NULL;
            lm->externals = NULL;
            ykvm_free_loaded_module(lm);
            return NULL;
        }
        for (uint32_t fi = 0u; fi < mod->func_count; ++fi) {
            lm->closure_targets[fi].lm = lm;
            lm->closure_targets[fi].func_idx = fi;
            lm->closure_targets[fi].prepend_env = 1u;
        }
    }
    for (uint32_t ti = 0u; ti < mod->type_count; ++ti) {
        mod->types[ti].desc.vm_module = lm;
    }
    return lm;
}

static YkStatus vm_verify_and_build_vm_imports(YkSpace* space, const YkVmModule* mod, int importer_is_patched, const YkHotSwapOverlayOps* overlay, const YkProvenBodyTransition* transitions, size_t transition_count,
                                               YkVmBoundImport** out_imports) {
    *out_imports = NULL;
    if (mod->dep_count > 0u && mod->dep_names != NULL) {
        for (uint32_t di = 0u; di < mod->dep_count; ++di) {
            if (!ykrt_space_has_module(space, mod->dep_names[di])) {
                char msg[256];
                snprintf(msg, sizeof(msg), "missing dependency module '%s' required by '%s'", mod->dep_names[di], mod->name);
                ykrt_space_set_error(space, msg);
                return YK_ERR_NOT_FOUND;
            }
        }
    }
    for (uint32_t ci = 0u; ci < mod->import_type_contract_count; ++ci) {
        const YkVmContractEntry* c = &mod->import_type_contracts[ci];
        YkStatus cst = ykrt_space_verify_type_contract_overlay(space, mod->name, c->module_name, c->key, c->hash, overlay);
        if (cst != YK_OK) {
            return cst;
        }
    }
    for (uint32_t bi = 0u; bi < mod->import_body_contract_count; ++bi) {
        const YkVmContractEntry* c = &mod->import_body_contracts[bi];
        YkStatus bst = ykrt_space_verify_body_contract_overlay(space, mod->name, importer_is_patched, c->module_name, c->key, c->hash, overlay, transitions, transition_count);
        if (bst != YK_OK) {
            return bst;
        }
    }
    if (mod->import_func_count == 0u) {
        return YK_OK;
    }
    YkVmBoundImport* imports = (YkVmBoundImport*)calloc(mod->import_func_count, sizeof(YkVmBoundImport));
    if (imports == NULL) {
        ykrt_space_set_error(space, "out of memory allocating VM import table");
        return YK_ERR_OOM;
    }
    for (uint32_t ii = 0u; ii < mod->import_func_count; ++ii) {
        const YkVmImportFunc* imp = &mod->import_funcs[ii];
        int is_aot = 0;
        YkAotFuncFn aot_frame = NULL;
        void* aot_native = NULL;
        void* vm_mod = NULL;
        uint32_t vm_fidx = 0u;
        uint32_t aot_inst_id = 0u;
        YkStatus ist = ykrt_space_resolve_import_func_overlay(space, mod->name, imp->module_name, imp->symbol_key, imp->sig_hash, overlay, &is_aot, &aot_frame, &aot_native, &aot_inst_id, &vm_mod, &vm_fidx);
        if (ist != YK_OK) {
            free(imports);
            return ist;
        }
        imports[ii].is_aot = (uint8_t)(is_aot != 0 ? 1u : 0u);
        imports[ii].aot_inst_id = aot_inst_id;
        imports[ii].aot_frame_entry = aot_frame;
        imports[ii].vm_mod = (YkVmLoadedModule*)vm_mod;
        imports[ii].vm_func_idx = vm_fidx;
    }
    *out_imports = imports;
    return YK_OK;
}

static int vm_ensure_retired_spare_cap(YkVmSpaceState* st, size_t extra_needed) {
    if (extra_needed > (size_t)UINT32_MAX || (size_t)st->retired_count > ((size_t)UINT32_MAX - extra_needed)) {
        return 0;
    }
    uint32_t need = st->retired_count + (uint32_t)extra_needed;
    if (need <= st->retired_cap) {
        return 1;
    }
    uint32_t new_cap = (st->retired_cap == 0u) ? 4u : st->retired_cap;
    while (new_cap < need) {
        if (new_cap > (UINT32_MAX / 2u)) {
            new_cap = need;
            break;
        }
        new_cap *= 2u;
    }
    YkVmLoadedModule** grown = (YkVmLoadedModule**)calloc(new_cap, sizeof(YkVmLoadedModule*));
    if (grown == NULL) {
        return 0;
    }
    if (st->retired_modules != NULL && st->retired_count > 0u) {
        memcpy(grown, st->retired_modules, sizeof(YkVmLoadedModule*) * (size_t)st->retired_count);
    }
    free(st->retired_modules);
    st->retired_modules = grown;
    st->retired_cap = new_cap;
    return 1;
}

static void* vm_hot_swap_migrate_closure_cb(void* ctx_ptr, void* old_vm_ctx, const char** out_new_type_sig) {
    if (out_new_type_sig != NULL) {
        *out_new_type_sig = NULL;
    }
    const YkVmHotSwapBatchCtx* batch = (const YkVmHotSwapBatchCtx*)ctx_ptr;
    const YkVmTrampolineTarget* tgt = (const YkVmTrampolineTarget*)old_vm_ctx;
    if (batch == NULL || tgt == NULL || tgt->lm == NULL) {
        return NULL;
    }
    for (size_t p = 0u; p < batch->count; ++p) {
        const YkVmHotSwapPatchItem* item = &batch->items[p];
        if (tgt->lm == item->old_lm && item->old_lm->module != NULL && tgt->func_idx < item->old_lm->module->func_count) {
            uint32_t new_fi = item->plan.closure_func_map[tgt->func_idx];
            if (new_fi != UINT32_MAX && new_fi < item->new_mod->func_count) {
                if (out_new_type_sig != NULL) {
                    *out_new_type_sig = item->new_mod->funcs[new_fi].closure_type_sig;
                }
                return (void*)&item->new_lm->closure_targets[new_fi];
            }
            return NULL;
        }
    }
    return NULL;
}

static YkVmForward* vm_fill_forward(YkVmForward* fwd, const uint32_t* map, uint32_t count, YkVmLoadedModule* new_lm) {
    for (uint32_t i = 0u; i < count; ++i) {
        fwd[i].lm = (map[i] != UINT32_MAX) ? new_lm : NULL;
        fwd[i].idx = (map[i] != UINT32_MAX) ? map[i] : 0u;
    }
    return fwd;
}

static void vm_retarget_forward(YkVmForward* fwd, uint32_t count, const YkVmLoadedModule* old_lm, const YkVmForward* old_fwd, int drop_dead) {
    for (uint32_t i = 0u; fwd != NULL && i < count; ++i) {
        if (fwd[i].lm != old_lm) {
            continue;
        }
        const YkVmForward* next = &old_fwd[fwd[i].idx];
        if (next->lm != NULL) {
            fwd[i] = *next;
        } else if (drop_dead) {
            fwd[i].lm = NULL;
            fwd[i].idx = 0u;
        }
    }
}

/* 折叠转发链：旧版本直接指向最终解析版本；全局与单例在新版本被删除时同样失效，函数仍需执行中间版本代码时才保留中间版本 */
static void vm_collapse_forwards(YkVmSpaceState* st, const YkVmLoadedModule* old_lm) {
    for (uint32_t ri = 0u; ri < st->retired_count; ++ri) {
        YkVmLoadedModule* r = st->retired_modules[ri];
        if (r == NULL || r == old_lm || r->forwarded == 0u || r->module == NULL) {
            continue;
        }
        vm_retarget_forward(r->global_fwd, r->module->global_count, old_lm, old_lm->global_fwd, 1);
        vm_retarget_forward(r->singleton_fwd, r->module->singleton_count, old_lm, old_lm->singleton_fwd, 1);
        vm_retarget_forward(r->func_fwd, r->module->func_count, old_lm, old_lm->func_fwd, 0);
    }
}

static YkStatus vm_hot_swap_run_init_stages_cb(YkSpace* space, void* ctx_ptr) {
    YkVmHotSwapBatchCtx* batch = (YkVmHotSwapBatchCtx*)ctx_ptr;
    for (size_t oi = 0u; oi < batch->count; ++oi) {
        YkVmHotSwapPatchItem* item = &batch->items[batch->exec_order[oi]];
        YkVmLoadedModule* lm = item->new_lm;
        const YkVmModule* mod = item->new_mod;
        for (uint32_t ci = 0u; ci < mod->const_count; ++ci) {
            if (mod->consts[ci].kind == 1u) {
                lm->const_strings[ci] = yk_string_new(space, mod->consts[ci].str_val, mod->consts[ci].str_len);
            }
        }
    }
    for (size_t oi = 0u; oi < batch->count; ++oi) {
        YkVmHotSwapPatchItem* item = &batch->items[batch->exec_order[oi]];
        YkVmLoadedModule* lm = item->new_lm;
        const YkVmModule* mod = item->new_mod;

        /* 阶段 ②：仅物化新增的 @Native val 槽位（既有 READY 槽位保持原值不重跑） */
        for (uint32_t gi = 0u; gi < mod->global_count; ++gi) {
            if (mod->global_descs == NULL || mod->global_descs[gi].is_native_val == 0u || lm->global_states[gi] == (uint8_t)YK_GLOBAL_READY) {
                continue;
            }
            YkStatus mst = ykvm_materialize_native_global(space, lm, gi);
            if (mst != YK_OK) {
                return mst;
            }
        }

        /* 阶段 ③：执行 <init>（内部经 YK_OP_GLOBAL_IS_READY 跳过所有已迁移的 READY 顶层变量，仅执行新增普通顶层变量初值） */
        if (mod->init_func_index >= 0) {
            YkStatus init_st = ykvm_invoke_entry(space, batch->st, lm, (uint32_t)mod->init_func_index, NULL, NULL, NULL);
            if (init_st != YK_OK) {
                return init_st;
            }
        }
    }
    return YK_OK;
}

static void vm_hs_free_batch_precommit(YkSpace* space, YkVmHotSwapBatchCtx* batch) {
    ykrt_space_set_hot_swap_overlay(space, NULL);
    ykrt_space_discard_proven_body_overrides(space);
    if (batch->items != NULL) {
        for (size_t p = 0u; p < batch->count; ++p) {
            YkVmHotSwapPatchItem* it = &batch->items[p];
            if (it->new_lm != NULL) {
                ykvm_free_loaded_module(it->new_lm);
                it->new_lm = NULL;
                it->new_mod = NULL;
            } else if (it->new_mod != NULL) {
                ykvm_free_module(it->new_mod);
                it->new_mod = NULL;
            }
            ykvm_compat_free_plan(&it->plan);
            free(it->func_fwd);
            free(it->global_fwd);
            free(it->singleton_fwd);
        }
        free(batch->items);
    }
    if (batch->unpatched_imports != NULL && batch->st != NULL) {
        for (uint32_t m = 0u; m < batch->st->module_count; ++m) {
            free(batch->unpatched_imports[m]);
        }
    }
    free(batch->unpatched_imports);
    free(batch->slot_is_patched);
    free(batch->exec_order);
    free(batch->td_pairs);
}

/* ---- 可逆路由事务：候选视图期间可撤销的全部路由改写；业务对象字段、数组元素与外部副作用不在事务范围内（LANG §10） ---- */

typedef struct YkVmImportUndo {
    YkVmBoundImport* slot;
    YkVmLoadedModule* old_vm_mod;
    uint32_t old_vm_func_idx;
} YkVmImportUndo;

typedef struct YkHotSwapTxn {
    YkVmLoadedModule** saved_old_lms;
    YkHeapMigrationUndo* heap_undo;
    YkAotVmImportSnapshot* aot_snap;
    YkVmImportUndo* retired_imports;
    size_t retired_import_count;
    uint8_t unpatched_swapped;
} YkHotSwapTxn;

/* 单个旧版本的跨模块 VM 导入改指候选目标：被调函数已删除或调用契约不兼容时保留旧实现（D3） */
static size_t vm_txn_rewire_version_imports(YkVmHotSwapBatchCtx* batch, YkVmLoadedModule* rlm, YkVmImportUndo* log) {
    size_t n = 0u;
    for (uint32_t ii = 0u; ii < rlm->module->import_func_count; ++ii) {
        if (rlm->imports[ii].is_aot != 0u) {
            continue;
        }
        const YkVmImportFunc* imp = &rlm->module->import_funcs[ii];
        void* new_vm_mod = NULL;
        uint32_t new_vm_fidx = 0u;
        uint64_t new_sig = 0u;
        if (!vm_hs_overlay_find_export_func(batch, imp->module_name, imp->symbol_key, &new_sig, &new_vm_mod, &new_vm_fidx) || (imp->sig_hash != 0ULL && imp->sig_hash != new_sig)) {
            continue;
        }
        if (log != NULL) {
            log[n].slot = &rlm->imports[ii];
            log[n].old_vm_mod = rlm->imports[ii].vm_mod;
            log[n].old_vm_func_idx = rlm->imports[ii].vm_func_idx;
            rlm->imports[ii].vm_mod = (YkVmLoadedModule*)new_vm_mod;
            rlm->imports[ii].vm_func_idx = new_vm_fidx;
        }
        ++n;
    }
    return n;
}

/* 既有退役版本与本批即将退役的旧版本中残存不兼容旧闭包使用的跨模块 VM 导入，同样随候选视图指向候选目标 */
static size_t vm_txn_rewire_retired_imports(YkVmHotSwapBatchCtx* batch, YkVmImportUndo* log) {
    YkVmSpaceState* st = batch->st;
    size_t n = 0u;
    for (uint32_t ri = 0u; ri < st->retired_count; ++ri) {
        YkVmLoadedModule* rlm = st->retired_modules[ri];
        if (rlm == NULL || rlm->retired_hot_swap == 0u || rlm->module == NULL || rlm->imports == NULL) {
            continue;
        }
        n += vm_txn_rewire_version_imports(batch, rlm, (log != NULL) ? &log[n] : NULL);
    }
    for (size_t p = 0u; p < batch->count; ++p) {
        YkVmLoadedModule* old_lm = batch->items[p].old_lm;
        if (old_lm == NULL || old_lm->module == NULL || old_lm->imports == NULL) {
            continue;
        }
        n += vm_txn_rewire_version_imports(batch, old_lm, (log != NULL) ? &log[n] : NULL);
    }
    return n;
}

static void vm_txn_swap_unpatched_imports(YkVmHotSwapBatchCtx* batch) {
    YkVmSpaceState* st = batch->st;
    for (uint32_t m = 0u; m < st->module_count; ++m) {
        YkVmLoadedModule* ulm = st->modules[m];
        if (batch->slot_is_patched[m] != 0u || ulm == NULL || ulm->ver.failed != 0u || ulm->module == NULL) {
            continue;
        }
        YkVmBoundImport* tmp = ulm->imports;
        ulm->imports = batch->unpatched_imports[m];
        batch->unpatched_imports[m] = tmp;
    }
}

static void vm_txn_set_old_forwards(YkVmHotSwapBatchCtx* batch, int on) {
    for (size_t p = 0u; p < batch->count; ++p) {
        YkVmHotSwapPatchItem* item = &batch->items[p];
        YkVmLoadedModule* old_lm = item->old_lm;
        if (on) {
            old_lm->global_fwd = vm_fill_forward(item->global_fwd, item->plan.global_forward, old_lm->module->global_count, item->new_lm);
            old_lm->singleton_fwd = vm_fill_forward(item->singleton_fwd, item->plan.singleton_forward, old_lm->module->singleton_count, item->new_lm);
            old_lm->func_fwd = vm_fill_forward(item->func_fwd, item->plan.func_forward, old_lm->module->func_count, item->new_lm);
            old_lm->forwarded = 1u;
        } else {
            old_lm->forwarded = 0u;
            old_lm->global_fwd = NULL;
            old_lm->singleton_fwd = NULL;
            old_lm->func_fwd = NULL;
        }
    }
}

static void vm_txn_set_slots(YkVmHotSwapBatchCtx* batch, YkHotSwapTxn* txn, int candidate) {
    YkVmSpaceState* st = batch->st;
    for (size_t p = 0u; p < batch->count; ++p) {
        st->modules[batch->items[p].slot_idx] = candidate ? batch->items[p].new_lm : txn->saved_old_lms[p];
    }
    st->pending_old_modules = candidate ? txn->saved_old_lms : NULL;
    st->pending_old_count = candidate ? (uint32_t)batch->count : 0u;
}

/* 整批预检通过后切换到一致候选执行视图：模块槽、导入、旧版本转发、AOT 导入方路由、存量对象分派与兼容闭包 */
static YkStatus vm_txn_begin_candidate_view(YkSpace* space, YkVmHotSwapBatchCtx* batch, const YkHotSwapOverlayOps* overlay, YkHotSwapTxn* txn) {
    (void)overlay;
    for (size_t p = 0u; p < batch->count; ++p) {
        txn->saved_old_lms[p] = batch->items[p].old_lm;
    }
    ykrt_hot_swap_txn_begin(space);
    size_t rewire = vm_txn_rewire_retired_imports(batch, NULL);
    if (rewire > 0u) {
        txn->retired_imports = (YkVmImportUndo*)calloc(rewire, sizeof(YkVmImportUndo));
        if (txn->retired_imports == NULL) {
            ykrt_space_set_error(space, "out of memory reserving hot-replace rollback log");
            ykrt_hot_swap_txn_end(space, 0);
            return YK_ERR_OOM;
        }
    }
    vm_txn_set_slots(batch, txn, 1);
    YkStatus st = ykrt_space_begin_candidate_aot_vm_imports(space, &txn->aot_snap);
    if (st == YK_OK) {
        st = ykrt_space_begin_candidate_migrations(space, batch->td_pairs, batch->td_pair_count, vm_hot_swap_migrate_closure_cb, batch, &txn->heap_undo);
        if (st != YK_OK) {
            ykrt_space_end_candidate_aot_vm_imports(space, txn->aot_snap, 1);
            txn->aot_snap = NULL;
        }
    }
    if (st != YK_OK) {
        vm_txn_set_slots(batch, txn, 0);
        free(txn->retired_imports);
        txn->retired_imports = NULL;
        ykrt_hot_swap_txn_end(space, 0);
        return st;
    }
    vm_txn_swap_unpatched_imports(batch);
    txn->unpatched_swapped = 1u;
    txn->retired_import_count = vm_txn_rewire_retired_imports(batch, txn->retired_imports);
    vm_txn_set_old_forwards(batch, 1);
    return YK_OK;
}

/* 可恢复失败：逆序恢复全部路由与旧模块槽，失败候选转为失败退役版本（其逃逸对象与闭包访问模块状态按 §4.1 panic） */
static void vm_txn_rollback(YkSpace* space, YkVmHotSwapBatchCtx* batch, YkHotSwapTxn* txn) {
    vm_txn_set_old_forwards(batch, 0);
    for (size_t i = txn->retired_import_count; i > 0u; --i) {
        YkVmImportUndo* u = &txn->retired_imports[i - 1u];
        u->slot->vm_mod = u->old_vm_mod;
        u->slot->vm_func_idx = u->old_vm_func_idx;
    }
    free(txn->retired_imports);
    txn->retired_imports = NULL;
    if (txn->unpatched_swapped) {
        vm_txn_swap_unpatched_imports(batch);
    }
    ykrt_space_end_candidate_migrations(space, txn->heap_undo, 1);
    ykrt_space_end_candidate_aot_vm_imports(space, txn->aot_snap, 1);
    vm_txn_set_slots(batch, txn, 0);
    /* 候选初始化期间新建的、本批模块中声明的类的实例按失败来源处理（LANG §10）；存量对象的分派已随撤销日志恢复 */
    {
        const char* names[64];
        size_t n = 0u;
        for (size_t p = 0u; p < batch->count; ++p) {
            names[n++] = batch->items[p].new_mod->name;
            if (n == 64u || p + 1u == batch->count) {
                ykrt_mark_txn_born_failed(space, names, n);
                n = 0u;
            }
        }
    }
    for (size_t p = 0u; p < batch->count; ++p) {
        YkVmLoadedModule* failed_new = batch->items[p].new_lm;
        batch->items[p].new_lm = NULL;
        batch->items[p].new_mod = NULL;
        ykvm_retire_loaded_module(batch->st, failed_new);
    }
    ykrt_hot_swap_txn_end(space, 0);
}

/* 全部成功：零分配发布，旧版本转为退役版本并折叠转发链 */
static void vm_txn_commit(YkSpace* space, YkVmHotSwapBatchCtx* batch, YkHotSwapTxn* txn, const YkHotSwapOverlayOps* overlay) {
    YkVmSpaceState* st = batch->st;
    ykrt_space_end_candidate_migrations(space, txn->heap_undo, 0);
    ykrt_space_end_candidate_aot_vm_imports(space, txn->aot_snap, 0);
    free(txn->retired_imports);
    txn->retired_imports = NULL;
    st->pending_old_modules = NULL;
    st->pending_old_count = 0u;
    ykrt_space_commit_proven_body_overrides(space, overlay);
    ykrt_hot_swap_txn_end(space, 1);

    for (size_t p = 0u; p < batch->count; ++p) {
        YkVmHotSwapPatchItem* item = &batch->items[p];
        YkVmLoadedModule* old_lm = item->old_lm;

        old_lm->initializing = 0u;
        old_lm->ver.failed = 0u;
        old_lm->retired_hot_swap = 1u;
        old_lm->ver.retired = 1u;
        item->global_fwd = NULL;
        item->singleton_fwd = NULL;
        item->func_fwd = NULL;
        vm_collapse_forwards(st, old_lm);

        if (old_lm->module != NULL) {
            if (old_lm->globals != NULL && old_lm->module->global_count > 0u) {
                memset(old_lm->globals, 0, sizeof(YkVmValue) * (size_t)old_lm->module->global_count);
            }
            if (old_lm->global_states != NULL && old_lm->module->global_count > 0u) {
                memset(old_lm->global_states, (int)YK_GLOBAL_FAILED, (size_t)old_lm->module->global_count);
            }
            if (old_lm->global_agg_mem != NULL && old_lm->module->global_agg_size > 0u) {
                memset(old_lm->global_agg_mem, 0, old_lm->module->global_agg_size);
            }
            if (old_lm->singletons != NULL) {
                for (uint32_t si = 0u; si < old_lm->module->singleton_count; ++si) {
                    old_lm->singletons[si].instance = NULL;
                    old_lm->singletons[si].state = (uint8_t)YK_SINGLETON_FAILED;
                }
            }
        }
        st->retired_modules[st->retired_count++] = old_lm;

        /* 转移所有权后置空，避免预提交清理由此误删新运行态模块 */
        item->new_lm = NULL;
        item->new_mod = NULL;
    }
}

YkStatus ykvm_hot_replace_modules(YkSpace* space, void* vm_state, const YkBytecodePatch* patches, size_t patch_count, const YkProvenBodyTransition* transitions, size_t transition_count) {
    YkVmSpaceState* st = (YkVmSpaceState*)vm_state;
    if (st != NULL && (st->frame_depth > 0u || st->exec_frame_top != NULL || st->pending_old_count > 0u)) {
        ykrt_space_set_error(space, "hot-replace requires a quiescent VM state with zero active frames");
        return YK_ERR_DENIED;
    }

    YkVmHotSwapBatchCtx batch;
    memset(&batch, 0, sizeof(batch));
    batch.space = space;
    batch.st = st;
    batch.count = patch_count;
    batch.items = (YkVmHotSwapPatchItem*)calloc(patch_count, sizeof(YkVmHotSwapPatchItem));
    batch.exec_order = (uint32_t*)calloc(patch_count, sizeof(uint32_t));
    if (batch.items == NULL || batch.exec_order == NULL) {
        vm_hs_free_batch_precommit(space, &batch);
        ykrt_space_set_error(space, "out of memory allocating hot-replace batch context");
        return YK_ERR_OOM;
    }

    /* 1. 解析并完备结构校验全部新 .ykb 补丁，确认目标均为已加载 VM 字节码模块且无重复 */
    for (size_t p = 0u; p < patch_count; ++p) {
        char err_buf[256] = {0};
        YkVmModule* mod = ykvm_load_module(patches[p].data, patches[p].size, err_buf, sizeof(err_buf));
        if (mod == NULL) {
            ykrt_space_set_error(space, err_buf);
            vm_hs_free_batch_precommit(space, &batch);
            return YK_ERR_BAD_BYTECODE;
        }
        batch.items[p].new_mod = mod;
        if (mod->has_hotswap_meta == 0u) {
            char msg[256];
            snprintf(msg, sizeof(msg), "bytecode patch for module '%s' lacks v1.4 hot-replace migration metadata", mod->name);
            ykrt_space_set_error(space, msg);
            vm_hs_free_batch_precommit(space, &batch);
            return YK_ERR_BAD_BYTECODE;
        }
        for (size_t prev = 0u; prev < p; ++prev) {
            if (strcmp(batch.items[prev].new_mod->name, mod->name) == 0) {
                char msg[256];
                snprintf(msg, sizeof(msg), "duplicate module '%s' in hot-replace patch batch", mod->name);
                ykrt_space_set_error(space, msg);
                vm_hs_free_batch_precommit(space, &batch);
                return YK_ERR_INVALID_ARG;
            }
        }
        if (ykrt_space_has_aot_module(space, mod->name)) {
            char msg[256];
            snprintf(msg, sizeof(msg), "cannot hot-replace AOT module '%s'", mod->name);
            ykrt_space_set_error(space, msg);
            vm_hs_free_batch_precommit(space, &batch);
            return YK_ERR_DENIED;
        }
        YkVmLoadedModule* old_lm = NULL;
        uint32_t found_slot = UINT32_MAX;
        if (st != NULL) {
            for (uint32_t mi = 0u; mi < st->module_count; ++mi) {
                if (st->modules[mi] != NULL && st->modules[mi]->ver.failed == 0u && st->modules[mi]->module != NULL && strcmp(st->modules[mi]->module->name, mod->name) == 0) {
                    old_lm = st->modules[mi];
                    found_slot = mi;
                    break;
                }
            }
        }
        if (old_lm == NULL) {
            char msg[256];
            snprintf(msg, sizeof(msg), "module '%s' is not loaded in space", mod->name);
            ykrt_space_set_error(space, msg);
            vm_hs_free_batch_precommit(space, &batch);
            return YK_ERR_NOT_FOUND;
        }
        if (mod->external_count > 0u && !ykrt_space_external_enabled(space)) {
            char msg[256];
            snprintf(msg, sizeof(msg), "module '%s' requires @External which is disabled in this space", mod->name);
            ykrt_space_set_error(space, msg);
            vm_hs_free_batch_precommit(space, &batch);
            return YK_ERR_DENIED;
        }
        batch.items[p].old_lm = old_lm;
        batch.items[p].slot_idx = found_slot;
        batch.exec_order[p] = (uint32_t)p;
    }

    /* 按空间既有模块拓扑装载槽位升序排列初始化顺序，使批次对传入数组次序无关 */
    for (size_t i = 0u; i < patch_count; ++i) {
        for (size_t j = i + 1u; j < patch_count; ++j) {
            if (batch.items[batch.exec_order[j]].slot_idx < batch.items[batch.exec_order[i]].slot_idx) {
                uint32_t tmp = batch.exec_order[i];
                batch.exec_order[i] = batch.exec_order[j];
                batch.exec_order[j] = tmp;
            }
        }
    }

    batch.slot_is_patched = (uint8_t*)calloc(st->module_count > 0u ? st->module_count : 1u, sizeof(uint8_t));
    batch.unpatched_imports = (YkVmBoundImport**)calloc(st->module_count > 0u ? st->module_count : 1u, sizeof(YkVmBoundImport*));
    if (batch.slot_is_patched == NULL || batch.unpatched_imports == NULL) {
        vm_hs_free_batch_precommit(space, &batch);
        ykrt_space_set_error(space, "out of memory allocating hot-replace import buffers");
        return YK_ERR_OOM;
    }
    for (size_t p = 0u; p < patch_count; ++p) {
        batch.slot_is_patched[batch.items[p].slot_idx] = 1u;
    }

    YkHotSwapOverlayOps overlay;
    overlay.ctx = &batch;
    overlay.has_patched_module = vm_hs_overlay_has_patched_module;
    overlay.find_export_func = vm_hs_overlay_find_export_func;
    overlay.find_type_contract = vm_hs_overlay_find_type_contract;
    overlay.find_body_contract = vm_hs_overlay_find_body_contract;
    overlay.find_host_type_contract = vm_hs_overlay_find_host_type_contract;
    overlay.find_host_export_funcs = vm_hs_overlay_find_host_export_funcs;
    ykrt_space_set_hot_swap_overlay(space, &overlay);

    /* 2. 校验宿主类型契约、@Native fun / @Native val 绑定、@External 符号，并预先创建新模块运行壳 */
    for (size_t p = 0u; p < patch_count; ++p) {
        YkVmHotSwapPatchItem* item = &batch.items[p];
        YkVmModule* mod = item->new_mod;

        YkBoundNative* natives = NULL;
        if (mod->native_count > 0u) {
            natives = (YkBoundNative*)calloc(mod->native_count, sizeof(YkBoundNative));
            if (natives == NULL) {
                vm_hs_free_batch_precommit(space, &batch);
                ykrt_space_set_error(space, "out of memory allocating native table");
                return YK_ERR_OOM;
            }
        }
        YkStatus hst = ykrt_space_validate_and_bind_host_contracts(space, mod->name, mod->host_type_count, mod->host_types, mod->native_count, mod->natives, natives);
        if (hst != YK_OK) {
            ykrt_release_bound_natives(natives, mod->native_count);
            free(natives);
            vm_hs_free_batch_precommit(space, &batch);
            return hst;
        }

        for (uint32_t gi = 0u; gi < mod->global_count; ++gi) {
            if (mod->global_descs != NULL && mod->global_descs[gi].is_native_val != 0u) {
                const YkTypeDesc* gtd = &mod->types[mod->global_type_indices[gi]].desc;
                uint8_t g_is_ref = (uint8_t)(is_ref_kind(gtd->kind) ? 1u : 0u);
                uint32_t g_size = g_is_ref ? (uint32_t)sizeof(void*) : (gtd->size > 0u ? gtd->size : 1u);
                uint64_t g_ref_tid = g_is_ref ? vm_expected_ref_type_id(gtd) : 0ULL;
                YkStatus vst = ykrt_space_validate_native_val_slot(space, mod->name, mod->global_descs[gi].native_name, mod->global_descs[gi].type_sig, g_size, g_is_ref, mod->global_descs[gi].allows_null, g_ref_tid, mod->host_type_count,
                                                                   mod->host_types);
                if (vst != YK_OK) {
                    ykrt_release_bound_natives(natives, mod->native_count);
                    free(natives);
                    vm_hs_free_batch_precommit(space, &batch);
                    return vst;
                }
            }
        }

        void** externals = NULL;
        if (mod->external_count > 0u) {
            externals = (void**)calloc(mod->external_count, sizeof(void*));
            if (externals == NULL) {
                ykrt_release_bound_natives(natives, mod->native_count);
                free(natives);
                vm_hs_free_batch_precommit(space, &batch);
                ykrt_space_set_error(space, "out of memory allocating external table");
                return YK_ERR_OOM;
            }
            for (uint32_t ei = 0u; ei < mod->external_count; ++ei) {
                YkStatus est = ykrt_space_resolve_external(space, mod->externals[ei].dll_name, mod->externals[ei].symbol_name, &externals[ei]);
                if (est != YK_OK) {
                    free(externals);
                    ykrt_release_bound_natives(natives, mod->native_count);
                    free(natives);
                    vm_hs_free_batch_precommit(space, &batch);
                    return est;
                }
            }
        }

        item->new_lm = vm_alloc_loaded_module_shell(mod, natives, externals);
        if (item->new_lm == NULL) {
            free(externals);
            ykrt_release_bound_natives(natives, mod->native_count);
            free(natives);
            vm_hs_free_batch_precommit(space, &batch);
            ykrt_space_set_error(space, "out of memory allocating loaded module state");
            return YK_ERR_OOM;
        }
    }

    /* 3. 逐模块调用与 ykdev 共用的静态兼容判定器，再由运行时按存活堆核对删除与拆分条件，并据此登记描述符迁移 */
    for (size_t p = 0u; p < patch_count; ++p) {
        YkVmHotSwapPatchItem* item = &batch.items[p];
        const YkVmModule* old_mod = item->old_lm->module;
        const YkVmModule* new_mod = item->new_mod;
        char reason[256];
        YkVmCompatStatus cst = ykvm_compat_build_plan(old_mod, new_mod, vm_hs_compat_scope, &batch, &item->plan, reason, sizeof(reason));
        if (cst != YK_VM_COMPAT_OK) {
            ykrt_space_set_error(space, reason);
            vm_hs_free_batch_precommit(space, &batch);
            return (cst == YK_VM_COMPAT_OOM) ? YK_ERR_OOM : YK_ERR_BAD_MODULE;
        }
        for (uint32_t li = 0u; li < item->plan.live_check_count; ++li) {
            const YkVmCompatLiveCheck* chk = &item->plan.live_checks[li];
            const YkTypeDesc* otd = &old_mod->types[chk->old_type_idx].desc;
            int live = (chk->kind == (uint8_t)YK_VM_COMPAT_LIVE_DELETED_IFACE) ? ykrt_space_has_live_implementor_of_iface(space, otd->type_id) : ykrt_space_has_live_instances_of_desc(space, otd);
            if (live) {
                ykvm_compat_format_live_reason(old_mod, new_mod, chk, reason, sizeof(reason));
                ykrt_space_set_error(space, reason);
                /* 释放批次会一并释放判定计划，先取出结论 */
                YkStatus live_st = (chk->kind == (uint8_t)YK_VM_COMPAT_LIVE_SPLIT_DESC) ? YK_ERR_BAD_MODULE : YK_ERR_DENIED;
                vm_hs_free_batch_precommit(space, &batch);
                return live_st;
            }
        }
        for (uint32_t ti = 0u; ti < item->plan.td_pair_count; ++ti) {
            if (!vm_hs_append_td_pair(&batch, &old_mod->types[item->plan.td_pairs[ti].old_type_idx].desc, &new_mod->types[item->plan.td_pairs[ti].new_type_idx].desc)) {
                vm_hs_free_batch_precommit(space, &batch);
                ykrt_space_set_error(space, "out of memory recording descriptor migration");
                return YK_ERR_OOM;
            }
        }
        item->func_fwd = (YkVmForward*)calloc(old_mod->func_count > 0u ? old_mod->func_count : 1u, sizeof(YkVmForward));
        item->global_fwd = (YkVmForward*)calloc(old_mod->global_count > 0u ? old_mod->global_count : 1u, sizeof(YkVmForward));
        item->singleton_fwd = (YkVmForward*)calloc(old_mod->singleton_count > 0u ? old_mod->singleton_count : 1u, sizeof(YkVmForward));
        if (item->func_fwd == NULL || item->global_fwd == NULL || item->singleton_fwd == NULL) {
            vm_hs_free_batch_precommit(space, &batch);
            ykrt_space_set_error(space, "out of memory allocating migration tables");
            return YK_ERR_OOM;
        }
    }

    /* 4. 全空间跨模块契约核验（覆盖补丁模块、未更新 VM 模块与已加载 AOT 模块）并预构建新导入表 */
    for (size_t p = 0u; p < patch_count; ++p) {
        YkVmHotSwapPatchItem* item = &batch.items[p];
        YkStatus ist = vm_verify_and_build_vm_imports(space, item->new_mod, 1, &overlay, transitions, transition_count, &item->new_lm->imports);
        if (ist != YK_OK) {
            vm_hs_free_batch_precommit(space, &batch);
            return ist;
        }
    }
    for (uint32_t m = 0u; m < st->module_count; ++m) {
        if (batch.slot_is_patched[m] != 0u) {
            continue;
        }
        YkVmLoadedModule* ulm = st->modules[m];
        if (ulm == NULL || ulm->ver.failed != 0u || ulm->module == NULL) {
            continue;
        }
        YkStatus ust = vm_verify_and_build_vm_imports(space, ulm->module, 0, &overlay, transitions, transition_count, &batch.unpatched_imports[m]);
        if (ust != YK_OK) {
            vm_hs_free_batch_precommit(space, &batch);
            return ust;
        }
    }
    {
        YkStatus ast = ykrt_space_verify_aot_importers_for_hot_swap(space, &overlay, transitions, transition_count);
        if (ast != YK_OK) {
            vm_hs_free_batch_precommit(space, &batch);
            return ast;
        }
        YkStatus hfst = ykrt_host_verify_hot_swap_contracts(space, &overlay);
        if (hfst != YK_OK) {
            vm_hs_free_batch_precommit(space, &batch);
            return hfst;
        }
    }

    if (!vm_ensure_retired_spare_cap(st, patch_count) || !ykrt_space_prepare_proven_body_overrides(space, transitions, transition_count)) {
        vm_hs_free_batch_precommit(space, &batch);
        ykrt_space_set_error(space, "out of memory reserving hot-replace commit buffers");
        return YK_ERR_OOM;
    }

    /* D11：整批暂存本批引入的类型表示，与空间已确定的表示核对（含候选新增类型），进入候选初始化前才确定 */
    for (size_t p = 0u; p < patch_count; ++p) {
        YkStatus rst = ykrt_type_rep_stage(space, batch.items[p].new_mod->name, batch.items[p].new_mod->type_reps, batch.items[p].new_mod->type_rep_count);
        if (rst != YK_OK) {
            ykrt_type_rep_discard_staged(space);
            vm_hs_free_batch_precommit(space, &batch);
            return rst;
        }
    }

    YkVmLoadedModule** saved_old_lms = (YkVmLoadedModule**)calloc(patch_count, sizeof(YkVmLoadedModule*));
    if (saved_old_lms == NULL) {
        ykrt_type_rep_discard_staged(space);
        vm_hs_free_batch_precommit(space, &batch);
        ykrt_space_set_error(space, "out of memory allocating rollback snapshot");
        return YK_ERR_OOM;
    }

    ykrt_space_set_hot_swap_overlay(space, NULL);

    /* 5. 按稳定键拷贝既有 READY 顶层变量（含 @Native val 与 lateinit）及单例状态到新模块候选槽，保持旧模块原封不动以备 panic 原子回滚 */
    for (size_t p = 0u; p < patch_count; ++p) {
        YkVmHotSwapPatchItem* item = &batch.items[p];
        const YkVmLoadedModule* old_lm = item->old_lm;
        const YkVmModule* old_mod = old_lm->module;
        YkVmLoadedModule* new_lm = item->new_lm;
        const YkVmModule* new_mod = item->new_mod;

        for (uint32_t ngi = 0u; ngi < new_mod->global_count; ++ngi) {
            uint32_t ogi = item->plan.new_global_from_old[ngi];
            if (ogi == UINT32_MAX || old_lm->global_states == NULL) {
                continue;
            }
            uint8_t ost = old_lm->global_states[ogi];
            if (ost == (uint8_t)YK_GLOBAL_READY) {
                const YkTypeDesc* gtd = &new_mod->types[new_mod->global_type_indices[ngi]].desc;
                if (is_agg_kind(gtd->kind)) {
                    if (gtd->size > 0u && new_lm->global_agg_mem != NULL && old_lm->global_agg_mem != NULL) {
                        memcpy(new_lm->global_agg_mem + new_mod->global_agg_offsets[ngi], old_lm->global_agg_mem + old_mod->global_agg_offsets[ogi], gtd->size);
                    }
                } else {
                    new_lm->globals[ngi] = old_lm->globals[ogi];
                }
                new_lm->global_states[ngi] = (uint8_t)YK_GLOBAL_READY;
            } else if (ost == (uint8_t)YK_GLOBAL_FAILED) {
                new_lm->global_states[ngi] = (uint8_t)YK_GLOBAL_FAILED;
            }
        }

        for (uint32_t nsi = 0u; nsi < new_mod->singleton_count; ++nsi) {
            uint32_t osi = item->plan.new_singleton_from_old[nsi];
            if (osi == UINT32_MAX || old_lm->singletons == NULL) {
                continue;
            }
            new_lm->singletons[nsi].state = old_lm->singletons[osi].state;
            new_lm->singletons[nsi].instance = old_lm->singletons[osi].instance;
        }

        saved_old_lms[p] = item->old_lm;
    }

    /* 6. 进入一致候选执行视图（早于物化新增 @Native val），在受保护上下文中执行新增初始化，全部成功才发布，否则按事务整体回滚 */
    YkHotSwapTxn txn;
    memset(&txn, 0, sizeof(txn));
    txn.saved_old_lms = saved_old_lms;
    YkStatus view_st = vm_txn_begin_candidate_view(space, &batch, &overlay, &txn);
    if (view_st != YK_OK) {
        ykrt_type_rep_discard_staged(space);
        free(saved_old_lms);
        vm_hs_free_batch_precommit(space, &batch);
        return view_st;
    }
    ykrt_type_rep_commit_staged(space);
    YkStatus stage_st = ykrt_space_run_protected_hot_swap_init(space, vm_hot_swap_run_init_stages_cb, &batch);
    if (stage_st != YK_OK) {
        vm_txn_rollback(space, &batch, &txn);
        free(saved_old_lms);
        vm_hs_free_batch_precommit(space, &batch);
        return stage_st;
    }
    vm_txn_commit(space, &batch, &txn, &overlay);
    free(saved_old_lms);
    vm_hs_free_batch_precommit(space, &batch);
    ykrt_space_upgrade_array_descs(space);
    return YK_OK;
}
