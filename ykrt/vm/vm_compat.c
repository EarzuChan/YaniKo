#include "vm/vm_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int is_agg_kind(YkTypeKind k) {
    return k == YK_TYPE_STRUCT || k == YK_TYPE_ARRAY || k == YK_TYPE_RANGE || k == YK_TYPE_ENUM || k == YK_TYPE_NULLABLE_VALUE;
}

static const char* type_name_or(const YkVmTypeEntry* te, const char* fallback) {
    return (te->desc.name != NULL) ? te->desc.name : fallback;
}

static void set_reason(char* reason, size_t cap, const char* what, const char* name, const char* module) {
    if (reason != NULL && cap > 0u) {
        snprintf(reason, cap, "%s '%s' in module '%s'", what, name, module != NULL ? module : "<module>");
    }
}

static int layout_compatible(const YkVmTypeEntry* old_te, const YkVmTypeEntry* new_te) {
    const YkTypeDesc* o = &old_te->desc;
    const YkTypeDesc* n = &new_te->desc;
    if (o->kind != n->kind || old_te->mig_layout_hash != new_te->mig_layout_hash) {
        return 0;
    }
    if (o->size != n->size || o->align != n->align || o->heap_size != n->heap_size || o->heap_align != n->heap_align) {
        return 0;
    }
    if (o->elem_stride != n->elem_stride || o->array_len != n->array_len || o->nullable_has_offset != n->nullable_has_offset) {
        return 0;
    }
    if (o->ref_offset_count != n->ref_offset_count || o->sub_field_count != n->sub_field_count || o->enum_variant_count != n->enum_variant_count) {
        return 0;
    }
    for (uint32_t i = 0u; i < o->ref_offset_count; ++i) {
        if (o->ref_offsets[i] != n->ref_offsets[i]) {
            return 0;
        }
    }
    for (uint32_t i = 0u; i < o->sub_field_count; ++i) {
        if (o->sub_fields[i].offset != n->sub_fields[i].offset || o->sub_fields[i].count != n->sub_fields[i].count || o->sub_fields[i].stride != n->sub_fields[i].stride) {
            return 0;
        }
    }
    for (uint32_t vi = 0u; vi < o->enum_variant_count; ++vi) {
        const YkEnumVariantGcDesc* ov = &o->enum_variants[vi];
        const YkEnumVariantGcDesc* nv = &n->enum_variants[vi];
        if (ov->ref_offset_count != nv->ref_offset_count || ov->sub_field_count != nv->sub_field_count) {
            return 0;
        }
        for (uint32_t ri = 0u; ri < ov->ref_offset_count; ++ri) {
            if (ov->ref_offsets[ri] != nv->ref_offsets[ri]) {
                return 0;
            }
        }
        for (uint32_t si = 0u; si < ov->sub_field_count; ++si) {
            if (ov->sub_fields[si].offset != nv->sub_fields[si].offset || ov->sub_fields[si].count != nv->sub_fields[si].count || ov->sub_fields[si].stride != nv->sub_fields[si].stride) {
                return 0;
            }
        }
    }
    return 1;
}

/* 类布局、运行时身份、相等性键、接口集合、itable 槽序与槽签名；失败时返回原因前缀 */
static const char* class_dispatch_incompatibility(const YkVmModule* old_mod, const YkVmTypeEntry* old_te, const YkVmModule* new_mod, const YkVmTypeEntry* new_te, int allow_synthetic_tid_shift) {
    if (!layout_compatible(old_te, new_te)) {
        return "incompatible class field layout change on";
    }
    if (!allow_synthetic_tid_shift) {
        if (old_te->desc.type_id != new_te->desc.type_id) {
            return "incompatible class runtime type identity change on";
        }
        if (old_te->desc.equality_key != new_te->desc.equality_key) {
            return "incompatible equality_key change on";
        }
    } else if ((old_te->desc.equality_key == 0ULL) != (new_te->desc.equality_key == 0ULL)) {
        return "incompatible equality_key change on";
    }
    if (old_te->desc.interface_count != new_te->desc.interface_count) {
        return "incompatible implemented interface set change on";
    }
    for (uint32_t i = 0u; i < old_te->desc.interface_count; ++i) {
        if (old_te->desc.interface_ids[i] != new_te->desc.interface_ids[i]) {
            return "incompatible implemented interface set change on";
        }
    }
    if (old_te->itable_count != new_te->itable_count) {
        return "incompatible interface dispatch table change on";
    }
    for (uint32_t k = 0u; k < old_te->itable_count; ++k) {
        const YkITableEntry* oi = &old_te->itable[k];
        const YkITableEntry* ni = &new_te->itable[k];
        if (oi->iface_id != ni->iface_id || oi->method_count != ni->method_count) {
            return "incompatible interface slot count or order change on";
        }
        for (uint32_t m = 0u; m < oi->method_count; ++m) {
            uint32_t ofi = oi->methods[m].vm_func_idx;
            uint32_t nfi = ni->methods[m].vm_func_idx;
            if ((ofi == UINT32_MAX) != (nfi == UINT32_MAX)) {
                return "incompatible interface slot implementation change on";
            }
            if (ofi == UINT32_MAX) {
                continue;
            }
            if (ofi >= old_mod->func_count || nfi >= new_mod->func_count) {
                return "invalid interface dispatch function index on";
            }
            if (old_mod->funcs[ofi].param_count != new_mod->funcs[nfi].param_count || old_mod->funcs[ofi].mig_vslot_sig_hash != new_mod->funcs[nfi].mig_vslot_sig_hash) {
                return "incompatible interface method signature change on";
            }
        }
    }
    return NULL;
}

static const char* eff_fb_key(const char* pk, const char* fk) {
    return (fk != NULL && fk[0] != '\0') ? fk : pk;
}

/* 先按 primary_key 精确配对，否则仅在新旧两侧 fallback_key 均唯一时配对 */
typedef struct KeyView {
    const char* (*primary)(const void* base, uint32_t i);
    const char* (*fallback)(const void* base, uint32_t i);
    int (*same_kind)(const void* old_base, uint32_t oi, const void* new_base, uint32_t ni);
} KeyView;

static uint32_t match_entry(const KeyView* kv, const void* old_base, uint32_t old_count, uint32_t old_i, const uint8_t* old_matched, const void* new_base, uint32_t new_count, const uint8_t* new_matched, int* out_via_fallback) {
    *out_via_fallback = 0;
    const char* pk = kv->primary(old_base, old_i);
    if (pk == NULL || pk[0] == '\0') {
        return UINT32_MAX;
    }
    for (uint32_t ni = 0u; ni < new_count; ++ni) {
        const char* npk = kv->primary(new_base, ni);
        if ((new_matched == NULL || new_matched[ni] == 0u) && kv->same_kind(old_base, old_i, new_base, ni) && npk != NULL && strcmp(pk, npk) == 0) {
            return ni;
        }
    }
    const char* fk = kv->fallback(old_base, old_i);
    if (fk == NULL || fk[0] == '\0') {
        return UINT32_MAX;
    }
    uint32_t old_cnt = 0u;
    for (uint32_t i = 0u; i < old_count; ++i) {
        if ((i == old_i || old_matched == NULL || old_matched[i] == 0u) && kv->same_kind(old_base, old_i, old_base, i)) {
            const char* k = eff_fb_key(kv->primary(old_base, i), kv->fallback(old_base, i));
            if (k != NULL && strcmp(k, fk) == 0) {
                ++old_cnt;
            }
        }
    }
    if (old_cnt != 1u) {
        return UINT32_MAX;
    }
    uint32_t found = UINT32_MAX;
    uint32_t new_cnt = 0u;
    for (uint32_t ni = 0u; ni < new_count; ++ni) {
        if ((new_matched != NULL && new_matched[ni] != 0u) || !kv->same_kind(old_base, old_i, new_base, ni)) {
            continue;
        }
        const char* k = eff_fb_key(kv->primary(new_base, ni), kv->fallback(new_base, ni));
        if (k != NULL && strcmp(k, fk) == 0) {
            found = ni;
            ++new_cnt;
        }
    }
    if (new_cnt != 1u) {
        return UINT32_MAX;
    }
    *out_via_fallback = 1;
    return found;
}

static const char* type_pk(const void* base, uint32_t i) {
    return ((const YkVmModule*)base)->types[i].mig_primary_key;
}
static const char* type_fk(const void* base, uint32_t i) {
    return ((const YkVmModule*)base)->types[i].mig_fallback_key;
}
static int type_same_kind(const void* ob, uint32_t oi, const void* nb, uint32_t ni) {
    return ((const YkVmModule*)ob)->types[oi].mig_kind == ((const YkVmModule*)nb)->types[ni].mig_kind;
}
static const char* global_pk(const void* base, uint32_t i) {
    return ((const YkVmModule*)base)->global_descs[i].mig_primary_key;
}
static const char* global_fk(const void* base, uint32_t i) {
    return ((const YkVmModule*)base)->global_descs[i].mig_fallback_key;
}
static const char* singleton_pk(const void* base, uint32_t i) {
    return ((const YkVmModule*)base)->singletons[i].mig_primary_key;
}
static const char* singleton_fk(const void* base, uint32_t i) {
    return ((const YkVmModule*)base)->singletons[i].mig_fallback_key;
}
static int any_kind(const void* ob, uint32_t oi, const void* nb, uint32_t ni) {
    (void)ob;
    (void)oi;
    (void)nb;
    (void)ni;
    return 1;
}
static const char* func_pk(const void* base, uint32_t i) {
    const YkVmModule* m = (const YkVmModule*)base;
    return ((int32_t)i == m->init_func_index) ? NULL : m->funcs[i].mig_primary_key;
}
static const char* func_fk(const void* base, uint32_t i) {
    const YkVmModule* m = (const YkVmModule*)base;
    return ((int32_t)i == m->init_func_index) ? NULL : m->funcs[i].mig_fallback_key;
}
static int func_same_kind(const void* ob, uint32_t oi, const void* nb, uint32_t ni) {
    const YkVmModule* nm = (const YkVmModule*)nb;
    return (int32_t)ni != nm->init_func_index && ((const YkVmModule*)ob)->funcs[oi].mig_closure_kind == nm->funcs[ni].mig_closure_kind;
}

static const KeyView g_type_keys = {type_pk, type_fk, type_same_kind};
static const KeyView g_global_keys = {global_pk, global_fk, any_kind};
static const KeyView g_singleton_keys = {singleton_pk, singleton_fk, any_kind};
static const KeyView g_func_keys = {func_pk, func_fk, func_same_kind};

/* 两遍配对：先做全部精确 primary_key 配对，再做唯一 fallback_key 配对 */
static void pair_all(const KeyView* kv, const void* old_base, uint32_t old_count, const void* new_base, uint32_t new_count, uint8_t* old_matched, uint8_t* new_matched, uint32_t* old_to_new, uint32_t* new_to_old, uint8_t* via_fb,
                     int (*skip)(const void* base, uint32_t i)) {
    for (uint32_t oi = 0u; oi < old_count; ++oi) {
        const char* pk = kv->primary(old_base, oi);
        if ((skip != NULL && skip(old_base, oi)) || pk == NULL || pk[0] == '\0') {
            continue;
        }
        for (uint32_t ni = 0u; ni < new_count; ++ni) {
            const char* npk = kv->primary(new_base, ni);
            if (new_matched[ni] == 0u && kv->same_kind(old_base, oi, new_base, ni) && npk != NULL && strcmp(pk, npk) == 0) {
                old_to_new[oi] = ni;
                if (new_to_old != NULL) {
                    new_to_old[ni] = oi;
                }
                old_matched[oi] = 1u;
                new_matched[ni] = 1u;
                break;
            }
        }
    }
    for (uint32_t oi = 0u; oi < old_count; ++oi) {
        if (old_matched[oi] != 0u || (skip != NULL && skip(old_base, oi))) {
            continue;
        }
        int fb = 0;
        uint32_t ni = match_entry(kv, old_base, old_count, oi, old_matched, new_base, new_count, new_matched, &fb);
        if (ni != UINT32_MAX) {
            old_to_new[oi] = ni;
            if (new_to_old != NULL) {
                new_to_old[ni] = oi;
            }
            if (via_fb != NULL) {
                via_fb[oi] = (uint8_t)(fb ? 1u : 0u);
            }
            old_matched[oi] = 1u;
            new_matched[ni] = 1u;
        }
    }
}

static int skip_closure_env(const void* base, uint32_t i) {
    return ((const YkVmModule*)base)->types[i].mig_kind == (uint8_t)YK_YKB_TMIG_CLOSURE_ENV;
}

static int push_td_pair(YkVmCompatPlan* plan, uint32_t o, uint32_t n) {
    if (plan->td_pair_count >= plan->td_pair_cap) {
        uint32_t cap = (plan->td_pair_cap == 0u) ? 16u : plan->td_pair_cap * 2u;
        YkVmCompatTdPair* grown = (YkVmCompatTdPair*)realloc(plan->td_pairs, sizeof(YkVmCompatTdPair) * cap);
        if (grown == NULL) {
            return 0;
        }
        plan->td_pairs = grown;
        plan->td_pair_cap = cap;
    }
    plan->td_pairs[plan->td_pair_count].old_type_idx = o;
    plan->td_pairs[plan->td_pair_count].new_type_idx = n;
    ++plan->td_pair_count;
    return 1;
}

static int push_live_check(YkVmCompatPlan* plan, YkVmCompatLiveKind kind, uint32_t o, uint32_t n) {
    if (plan->live_check_count >= plan->live_check_cap) {
        uint32_t cap = (plan->live_check_cap == 0u) ? 8u : plan->live_check_cap * 2u;
        YkVmCompatLiveCheck* grown = (YkVmCompatLiveCheck*)realloc(plan->live_checks, sizeof(YkVmCompatLiveCheck) * cap);
        if (grown == NULL) {
            return 0;
        }
        plan->live_checks = grown;
        plan->live_check_cap = cap;
    }
    plan->live_checks[plan->live_check_count].kind = (uint8_t)kind;
    plan->live_checks[plan->live_check_count].old_type_idx = o;
    plan->live_checks[plan->live_check_count].new_type_idx = n;
    ++plan->live_check_count;
    return 1;
}

static uint32_t* alloc_unmapped(uint32_t count) {
    uint32_t* arr = (uint32_t*)malloc(sizeof(uint32_t) * (count > 0u ? count : 1u));
    if (arr != NULL) {
        for (uint32_t i = 0u; i < count; ++i) {
            arr[i] = UINT32_MAX;
        }
    }
    return arr;
}

int ykvm_compat_type_key_owned_by(const char* type_key, const char* default_module, const char* module_name) {
    if (module_name == NULL) {
        return 0;
    }
    const char* dot = (type_key != NULL && strncmp(type_key, "local:", 6u) != 0 && strncmp(type_key, "anon:", 5u) != 0) ? strchr(type_key, '.') : NULL;
    if (type_key == NULL || type_key[0] == '\0' || dot == NULL || dot == type_key) {
        return default_module != NULL && strcmp(default_module, module_name) == 0;
    }
    size_t mlen = (size_t)(dot - type_key);
    return strlen(module_name) == mlen && memcmp(module_name, type_key, mlen) == 0;
}

void ykvm_compat_free_plan(YkVmCompatPlan* plan) {
    if (plan == NULL) {
        return;
    }
    free(plan->closure_func_map);
    free(plan->func_forward);
    free(plan->global_forward);
    free(plan->new_global_from_old);
    free(plan->singleton_forward);
    free(plan->new_singleton_from_old);
    free(plan->td_pairs);
    free(plan->live_checks);
    memset(plan, 0, sizeof(*plan));
}

void ykvm_compat_format_live_reason(const YkVmModule* old_mod, const YkVmModule* new_mod, const YkVmCompatLiveCheck* check, char* reason, size_t reason_cap) {
    const YkVmTypeEntry* ote = &old_mod->types[check->old_type_idx];
    if (check->kind == (uint8_t)YK_VM_COMPAT_LIVE_DELETED_IFACE) {
        snprintf(reason, reason_cap, "cannot delete interface '%s' in module '%s' while live implementing objects exist", type_name_or(ote, "<interface>"), new_mod->name);
    } else if (check->kind == (uint8_t)YK_VM_COMPAT_LIVE_DELETED_TYPE) {
        snprintf(reason, reason_cap, "cannot delete type '%s' in module '%s' while live instances exist", type_name_or(ote, "<type>"), new_mod->name);
    } else {
        snprintf(reason, reason_cap, "incompatible generic dispatch descriptor split on '%s' while live shared instances exist in module '%s'", type_name_or(&new_mod->types[check->new_type_idx], "<class>"), new_mod->name);
    }
}

/* 名义类型、匿名对象、结构/装箱类型配对与布局分派核对；删除与拆分只记录存活条件 */
static YkVmCompatStatus judge_types(const YkVmModule* old_mod, const YkVmModule* new_mod, YkVmCompatScopeFn in_scope, void* scope_ctx, YkVmCompatPlan* plan, uint8_t* anon_compat, char* reason, size_t reason_cap) {
    uint32_t oc = old_mod->type_count;
    uint32_t nc = new_mod->type_count;
    uint8_t* old_matched = (uint8_t*)calloc(oc > 0u ? oc : 1u, 1u);
    uint8_t* new_matched = (uint8_t*)calloc(nc > 0u ? nc : 1u, 1u);
    uint8_t* via_fb = (uint8_t*)calloc(oc > 0u ? oc : 1u, 1u);
    uint32_t* partner = alloc_unmapped(oc);
    YkVmCompatStatus st = YK_VM_COMPAT_OK;
    if (old_matched == NULL || new_matched == NULL || via_fb == NULL || partner == NULL) {
        st = YK_VM_COMPAT_OOM;
        goto done;
    }
    pair_all(&g_type_keys, old_mod, oc, new_mod, nc, old_matched, new_matched, partner, NULL, via_fb, skip_closure_env);

    for (uint32_t oti = 0u; oti < oc && st == YK_VM_COMPAT_OK; ++oti) {
        const YkVmTypeEntry* ote = &old_mod->types[oti];
        uint32_t nti = partner[oti];
        uint8_t mk = ote->mig_kind;
        if (mk == (uint8_t)YK_YKB_TMIG_NOMINAL || mk == (uint8_t)YK_YKB_TMIG_LOCAL_NOMINAL) {
            if (nti != UINT32_MAX) {
                const YkVmTypeEntry* nte = &new_mod->types[nti];
                int allow_tid_shift = (mk == (uint8_t)YK_YKB_TMIG_LOCAL_NOMINAL || via_fb[oti] != 0u);
                if (ote->desc.kind == YK_TYPE_INTERFACE) {
                    if (ote->mig_layout_hash != nte->mig_layout_hash || (!allow_tid_shift && ote->desc.type_id != nte->desc.type_id)) {
                        set_reason(reason, reason_cap, "incompatible interface contract change on", type_name_or(ote, "<interface>"), new_mod->name);
                        st = YK_VM_COMPAT_INCOMPATIBLE;
                    }
                } else if (ote->desc.kind == YK_TYPE_CLASS) {
                    const char* why = class_dispatch_incompatibility(old_mod, ote, new_mod, nte, allow_tid_shift);
                    if (why != NULL) {
                        set_reason(reason, reason_cap, why, type_name_or(ote, "<class>"), new_mod->name);
                        st = YK_VM_COMPAT_INCOMPATIBLE;
                    } else if (ote->desc.heap_size > 0u && !push_td_pair(plan, oti, nti)) {
                        st = YK_VM_COMPAT_OOM;
                    }
                } else if (!layout_compatible(ote, nte)) {
                    set_reason(reason, reason_cap, "incompatible value type layout change on", type_name_or(ote, "<type>"), new_mod->name);
                    st = YK_VM_COMPAT_INCOMPATIBLE;
                } else if (!push_td_pair(plan, oti, nti)) {
                    st = YK_VM_COMPAT_OOM;
                }
            } else if (in_scope == NULL || in_scope(scope_ctx, ote->mig_primary_key, old_mod->name)) {
                if (ote->desc.kind == YK_TYPE_INTERFACE) {
                    if (!push_live_check(plan, YK_VM_COMPAT_LIVE_DELETED_IFACE, oti, UINT32_MAX)) {
                        st = YK_VM_COMPAT_OOM;
                    }
                    continue;
                }
                if (!push_live_check(plan, YK_VM_COMPAT_LIVE_DELETED_TYPE, oti, UINT32_MAX)) {
                    st = YK_VM_COMPAT_OOM;
                    continue;
                }
                if (ote->desc.kind == YK_TYPE_CLASS && ote->desc.heap_size > 0u && ote->desc.type_id != 0ULL) {
                    for (uint32_t cand = 0u; cand < nc; ++cand) {
                        const YkVmTypeEntry* cnte = &new_mod->types[cand];
                        if ((cnte->mig_kind == (uint8_t)YK_YKB_TMIG_NOMINAL || cnte->mig_kind == (uint8_t)YK_YKB_TMIG_LOCAL_NOMINAL) && cnte->desc.kind == YK_TYPE_CLASS && cnte->desc.heap_size > 0u &&
                            cnte->desc.type_id == ote->desc.type_id) {
                            set_reason(reason, reason_cap, "incompatible generic dispatch descriptor mapping change on", type_name_or(ote, "<class>"), new_mod->name);
                            st = YK_VM_COMPAT_INCOMPATIBLE;
                            break;
                        }
                    }
                }
            }
        } else if (mk == (uint8_t)YK_YKB_TMIG_ANON_OBJECT) {
            if (nti != UINT32_MAX && class_dispatch_incompatibility(old_mod, ote, new_mod, &new_mod->types[nti], 1) == NULL) {
                anon_compat[oti] = 1u;
                if (ote->desc.heap_size > 0u && !push_td_pair(plan, oti, nti)) {
                    st = YK_VM_COMPAT_OOM;
                }
            }
        } else if (mk == (uint8_t)YK_YKB_TMIG_STRUCTURAL || mk == (uint8_t)YK_YKB_TMIG_VAR_BOX || mk == (uint8_t)YK_YKB_TMIG_SAM_WRAPPER) {
            int skip_null_cls_ptr = (ote->desc.kind == YK_TYPE_CLASS && ote->desc.heap_size == 0u);
            if (nti != UINT32_MAX && !skip_null_cls_ptr && layout_compatible(ote, &new_mod->types[nti]) && !push_td_pair(plan, oti, nti)) {
                st = YK_VM_COMPAT_OOM;
            }
        }
    }

    /* 新增与旧共享泛型实例同 type_id 的拆分特化描述符：旧描述符不得仍有存活实例 */
    for (uint32_t nti = 0u; nti < nc && st == YK_VM_COMPAT_OK; ++nti) {
        const YkVmTypeEntry* nte = &new_mod->types[nti];
        if (new_matched[nti] != 0u || nte->mig_kind != (uint8_t)YK_YKB_TMIG_NOMINAL || nte->desc.kind != YK_TYPE_CLASS || nte->desc.heap_size == 0u || nte->desc.type_id == 0ULL) {
            continue;
        }
        for (uint32_t oti = 0u; oti < oc; ++oti) {
            const YkVmTypeEntry* ote = &old_mod->types[oti];
            if (ote->mig_kind == (uint8_t)YK_YKB_TMIG_NOMINAL && ote->desc.kind == YK_TYPE_CLASS && ote->desc.heap_size > 0u && ote->desc.type_id == nte->desc.type_id && !push_live_check(plan, YK_VM_COMPAT_LIVE_SPLIT_DESC, oti, nti)) {
                st = YK_VM_COMPAT_OOM;
                break;
            }
        }
    }
done:
    free(old_matched);
    free(new_matched);
    free(via_fb);
    free(partner);
    return st;
}

/* 兼容闭包（签名、捕获布局与调用签名一致）与普通命名函数的迁移映射 */
static YkVmCompatStatus judge_funcs(const YkVmModule* old_mod, const YkVmModule* new_mod, YkVmCompatPlan* plan, const uint8_t* anon_compat) {
    for (uint32_t ofi = 0u; ofi < old_mod->func_count; ++ofi) {
        if ((int32_t)ofi == old_mod->init_func_index) {
            continue;
        }
        const YkVmFunction* ofn = &old_mod->funcs[ofi];
        int fb = 0;
        if (ofn->mig_closure_kind == (uint8_t)YK_YKB_FN_LAMBDA || ofn->mig_closure_kind == (uint8_t)YK_YKB_FN_FREF_ADAPTER) {
            uint32_t nfi = match_entry(&g_func_keys, old_mod, old_mod->func_count, ofi, NULL, new_mod, new_mod->func_count, NULL, &fb);
            if (nfi == UINT32_MAX) {
                continue;
            }
            const YkVmFunction* nfn = &new_mod->funcs[nfi];
            int env_match = ((ofn->mig_closure_env_type_idx == UINT32_MAX) == (nfn->mig_closure_env_type_idx == UINT32_MAX)) && (ofn->mig_closure_env_layout_hash == nfn->mig_closure_env_layout_hash);
            if (env_match && ofn->mig_closure_env_type_idx != UINT32_MAX) {
                env_match = layout_compatible(&old_mod->types[ofn->mig_closure_env_type_idx], &new_mod->types[nfn->mig_closure_env_type_idx]);
            }
            int sig_match = (ofn->closure_type_sig != NULL && nfn->closure_type_sig != NULL && strcmp(ofn->closure_type_sig, nfn->closure_type_sig) == 0);
            if (env_match && sig_match && ofn->param_count == nfn->param_count && ofn->first_param_mut_ref == nfn->first_param_mut_ref && ofn->mig_call_sig_hash == nfn->mig_call_sig_hash) {
                plan->closure_func_map[ofi] = nfi;
                if (ofn->mig_closure_env_type_idx != UINT32_MAX && !push_td_pair(plan, ofn->mig_closure_env_type_idx, nfn->mig_closure_env_type_idx)) {
                    return YK_VM_COMPAT_OOM;
                }
            }
        } else if (ofn->mig_closure_kind == (uint8_t)YK_YKB_FN_NORMAL) {
            if (ofn->mig_primary_key != NULL && strncmp(ofn->mig_primary_key, "anon:", 5u) == 0) {
                int owner_ok = 0;
                for (uint32_t oti = 0u; oti < old_mod->type_count && !owner_ok; ++oti) {
                    const YkVmTypeEntry* ote = &old_mod->types[oti];
                    if (ote->mig_kind == (uint8_t)YK_YKB_TMIG_ANON_OBJECT && anon_compat[oti] != 0u && ote->mig_primary_key != NULL) {
                        size_t klen = strlen(ote->mig_primary_key);
                        owner_ok = strncmp(ofn->mig_primary_key, ote->mig_primary_key, klen) == 0 && ofn->mig_primary_key[klen] == ':' && ofn->mig_primary_key[klen + 1u] == ':';
                    }
                }
                if (!owner_ok) {
                    continue;
                }
            }
            uint32_t nfi = match_entry(&g_func_keys, old_mod, old_mod->func_count, ofi, NULL, new_mod, new_mod->func_count, NULL, &fb);
            if (nfi != UINT32_MAX && ofn->param_count == new_mod->funcs[nfi].param_count && ofn->first_param_mut_ref == new_mod->funcs[nfi].first_param_mut_ref && ofn->mig_call_sig_hash == new_mod->funcs[nfi].mig_call_sig_hash) {
                plan->func_forward[ofi] = nfi;
            }
        }
    }
    return YK_VM_COMPAT_OK;
}

/* 既有顶层变量（含 @Native val 与 lateinit）配对及种类、类型键与布局一致性 */
static YkVmCompatStatus judge_globals(const YkVmModule* old_mod, const YkVmModule* new_mod, YkVmCompatPlan* plan, char* reason, size_t reason_cap) {
    uint8_t* old_matched = (uint8_t*)calloc(old_mod->global_count > 0u ? old_mod->global_count : 1u, 1u);
    uint8_t* new_matched = (uint8_t*)calloc(new_mod->global_count > 0u ? new_mod->global_count : 1u, 1u);
    if (old_matched == NULL || new_matched == NULL) {
        free(old_matched);
        free(new_matched);
        return YK_VM_COMPAT_OOM;
    }
    pair_all(&g_global_keys, old_mod, old_mod->global_count, new_mod, new_mod->global_count, old_matched, new_matched, plan->global_forward, plan->new_global_from_old, NULL, NULL);
    free(old_matched);
    free(new_matched);
    for (uint32_t ogi = 0u; ogi < old_mod->global_count; ++ogi) {
        uint32_t ngi = plan->global_forward[ogi];
        if (ngi == UINT32_MAX) {
            continue;
        }
        const YkVmGlobalDesc* og = &old_mod->global_descs[ogi];
        const YkVmGlobalDesc* ng = &new_mod->global_descs[ngi];
        const YkTypeDesc* otd = &old_mod->types[old_mod->global_type_indices[ogi]].desc;
        const YkTypeDesc* ntd = &new_mod->types[new_mod->global_type_indices[ngi]].desc;
        int kind_ok = (og->is_native_val == ng->is_native_val) && ((og->mig_flags & YK_YKB_GFLAG_IS_LATEINIT) == (ng->mig_flags & YK_YKB_GFLAG_IS_LATEINIT));
        if (kind_ok && og->is_native_val != 0u) {
            kind_ok = (og->native_name != NULL && ng->native_name != NULL && strcmp(og->native_name, ng->native_name) == 0);
        }
        int type_ok = (og->mig_type_key != NULL && ng->mig_type_key != NULL && strcmp(og->mig_type_key, ng->mig_type_key) == 0) && (og->mig_layout_hash == ng->mig_layout_hash) && (otd->kind == ntd->kind) &&
                      (is_agg_kind(otd->kind) == is_agg_kind(ntd->kind)) && (otd->size == ntd->size);
        if (!kind_ok || !type_ok) {
            set_reason(reason, reason_cap, "incompatible type or kind change on existing top-level variable", ng->name != NULL ? ng->name : "<global>", new_mod->name);
            return YK_VM_COMPAT_INCOMPATIBLE;
        }
    }
    return YK_VM_COMPAT_OK;
}

YkVmCompatStatus ykvm_compat_build_plan(const YkVmModule* old_mod, const YkVmModule* new_mod, YkVmCompatScopeFn in_scope, void* scope_ctx, YkVmCompatPlan* out_plan, char* reason, size_t reason_cap) {
    memset(out_plan, 0, sizeof(*out_plan));
    if (reason != NULL && reason_cap > 0u) {
        reason[0] = '\0';
    }
    out_plan->closure_func_map = alloc_unmapped(old_mod->func_count);
    out_plan->func_forward = alloc_unmapped(old_mod->func_count);
    out_plan->global_forward = alloc_unmapped(old_mod->global_count);
    out_plan->new_global_from_old = alloc_unmapped(new_mod->global_count);
    out_plan->singleton_forward = alloc_unmapped(old_mod->singleton_count);
    out_plan->new_singleton_from_old = alloc_unmapped(new_mod->singleton_count);
    uint8_t* anon_compat = (uint8_t*)calloc(old_mod->type_count > 0u ? old_mod->type_count : 1u, 1u);
    uint8_t* old_s = (uint8_t*)calloc(old_mod->singleton_count > 0u ? old_mod->singleton_count : 1u, 1u);
    uint8_t* new_s = (uint8_t*)calloc(new_mod->singleton_count > 0u ? new_mod->singleton_count : 1u, 1u);
    YkVmCompatStatus st = YK_VM_COMPAT_OK;
    if (out_plan->closure_func_map == NULL || out_plan->func_forward == NULL || out_plan->global_forward == NULL || out_plan->new_global_from_old == NULL || out_plan->singleton_forward == NULL || out_plan->new_singleton_from_old == NULL ||
        anon_compat == NULL || old_s == NULL || new_s == NULL) {
        st = YK_VM_COMPAT_OOM;
    }
    if (st == YK_VM_COMPAT_OK) {
        st = judge_types(old_mod, new_mod, in_scope, scope_ctx, out_plan, anon_compat, reason, reason_cap);
    }
    if (st == YK_VM_COMPAT_OK) {
        st = judge_funcs(old_mod, new_mod, out_plan, anon_compat);
    }
    if (st == YK_VM_COMPAT_OK) {
        st = judge_globals(old_mod, new_mod, out_plan, reason, reason_cap);
    }
    if (st == YK_VM_COMPAT_OK) {
        pair_all(&g_singleton_keys, old_mod, old_mod->singleton_count, new_mod, new_mod->singleton_count, old_s, new_s, out_plan->singleton_forward, out_plan->new_singleton_from_old, NULL, NULL);
    }
    free(anon_compat);
    free(old_s);
    free(new_s);
    if (st == YK_VM_COMPAT_OOM && reason != NULL && reason_cap > 0u) {
        snprintf(reason, reason_cap, "out of memory checking hot-replace compatibility of module '%s'", new_mod->name != NULL ? new_mod->name : "<module>");
    }
    if (st != YK_VM_COMPAT_OK) {
        ykvm_compat_free_plan(out_plan);
    }
    return st;
}
