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

static const char* func_name_or(const YkVmFunction* fn) {
    if (fn->name != NULL && fn->name[0] != '\0') {
        return fn->name;
    }
    return (fn->mig_primary_key != NULL && fn->mig_primary_key[0] != '\0') ? fn->mig_primary_key : "<function>";
}

static void set_reason(char* reason, size_t cap, const char* what, const char* name, const char* module) {
    if (reason != NULL && cap > 0u) {
        snprintf(reason, cap, "%s '%s' in module '%s'", what, name, module != NULL ? module : "<module>");
    }
}

/* 含未证/未知/实例依赖占位的键禁止互相证明相等（B8-14） */
static int key_is_unproven(const char* s) {
    return s != NULL && (strstr(s, "#inst-dep") != NULL || strstr(s, "#unknown") != NULL || strstr(s, "#invalid") != NULL);
}

static int type_is_unproven(const YkVmTypeEntry* te) {
    return (te->mig_flags & YK_YKB_TFLAG_UNPROVEN_CONTRACT) != 0u || key_is_unproven(te->mig_primary_key) || key_is_unproven(te->mig_fallback_key);
}

static int func_is_unproven(const YkVmFunction* fn) {
    return (fn->mig_flags & YK_YKB_FFLAG_UNPROVEN_CONTRACT) != 0u || key_is_unproven(fn->mig_primary_key) || key_is_unproven(fn->mig_fallback_key) || key_is_unproven(fn->closure_type_sig);
}

static int same_call_contract(const YkVmModule* old_mod, const YkVmFunction* lhs, const YkVmModule* new_mod, const YkVmFunction* rhs) {
    /* 绑定名称属于宿主契约，新增独立声明可以改变原生需求表中的顺序 */
    if (lhs->is_native != rhs->is_native)
        return 0;
    if (lhs->is_native && strcmp(old_mod->natives[lhs->native_index].name, new_mod->natives[rhs->native_index].name) != 0)
        return 0;
    return lhs->param_count == rhs->param_count && lhs->first_param_mut_ref == rhs->first_param_mut_ref && (lhs->coro != NULL) == (rhs->coro != NULL) && lhs->mig_call_sig_hash == rhs->mig_call_sig_hash;
}

/* 共享泛型执行体内部依赖具体实例才成立的类型关系时，无法证明对仍可进入它的旧实例安全；仅在旧版已带同标记且函数体未变时放行无关更新 */
static int func_body_update_unproven(const YkVmFunction* ofn, const YkVmFunction* nfn) {
    if ((nfn->mig_flags & YK_YKB_FFLAG_UNPROVEN_BODY) == 0u) {
        return 0;
    }
    if ((ofn->mig_flags & YK_YKB_FFLAG_UNPROVEN_BODY) == 0u) {
        return 1;
    }
    return ofn->mig_self_body_hash == 0ULL || ofn->mig_self_body_hash != nfn->mig_self_body_hash;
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
    if (old_te->desc.equality_param_mask != new_te->desc.equality_param_mask)
        return "incompatible equality parameter dependencies on";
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

static const KeyView g_type_keys = {type_pk, type_fk, type_same_kind};
static const KeyView g_global_keys = {global_pk, global_fk, any_kind};
static const KeyView g_singleton_keys = {singleton_pk, singleton_fk, any_kind};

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

static int skip_non_unique_types(const void* base, uint32_t i) {
    uint8_t mk = ((const YkVmModule*)base)->types[i].mig_kind;
    return mk == (uint8_t)YK_YKB_TMIG_CLOSURE_ENV || mk == (uint8_t)YK_YKB_TMIG_ANON_OBJECT || mk == (uint8_t)YK_YKB_TMIG_LOCAL_NOMINAL;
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
    free(plan->new_global_from_old);
    free(plan->new_singleton_from_old);
    free(plan->td_pairs);
    memset(plan, 0, sizeof(*plan));
}

/* 语义桶配对（匿名 Lambda、局部函数、匿名对象、局部类型）：仅当唯一且未标记歧义捕获时允许改体；歧义或多条目要求数量与外层及自身指纹一致 */
static YkVmCompatStatus match_bucket_indices(const uint32_t* old_idxs, uint32_t old_len, const uint32_t* new_idxs, uint32_t new_len, const uint64_t* old_self, const uint64_t* old_outer, const uint8_t* old_ambig, const uint64_t* new_self,
                                             const uint64_t* new_outer, const uint8_t* new_ambig, uint32_t* partner, uint8_t* old_matched, uint8_t* new_matched, const char* what, const char* name, const char* mod_name, char* reason,
                                             size_t reason_cap) {
    if (new_len == 0u) {
        if (reason != NULL && reason_cap > 0u) {
            snprintf(reason, reason_cap, "cannot match or deleted %s '%s' in module '%s'", what, name, mod_name != NULL ? mod_name : "<module>");
        }
        return YK_VM_COMPAT_INCOMPATIBLE;
    }
    if (old_len == 1u) {
        if (new_len != 1u) {
            if (reason != NULL && reason_cap > 0u) {
                snprintf(reason, reason_cap, "ambiguous %s '%s' in module '%s': new version introduces multiple declarations with identical signature and captures", what, name, mod_name != NULL ? mod_name : "<module>");
            }
            return YK_VM_COMPAT_INCOMPATIBLE;
        }
        uint32_t oi = old_idxs[0];
        uint32_t ni = new_idxs[0];
        if ((old_ambig != NULL && old_ambig[oi] != 0u) || (new_ambig != NULL && new_ambig[ni] != 0u)) {
            if (old_outer[oi] == 0ULL || old_outer[oi] != new_outer[ni] || old_self[oi] == 0ULL || old_self[oi] != new_self[ni]) {
                if (reason != NULL && reason_cap > 0u) {
                    snprintf(reason, reason_cap, "ambiguous %s '%s' in module '%s': capture declaration cannot be uniquely matched across versions", what, name, mod_name != NULL ? mod_name : "<module>");
                }
                return YK_VM_COMPAT_INCOMPATIBLE;
            }
        }
        partner[oi] = ni;
        old_matched[oi] = 1u;
        new_matched[ni] = 1u;
        return YK_VM_COMPAT_OK;
    }
    if (new_len != old_len) {
        if (reason != NULL && reason_cap > 0u) {
            snprintf(reason, reason_cap, "ambiguous %s '%s' in module '%s': declaration count changed from %u to %u", what, name, mod_name != NULL ? mod_name : "<module>", (unsigned)old_len, (unsigned)new_len);
        }
        return YK_VM_COMPAT_INCOMPATIBLE;
    }
    for (uint32_t k = 0u; k < old_len; ++k) {
        uint32_t oi = old_idxs[k];
        uint32_t ni = new_idxs[k];
        if (old_outer[oi] == 0ULL || old_outer[oi] != new_outer[ni] || old_self[oi] == 0ULL || old_self[oi] != new_self[ni]) {
            if (reason != NULL && reason_cap > 0u) {
                snprintf(reason, reason_cap, "ambiguous %s '%s' in module '%s': enclosing body or entries changed with multiple identical declarations", what, name, mod_name != NULL ? mod_name : "<module>");
            }
            return YK_VM_COMPAT_INCOMPATIBLE;
        }
    }
    for (uint32_t k = 0u; k < old_len; ++k) {
        uint32_t oi = old_idxs[k];
        uint32_t ni = new_idxs[k];
        partner[oi] = ni;
        old_matched[oi] = 1u;
        new_matched[ni] = 1u;
    }
    return YK_VM_COMPAT_OK;
}

static YkVmCompatStatus judge_bucketed_types(const YkVmModule* old_mod, const YkVmModule* new_mod, uint8_t target_kind, uint8_t* old_matched, uint8_t* new_matched, uint32_t* partner, uint8_t* via_fb, char* reason, size_t reason_cap) {
    uint32_t oc = old_mod->type_count;
    uint32_t nc = new_mod->type_count;
    uint32_t* old_idxs = (uint32_t*)malloc(sizeof(uint32_t) * (oc > 0u ? oc : 1u));
    uint32_t* new_idxs = (uint32_t*)malloc(sizeof(uint32_t) * (nc > 0u ? nc : 1u));
    uint64_t* old_self = (uint64_t*)calloc(oc > 0u ? oc : 1u, sizeof(uint64_t));
    uint64_t* old_outer = (uint64_t*)calloc(oc > 0u ? oc : 1u, sizeof(uint64_t));
    uint64_t* new_self = (uint64_t*)calloc(nc > 0u ? nc : 1u, sizeof(uint64_t));
    uint64_t* new_outer = (uint64_t*)calloc(nc > 0u ? nc : 1u, sizeof(uint64_t));
    uint8_t* old_ambig = (uint8_t*)calloc(oc > 0u ? oc : 1u, 1u);
    uint8_t* new_ambig = (uint8_t*)calloc(nc > 0u ? nc : 1u, 1u);
    YkVmCompatStatus st = YK_VM_COMPAT_OK;
    if (old_idxs == NULL || new_idxs == NULL || old_self == NULL || old_outer == NULL || new_self == NULL || new_outer == NULL || old_ambig == NULL || new_ambig == NULL) {
        st = YK_VM_COMPAT_OOM;
        goto done;
    }
    for (uint32_t i = 0u; i < oc; ++i) {
        old_self[i] = old_mod->types[i].mig_self_body_hash;
        old_outer[i] = old_mod->types[i].mig_outer_body_hash;
        old_ambig[i] = (old_mod->types[i].mig_flags & YK_YKB_TFLAG_AMBIG_CAPTURE) != 0u ? 1u : 0u;
    }
    for (uint32_t i = 0u; i < nc; ++i) {
        new_self[i] = new_mod->types[i].mig_self_body_hash;
        new_outer[i] = new_mod->types[i].mig_outer_body_hash;
        new_ambig[i] = (new_mod->types[i].mig_flags & YK_YKB_TFLAG_AMBIG_CAPTURE) != 0u ? 1u : 0u;
    }
    const char* label = (target_kind == (uint8_t)YK_YKB_TMIG_ANON_OBJECT) ? "anonymous object expression" : "local type declaration";
    for (uint32_t oi = 0u; oi < oc && st == YK_VM_COMPAT_OK; ++oi) {
        if (old_matched[oi] != 0u || old_mod->types[oi].mig_kind != target_kind) {
            continue;
        }
        const char* pk = old_mod->types[oi].mig_primary_key;
        if (pk == NULL || pk[0] == '\0') {
            set_reason(reason, reason_cap, "missing identity metadata for", type_name_or(&old_mod->types[oi], "<type>"), new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
            break;
        }
        if (type_is_unproven(&old_mod->types[oi])) {
            set_reason(reason, reason_cap, "unproven type or capture contract on", type_name_or(&old_mod->types[oi], "<type>"), new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
            break;
        }
        uint32_t olen = 0u;
        for (uint32_t i = 0u; i < oc; ++i) {
            if (old_matched[i] == 0u && old_mod->types[i].mig_kind == target_kind && old_mod->types[i].mig_primary_key != NULL && strcmp(old_mod->types[i].mig_primary_key, pk) == 0) {
                old_idxs[olen++] = i;
            }
        }
        uint32_t nlen = 0u;
        for (uint32_t i = 0u; i < nc; ++i) {
            if (new_matched[i] == 0u && new_mod->types[i].mig_kind == target_kind && new_mod->types[i].mig_primary_key != NULL && strcmp(new_mod->types[i].mig_primary_key, pk) == 0) {
                new_idxs[nlen++] = i;
            }
        }
        if (nlen == 0u) {
            const char* fk = old_mod->types[oi].mig_fallback_key;
            if (fk != NULL && fk[0] != '\0') {
                uint32_t f_olen = 0u;
                for (uint32_t i = 0u; i < oc; ++i) {
                    if (old_matched[i] == 0u && old_mod->types[i].mig_kind == target_kind && strcmp(eff_fb_key(old_mod->types[i].mig_primary_key, old_mod->types[i].mig_fallback_key), fk) == 0) {
                        old_idxs[f_olen++] = i;
                    }
                }
                uint32_t f_nlen = 0u;
                for (uint32_t i = 0u; i < nc; ++i) {
                    if (new_matched[i] == 0u && new_mod->types[i].mig_kind == target_kind && strcmp(eff_fb_key(new_mod->types[i].mig_primary_key, new_mod->types[i].mig_fallback_key), fk) == 0) {
                        new_idxs[f_nlen++] = i;
                    }
                }
                if (f_nlen > 0u) {
                    olen = f_olen;
                    nlen = f_nlen;
                    for (uint32_t k = 0u; k < olen; ++k) {
                        via_fb[old_idxs[k]] = 1u;
                    }
                }
            }
        }
        st = match_bucket_indices(old_idxs, olen, new_idxs, nlen, old_self, old_outer, old_ambig, new_self, new_outer, new_ambig, partner, old_matched, new_matched, label, type_name_or(&old_mod->types[oi], "<type>"), new_mod->name, reason,
                                  reason_cap);
    }
done:
    free(old_idxs);
    free(new_idxs);
    free(old_self);
    free(old_outer);
    free(new_self);
    free(new_outer);
    free(old_ambig);
    free(new_ambig);
    return st;
}

/* 热替换 B：静态严格核对全部既有类型（含局部与匿名声明），删除、不兼容、拆分及身份歧义一律拒绝 */
static YkVmCompatStatus judge_types(const YkVmModule* old_mod, const YkVmModule* new_mod, YkVmCompatScopeFn in_scope, void* scope_ctx, YkVmCompatPlan* plan, uint32_t* old_type_to_new, char* reason, size_t reason_cap) {
    uint32_t oc = old_mod->type_count;
    uint32_t nc = new_mod->type_count;
    uint8_t* old_matched = (uint8_t*)calloc(oc > 0u ? oc : 1u, 1u);
    uint8_t* new_matched = (uint8_t*)calloc(nc > 0u ? nc : 1u, 1u);
    uint8_t* via_fb = (uint8_t*)calloc(oc > 0u ? oc : 1u, 1u);
    YkVmCompatStatus st = YK_VM_COMPAT_OK;
    if (old_matched == NULL || new_matched == NULL || via_fb == NULL) {
        st = YK_VM_COMPAT_OOM;
        goto done;
    }
    pair_all(&g_type_keys, old_mod, oc, new_mod, nc, old_matched, new_matched, old_type_to_new, NULL, via_fb, skip_non_unique_types);
    st = judge_bucketed_types(old_mod, new_mod, (uint8_t)YK_YKB_TMIG_LOCAL_NOMINAL, old_matched, new_matched, old_type_to_new, via_fb, reason, reason_cap);
    if (st == YK_VM_COMPAT_OK) {
        st = judge_bucketed_types(old_mod, new_mod, (uint8_t)YK_YKB_TMIG_ANON_OBJECT, old_matched, new_matched, old_type_to_new, via_fb, reason, reason_cap);
    }

    for (uint32_t oti = 0u; oti < oc && st == YK_VM_COMPAT_OK; ++oti) {
        const YkVmTypeEntry* ote = &old_mod->types[oti];
        uint32_t nti = old_type_to_new[oti];
        uint8_t mk = ote->mig_kind;
        if (mk == (uint8_t)YK_YKB_TMIG_NOMINAL || mk == (uint8_t)YK_YKB_TMIG_LOCAL_NOMINAL) {
            if (nti != UINT32_MAX) {
                const YkVmTypeEntry* nte = &new_mod->types[nti];
                if (type_is_unproven(ote) || type_is_unproven(nte)) {
                    set_reason(reason, reason_cap, "unproven type contract on", type_name_or(ote, "<type>"), new_mod->name);
                    st = YK_VM_COMPAT_INCOMPATIBLE;
                    break;
                }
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
            } else if (mk == (uint8_t)YK_YKB_TMIG_LOCAL_NOMINAL || in_scope == NULL || in_scope(scope_ctx, ote->mig_primary_key, old_mod->name)) {
                set_reason(reason, reason_cap, ote->desc.kind == YK_TYPE_INTERFACE ? "cannot delete existing interface" : "cannot delete existing type", type_name_or(ote, "<type>"), new_mod->name);
                st = YK_VM_COMPAT_INCOMPATIBLE;
            }
        } else if (mk == (uint8_t)YK_YKB_TMIG_ANON_OBJECT) {
            if (nti == UINT32_MAX) {
                set_reason(reason, reason_cap, "cannot delete existing anonymous object expression", type_name_or(ote, "<object>"), new_mod->name);
                st = YK_VM_COMPAT_INCOMPATIBLE;
            } else {
                if (type_is_unproven(ote) || type_is_unproven(&new_mod->types[nti])) {
                    set_reason(reason, reason_cap, "unproven type or capture contract on", type_name_or(ote, "<object>"), new_mod->name);
                    st = YK_VM_COMPAT_INCOMPATIBLE;
                    break;
                }
                const char* why = class_dispatch_incompatibility(old_mod, ote, new_mod, &new_mod->types[nti], 1);
                if (why != NULL) {
                    set_reason(reason, reason_cap, why, type_name_or(ote, "<object>"), new_mod->name);
                    st = YK_VM_COMPAT_INCOMPATIBLE;
                } else if (ote->desc.heap_size > 0u && !push_td_pair(plan, oti, nti)) {
                    st = YK_VM_COMPAT_OOM;
                }
            }
        } else if (mk == (uint8_t)YK_YKB_TMIG_STRUCTURAL || mk == (uint8_t)YK_YKB_TMIG_VAR_BOX || mk == (uint8_t)YK_YKB_TMIG_SAM_WRAPPER) {
            if (nti != UINT32_MAX) {
                if (!layout_compatible(ote, &new_mod->types[nti])) {
                    set_reason(reason, reason_cap, "incompatible layout change on type", type_name_or(ote, "<type>"), new_mod->name);
                    st = YK_VM_COMPAT_INCOMPATIBLE;
                } else {
                    int skip_null_cls_ptr = (ote->desc.kind == YK_TYPE_CLASS && ote->desc.heap_size == 0u);
                    if (!skip_null_cls_ptr && !push_td_pair(plan, oti, nti)) {
                        st = YK_VM_COMPAT_OOM;
                    }
                }
            }
        }
    }

    /* 热替换 B：静态拒绝新增与旧名义类共享 type_id 的拆分泛型描述符（不依赖是否仍有存活对象） */
    for (uint32_t nti = 0u; nti < nc && st == YK_VM_COMPAT_OK; ++nti) {
        const YkVmTypeEntry* nte = &new_mod->types[nti];
        if (new_matched[nti] != 0u || nte->mig_kind != (uint8_t)YK_YKB_TMIG_NOMINAL || nte->desc.kind != YK_TYPE_CLASS || nte->desc.heap_size == 0u || nte->desc.type_id == 0ULL) {
            continue;
        }
        for (uint32_t oti = 0u; oti < oc; ++oti) {
            const YkVmTypeEntry* ote = &old_mod->types[oti];
            if (ote->mig_kind == (uint8_t)YK_YKB_TMIG_NOMINAL && ote->desc.kind == YK_TYPE_CLASS && ote->desc.heap_size > 0u && ote->desc.type_id == nte->desc.type_id) {
                snprintf(reason, reason_cap, "incompatible generic dispatch descriptor split on '%s' in module '%s'", type_name_or(nte, "<class>"), new_mod->name);
                st = YK_VM_COMPAT_INCOMPATIBLE;
                break;
            }
        }
    }
done:
    free(old_matched);
    free(new_matched);
    free(via_fb);
    return st;
}

static int func_skip_deletion(const YkVmModule* old_mod, uint32_t ofi, YkVmCompatScopeFn in_scope, void* scope_ctx) {
    if ((int32_t)ofi == old_mod->init_func_index) {
        return 1;
    }
    const YkVmFunction* ofn = &old_mod->funcs[ofi];
    if ((ofn->mig_flags & (YK_YKB_FFLAG_IS_IMPORTED | YK_YKB_FFLAG_IS_PRELUDE)) != 0u) {
        return 1;
    }
    if (ofn->mig_owner_type_idx != UINT32_MAX && ofn->mig_owner_type_idx < old_mod->type_count) {
        const YkVmTypeEntry* ote = &old_mod->types[ofn->mig_owner_type_idx];
        if (ote->mig_kind == (uint8_t)YK_YKB_TMIG_NOMINAL && in_scope != NULL && !in_scope(scope_ctx, ote->mig_primary_key, old_mod->name)) {
            return 1;
        }
    }
    return 0;
}

static YkVmCompatStatus judge_bucketed_funcs(const YkVmModule* old_mod, const YkVmModule* new_mod, uint8_t target_kind, uint8_t* old_matched, uint8_t* new_matched, uint32_t* partner, YkVmCompatPlan* plan, char* reason, size_t reason_cap) {
    uint32_t oc = old_mod->func_count;
    uint32_t nc = new_mod->func_count;
    uint32_t* old_idxs = (uint32_t*)malloc(sizeof(uint32_t) * (oc > 0u ? oc : 1u));
    uint32_t* new_idxs = (uint32_t*)malloc(sizeof(uint32_t) * (nc > 0u ? nc : 1u));
    uint64_t* old_self = (uint64_t*)calloc(oc > 0u ? oc : 1u, sizeof(uint64_t));
    uint64_t* old_outer = (uint64_t*)calloc(oc > 0u ? oc : 1u, sizeof(uint64_t));
    uint64_t* new_self = (uint64_t*)calloc(nc > 0u ? nc : 1u, sizeof(uint64_t));
    uint64_t* new_outer = (uint64_t*)calloc(nc > 0u ? nc : 1u, sizeof(uint64_t));
    uint8_t* old_ambig = (uint8_t*)calloc(oc > 0u ? oc : 1u, 1u);
    uint8_t* new_ambig = (uint8_t*)calloc(nc > 0u ? nc : 1u, 1u);
    YkVmCompatStatus st = YK_VM_COMPAT_OK;
    if (old_idxs == NULL || new_idxs == NULL || old_self == NULL || old_outer == NULL || new_self == NULL || new_outer == NULL || old_ambig == NULL || new_ambig == NULL) {
        st = YK_VM_COMPAT_OOM;
        goto done;
    }
    for (uint32_t i = 0u; i < oc; ++i) {
        old_self[i] = old_mod->funcs[i].mig_self_body_hash;
        old_outer[i] = old_mod->funcs[i].mig_outer_body_hash;
        old_ambig[i] = (old_mod->funcs[i].mig_flags & YK_YKB_FFLAG_AMBIG_CAPTURE) != 0u ? 1u : 0u;
    }
    for (uint32_t i = 0u; i < nc; ++i) {
        new_self[i] = new_mod->funcs[i].mig_self_body_hash;
        new_outer[i] = new_mod->funcs[i].mig_outer_body_hash;
        new_ambig[i] = (new_mod->funcs[i].mig_flags & YK_YKB_FFLAG_AMBIG_CAPTURE) != 0u ? 1u : 0u;
    }
    const char* label = (target_kind == (uint8_t)YK_YKB_FN_LAMBDA) ? "anonymous lambda" : (target_kind == (uint8_t)YK_YKB_FN_LOCAL ? "local function" : "function reference adapter");
    for (uint32_t oi = 0u; oi < oc && st == YK_VM_COMPAT_OK; ++oi) {
        if ((int32_t)oi == old_mod->init_func_index || old_matched[oi] != 0u || old_mod->funcs[oi].mig_closure_kind != target_kind) {
            continue;
        }
        const char* pk = old_mod->funcs[oi].mig_primary_key;
        if (pk == NULL || pk[0] == '\0') {
            set_reason(reason, reason_cap, "missing identity metadata for", func_name_or(&old_mod->funcs[oi]), new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
            break;
        }
        if (func_is_unproven(&old_mod->funcs[oi])) {
            set_reason(reason, reason_cap, "unproven signature or capture contract on", func_name_or(&old_mod->funcs[oi]), new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
            break;
        }
        uint32_t olen = 0u;
        for (uint32_t i = 0u; i < oc; ++i) {
            if ((int32_t)i != old_mod->init_func_index && old_matched[i] == 0u && old_mod->funcs[i].mig_closure_kind == target_kind && old_mod->funcs[i].mig_primary_key != NULL && strcmp(old_mod->funcs[i].mig_primary_key, pk) == 0) {
                old_idxs[olen++] = i;
            }
        }
        uint32_t nlen = 0u;
        for (uint32_t i = 0u; i < nc; ++i) {
            if ((int32_t)i != new_mod->init_func_index && new_matched[i] == 0u && new_mod->funcs[i].mig_closure_kind == target_kind && new_mod->funcs[i].mig_primary_key != NULL && strcmp(new_mod->funcs[i].mig_primary_key, pk) == 0) {
                new_idxs[nlen++] = i;
            }
        }
        if (nlen == 0u) {
            const char* fk = old_mod->funcs[oi].mig_fallback_key;
            if (fk != NULL && fk[0] != '\0') {
                uint32_t f_olen = 0u;
                for (uint32_t i = 0u; i < oc; ++i) {
                    if ((int32_t)i != old_mod->init_func_index && old_matched[i] == 0u && old_mod->funcs[i].mig_closure_kind == target_kind &&
                        strcmp(eff_fb_key(old_mod->funcs[i].mig_primary_key, old_mod->funcs[i].mig_fallback_key), fk) == 0) {
                        old_idxs[f_olen++] = i;
                    }
                }
                uint32_t f_nlen = 0u;
                for (uint32_t i = 0u; i < nc; ++i) {
                    if ((int32_t)i != new_mod->init_func_index && new_matched[i] == 0u && new_mod->funcs[i].mig_closure_kind == target_kind &&
                        strcmp(eff_fb_key(new_mod->funcs[i].mig_primary_key, new_mod->funcs[i].mig_fallback_key), fk) == 0) {
                        new_idxs[f_nlen++] = i;
                    }
                }
                if (f_nlen > 0u) {
                    olen = f_olen;
                    nlen = f_nlen;
                }
            }
        }
        st = match_bucket_indices(old_idxs, olen, new_idxs, nlen, old_self, old_outer, old_ambig, new_self, new_outer, new_ambig, partner, old_matched, new_matched, label, func_name_or(&old_mod->funcs[oi]), new_mod->name, reason,
                                  reason_cap);
        for (uint32_t k = 0u; k < olen && st == YK_VM_COMPAT_OK; ++k) {
            uint32_t ofi = old_idxs[k];
            uint32_t nfi = partner[ofi];
            const YkVmFunction* ofn = &old_mod->funcs[ofi];
            const YkVmFunction* nfn = &new_mod->funcs[nfi];
            if (func_is_unproven(ofn) || func_is_unproven(nfn)) {
                set_reason(reason, reason_cap, "unproven signature or capture contract on", func_name_or(ofn), new_mod->name);
                st = YK_VM_COMPAT_INCOMPATIBLE;
                break;
            }
            if (!same_call_contract(old_mod, ofn, new_mod, nfn)) {
                set_reason(reason, reason_cap, "incompatible signature or capture contract change on", func_name_or(ofn), new_mod->name);
                st = YK_VM_COMPAT_INCOMPATIBLE;
                break;
            }
            if (target_kind == (uint8_t)YK_YKB_FN_LAMBDA || target_kind == (uint8_t)YK_YKB_FN_FREF_ADAPTER) {
                int env_match = ((ofn->mig_closure_env_type_idx == UINT32_MAX) == (nfn->mig_closure_env_type_idx == UINT32_MAX)) && (ofn->mig_closure_env_layout_hash == nfn->mig_closure_env_layout_hash);
                if (env_match && ofn->mig_closure_env_type_idx != UINT32_MAX) {
                    env_match = layout_compatible(&old_mod->types[ofn->mig_closure_env_type_idx], &new_mod->types[nfn->mig_closure_env_type_idx]);
                }
                int sig_match = (ofn->closure_type_sig != NULL && ofn->closure_type_sig[0] != '\0' && nfn->closure_type_sig != NULL && nfn->closure_type_sig[0] != '\0' && strcmp(ofn->closure_type_sig, nfn->closure_type_sig) == 0);
                if (!env_match || !sig_match) {
                    set_reason(reason, reason_cap, "incompatible closure signature or capture layout change on", func_name_or(ofn), new_mod->name);
                    st = YK_VM_COMPAT_INCOMPATIBLE;
                    break;
                }
                plan->closure_func_map[ofi] = nfi;
                if (ofn->mig_closure_env_type_idx != UINT32_MAX && !push_td_pair(plan, ofn->mig_closure_env_type_idx, nfn->mig_closure_env_type_idx)) {
                    st = YK_VM_COMPAT_OOM;
                    break;
                }
            }
        }
    }
done:
    free(old_idxs);
    free(new_idxs);
    free(old_self);
    free(old_outer);
    free(new_self);
    free(new_outer);
    free(old_ambig);
    free(new_ambig);
    return st;
}

/* 热替换 B：全部非导入/非 prelude 的既有函数、成员、局部函数、匿名 Lambda 与函数引用必须唯一兼容配对 */
static YkVmCompatStatus judge_funcs(const YkVmModule* old_mod, const YkVmModule* new_mod, YkVmCompatScopeFn in_scope, void* scope_ctx, const uint32_t* old_type_to_new, YkVmCompatPlan* plan, char* reason, size_t reason_cap) {
    uint32_t oc = old_mod->func_count;
    uint32_t nc = new_mod->func_count;
    uint8_t* old_matched = (uint8_t*)calloc(oc > 0u ? oc : 1u, 1u);
    uint8_t* new_matched = (uint8_t*)calloc(nc > 0u ? nc : 1u, 1u);
    uint32_t* partner = alloc_unmapped(oc);
    YkVmCompatStatus st = YK_VM_COMPAT_OK;
    if (old_matched == NULL || new_matched == NULL || partner == NULL) {
        st = YK_VM_COMPAT_OOM;
        goto done;
    }

    /* 1a. 先配对归属局部类型与匿名对象的成员函数（严格限定在已唯一配对的宿主类型对内） */
    for (uint32_t ofi = 0u; ofi < oc && st == YK_VM_COMPAT_OK; ++ofi) {
        const YkVmFunction* ofn = &old_mod->funcs[ofi];
        if (func_skip_deletion(old_mod, ofi, in_scope, scope_ctx) || ofn->mig_closure_kind != (uint8_t)YK_YKB_FN_NORMAL) {
            continue;
        }
        if (ofn->mig_owner_type_idx == UINT32_MAX || ofn->mig_owner_type_idx >= old_mod->type_count) {
            continue;
        }
        uint8_t omk = old_mod->types[ofn->mig_owner_type_idx].mig_kind;
        if (omk != (uint8_t)YK_YKB_TMIG_ANON_OBJECT && omk != (uint8_t)YK_YKB_TMIG_LOCAL_NOMINAL) {
            continue;
        }
        uint32_t new_owner = old_type_to_new[ofn->mig_owner_type_idx];
        uint32_t found = UINT32_MAX;
        const char* pk = ofn->mig_primary_key;
        const char* fk = eff_fb_key(pk, ofn->mig_fallback_key);
        for (uint32_t nfi = 0u; nfi < nc; ++nfi) {
            const YkVmFunction* nfn = &new_mod->funcs[nfi];
            if ((int32_t)nfi == new_mod->init_func_index || new_matched[nfi] != 0u || nfn->mig_closure_kind != (uint8_t)YK_YKB_FN_NORMAL || nfn->mig_owner_type_idx != new_owner) {
                continue;
            }
            if ((pk != NULL && pk[0] != '\0' && nfn->mig_primary_key != NULL && nfn->mig_primary_key[0] != '\0' && strcmp(pk, nfn->mig_primary_key) == 0) ||
                (fk != NULL && fk[0] != '\0' && eff_fb_key(nfn->mig_primary_key, nfn->mig_fallback_key)[0] != '\0' && strcmp(fk, eff_fb_key(nfn->mig_primary_key, nfn->mig_fallback_key)) == 0)) {
                found = nfi;
                break;
            }
        }
        if (found == UINT32_MAX) {
            set_reason(reason, reason_cap, "cannot delete or change signature of member function", func_name_or(ofn), new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
            break;
        }
        partner[ofi] = found;
        old_matched[ofi] = 1u;
        new_matched[found] = 1u;
        const YkVmFunction* nfn = &new_mod->funcs[found];
        if (func_is_unproven(ofn) || func_is_unproven(nfn)) {
            set_reason(reason, reason_cap, "unproven signature or witness contract on", func_name_or(ofn), new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
        } else if (!same_call_contract(old_mod, ofn, new_mod, nfn)) {
            set_reason(reason, reason_cap, "incompatible signature or witness contract change on", func_name_or(ofn), new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
        }
    }

    /* 1b. 配对普通顶层与名义类型成员函数 */
    for (uint32_t ofi = 0u; ofi < oc && st == YK_VM_COMPAT_OK; ++ofi) {
        if (old_matched[ofi] != 0u || func_skip_deletion(old_mod, ofi, in_scope, scope_ctx) || old_mod->funcs[ofi].mig_closure_kind != (uint8_t)YK_YKB_FN_NORMAL) {
            continue;
        }
        const YkVmFunction* ofn = &old_mod->funcs[ofi];
        const char* pk = ofn->mig_primary_key;
        if (pk == NULL || pk[0] == '\0') {
            continue;
        }
        for (uint32_t nfi = 0u; nfi < nc; ++nfi) {
            const YkVmFunction* nfn = &new_mod->funcs[nfi];
            if ((int32_t)nfi != new_mod->init_func_index && new_matched[nfi] == 0u && nfn->mig_closure_kind == (uint8_t)YK_YKB_FN_NORMAL && (nfn->mig_flags & (YK_YKB_FFLAG_IS_IMPORTED | YK_YKB_FFLAG_IS_PRELUDE)) == 0u &&
                nfn->mig_primary_key != NULL && strcmp(pk, nfn->mig_primary_key) == 0) {
                partner[ofi] = nfi;
                old_matched[ofi] = 1u;
                new_matched[nfi] = 1u;
                break;
            }
        }
    }
    for (uint32_t ofi = 0u; ofi < oc && st == YK_VM_COMPAT_OK; ++ofi) {
        if (old_matched[ofi] != 0u || func_skip_deletion(old_mod, ofi, in_scope, scope_ctx) || old_mod->funcs[ofi].mig_closure_kind != (uint8_t)YK_YKB_FN_NORMAL) {
            continue;
        }
        const YkVmFunction* ofn = &old_mod->funcs[ofi];
        const char* fk = ofn->mig_fallback_key;
        uint32_t found = UINT32_MAX;
        if (fk != NULL && fk[0] != '\0') {
            uint32_t old_cnt = 0u;
            for (uint32_t i = 0u; i < oc; ++i) {
                if ((i == ofi || old_matched[i] == 0u) && !func_skip_deletion(old_mod, i, in_scope, scope_ctx) && old_mod->funcs[i].mig_closure_kind == (uint8_t)YK_YKB_FN_NORMAL &&
                    strcmp(eff_fb_key(old_mod->funcs[i].mig_primary_key, old_mod->funcs[i].mig_fallback_key), fk) == 0) {
                    ++old_cnt;
                }
            }
            uint32_t new_cnt = 0u;
            if (old_cnt == 1u) {
                for (uint32_t nfi = 0u; nfi < nc; ++nfi) {
                    const YkVmFunction* nfn = &new_mod->funcs[nfi];
                    if ((int32_t)nfi != new_mod->init_func_index && new_matched[nfi] == 0u && nfn->mig_closure_kind == (uint8_t)YK_YKB_FN_NORMAL && (nfn->mig_flags & (YK_YKB_FFLAG_IS_IMPORTED | YK_YKB_FFLAG_IS_PRELUDE)) == 0u &&
                        strcmp(eff_fb_key(nfn->mig_primary_key, nfn->mig_fallback_key), fk) == 0) {
                        found = nfi;
                        ++new_cnt;
                    }
                }
            }
            if (old_cnt != 1u || new_cnt != 1u) {
                found = UINT32_MAX;
            }
        }
        if (found == UINT32_MAX) {
            set_reason(reason, reason_cap, "cannot delete or change signature of existing function", func_name_or(ofn), new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
            break;
        }
        partner[ofi] = found;
        old_matched[ofi] = 1u;
        new_matched[found] = 1u;
    }
    for (uint32_t ofi = 0u; ofi < oc && st == YK_VM_COMPAT_OK; ++ofi) {
        if (old_matched[ofi] == 0u || old_mod->funcs[ofi].mig_closure_kind != (uint8_t)YK_YKB_FN_NORMAL) {
            continue;
        }
        const YkVmFunction* ofn = &old_mod->funcs[ofi];
        const YkVmFunction* nfn = &new_mod->funcs[partner[ofi]];
        if (func_is_unproven(ofn) || func_is_unproven(nfn)) {
            set_reason(reason, reason_cap, "unproven signature or witness contract on", func_name_or(ofn), new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
        } else if (!same_call_contract(old_mod, ofn, new_mod, nfn)) {
            set_reason(reason, reason_cap, "incompatible signature or witness contract change on", func_name_or(ofn), new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
        }
    }

    /* 2. 配对匿名 Lambda、局部函数与函数引用适配器 */
    if (st == YK_VM_COMPAT_OK) {
        st = judge_bucketed_funcs(old_mod, new_mod, (uint8_t)YK_YKB_FN_LAMBDA, old_matched, new_matched, partner, plan, reason, reason_cap);
    }
    if (st == YK_VM_COMPAT_OK) {
        st = judge_bucketed_funcs(old_mod, new_mod, (uint8_t)YK_YKB_FN_LOCAL, old_matched, new_matched, partner, plan, reason, reason_cap);
    }
    if (st == YK_VM_COMPAT_OK) {
        st = judge_bucketed_funcs(old_mod, new_mod, (uint8_t)YK_YKB_FN_FREF_ADAPTER, old_matched, new_matched, partner, plan, reason, reason_cap);
    }
    /* 3. 在签名、捕获与结构契约全部配对通过后，统一复核所有配对执行体的共享泛型体更新安全性 */
    for (uint32_t ofi = 0u; ofi < oc && st == YK_VM_COMPAT_OK; ++ofi) {
        if (old_matched[ofi] == 0u || partner[ofi] == UINT32_MAX) {
            continue;
        }
        const YkVmFunction* ofn = &old_mod->funcs[ofi];
        const YkVmFunction* nfn = &new_mod->funcs[partner[ofi]];
        if (func_body_update_unproven(ofn, nfn)) {
            set_reason(reason, reason_cap, "unproven shared generic body update on", func_name_or(ofn), new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
        }
    }
    /* 新入口没有可沿用的旧前提，即便由既有闭包或接口间接进入也须独立成立 */
    for (uint32_t i = 0u; i < nc && st == YK_VM_COMPAT_OK; ++i) {
        const YkVmFunction* fn = &new_mod->funcs[i];
        if (!new_matched[i] && (fn->mig_flags & (YK_YKB_FFLAG_IS_IMPORTED | YK_YKB_FFLAG_IS_PRELUDE)) == 0u && (fn->mig_flags & YK_YKB_FFLAG_UNPROVEN_BODY) != 0u) {
            set_reason(reason, reason_cap, "unproven shared generic body update on", func_name_or(fn), new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
        }
    }
done:
    free(old_matched);
    free(new_matched);
    free(partner);
    return st;
}

/* 既有顶层变量（含 @Native val 与 lateinit）不得删除，且种类（含 val/var）、类型键与布局必须一致 */
static YkVmCompatStatus judge_globals(const YkVmModule* old_mod, const YkVmModule* new_mod, YkVmCompatPlan* plan, char* reason, size_t reason_cap) {
    uint8_t* old_matched = (uint8_t*)calloc(old_mod->global_count > 0u ? old_mod->global_count : 1u, 1u);
    uint8_t* new_matched = (uint8_t*)calloc(new_mod->global_count > 0u ? new_mod->global_count : 1u, 1u);
    uint32_t* old_to_new = alloc_unmapped(old_mod->global_count);
    if (old_matched == NULL || new_matched == NULL || old_to_new == NULL) {
        free(old_matched);
        free(new_matched);
        free(old_to_new);
        return YK_VM_COMPAT_OOM;
    }
    pair_all(&g_global_keys, old_mod, old_mod->global_count, new_mod, new_mod->global_count, old_matched, new_matched, old_to_new, plan->new_global_from_old, NULL, NULL);
    free(old_matched);
    free(new_matched);
    YkVmCompatStatus st = YK_VM_COMPAT_OK;
    for (uint32_t ogi = 0u; ogi < old_mod->global_count; ++ogi) {
        uint32_t ngi = old_to_new[ogi];
        const YkVmGlobalDesc* og = &old_mod->global_descs[ogi];
        if (ngi == UINT32_MAX) {
            set_reason(reason, reason_cap, "cannot delete existing top-level variable", og->name != NULL ? og->name : "<global>", new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
            break;
        }
        const YkVmGlobalDesc* ng = &new_mod->global_descs[ngi];
        if ((og->mig_flags & YK_YKB_GFLAG_UNPROVEN_CONTRACT) != 0u || (ng->mig_flags & YK_YKB_GFLAG_UNPROVEN_CONTRACT) != 0u || og->mig_type_key == NULL || og->mig_type_key[0] == '\0' || ng->mig_type_key == NULL ||
            ng->mig_type_key[0] == '\0' || key_is_unproven(og->mig_type_key) || key_is_unproven(ng->mig_type_key)) {
            set_reason(reason, reason_cap, "unproven type contract on existing top-level variable", ng->name != NULL ? ng->name : "<global>", new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
            break;
        }
        const YkTypeDesc* otd = &old_mod->types[old_mod->global_type_indices[ogi]].desc;
        const YkTypeDesc* ntd = &new_mod->types[new_mod->global_type_indices[ngi]].desc;
        int kind_ok = (og->is_native_val == ng->is_native_val) && ((og->mig_flags & (YK_YKB_GFLAG_IS_VAL | YK_YKB_GFLAG_IS_LATEINIT)) == (ng->mig_flags & (YK_YKB_GFLAG_IS_VAL | YK_YKB_GFLAG_IS_LATEINIT)));
        if (kind_ok && og->is_native_val != 0u) {
            kind_ok = (og->native_name != NULL && ng->native_name != NULL && strcmp(og->native_name, ng->native_name) == 0);
        }
        int type_ok = (og->mig_type_key != NULL && ng->mig_type_key != NULL && strcmp(og->mig_type_key, ng->mig_type_key) == 0) && (og->mig_layout_hash == ng->mig_layout_hash) && (otd->kind == ntd->kind) &&
                      (is_agg_kind(otd->kind) == is_agg_kind(ntd->kind)) && (otd->size == ntd->size);
        if (!kind_ok || !type_ok) {
            set_reason(reason, reason_cap, "incompatible type or kind change on existing top-level variable", ng->name != NULL ? ng->name : "<global>", new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
            break;
        }
    }
    free(old_to_new);
    return st;
}

static YkVmCompatStatus judge_singletons(const YkVmModule* old_mod, const YkVmModule* new_mod, const uint32_t* old_type_to_new, YkVmCompatPlan* plan, char* reason, size_t reason_cap) {
    uint8_t* old_s = (uint8_t*)calloc(old_mod->singleton_count > 0u ? old_mod->singleton_count : 1u, 1u);
    uint8_t* new_s = (uint8_t*)calloc(new_mod->singleton_count > 0u ? new_mod->singleton_count : 1u, 1u);
    uint32_t* old_to_new = alloc_unmapped(old_mod->singleton_count);
    if (old_s == NULL || new_s == NULL || old_to_new == NULL) {
        free(old_s);
        free(new_s);
        free(old_to_new);
        return YK_VM_COMPAT_OOM;
    }
    pair_all(&g_singleton_keys, old_mod, old_mod->singleton_count, new_mod, new_mod->singleton_count, old_s, new_s, old_to_new, plan->new_singleton_from_old, NULL, NULL);
    free(old_s);
    free(new_s);
    YkVmCompatStatus st = YK_VM_COMPAT_OK;
    for (uint32_t osi = 0u; osi < old_mod->singleton_count; ++osi) {
        uint32_t nsi = old_to_new[osi];
        const YkVmSingleton* os = &old_mod->singletons[osi];
        if (nsi == UINT32_MAX) {
            set_reason(reason, reason_cap, "cannot delete existing singleton", os->name != NULL ? os->name : "<object>", new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
            break;
        }
        const YkVmSingleton* ns = &new_mod->singletons[nsi];
        if (os->type_idx >= old_mod->type_count || old_type_to_new[os->type_idx] != ns->type_idx) {
            set_reason(reason, reason_cap, "incompatible singleton type identity change on", os->name != NULL ? os->name : "<object>", new_mod->name);
            st = YK_VM_COMPAT_INCOMPATIBLE;
            break;
        }
    }
    free(old_to_new);
    return st;
}

/* 即使当前没有调用者或活跃实例，已有公开契约也不能消失 */
static YkVmCompatStatus judge_exports(const YkVmModule* old_mod, const YkVmModule* new_mod, char* reason, size_t reason_cap) {
    for (uint32_t i = 0; i < old_mod->export_type_contract_count; ++i) {
        const YkVmContractEntry* old = &old_mod->export_type_contracts[i];
        uint32_t j = 0;
        for (; j < new_mod->export_type_contract_count; ++j) {
            const YkVmContractEntry* next = &new_mod->export_type_contracts[j];
            if (strcmp(old->key, next->key) == 0 && old->hash == next->hash)
                break;
        }
        if (j == new_mod->export_type_contract_count) {
            set_reason(reason, reason_cap, "incompatible exported type layout or visibility change on", old->key, new_mod->name);
            return YK_VM_COMPAT_INCOMPATIBLE;
        }
    }
    for (uint32_t i = 0; i < old_mod->export_func_count; ++i) {
        const YkVmExportFunc* old = &old_mod->export_funcs[i];
        uint32_t j = 0;
        for (; j < new_mod->export_func_count; ++j) {
            const YkVmExportFunc* next = &new_mod->export_funcs[j];
            if (strcmp(old->symbol_key, next->symbol_key) == 0 && old->sig_hash == next->sig_hash)
                break;
        }
        if (j == new_mod->export_func_count) {
            set_reason(reason, reason_cap, "incompatible exported function signature or visibility change on", old->symbol_key, new_mod->name);
            return YK_VM_COMPAT_INCOMPATIBLE;
        }
    }
    /* @PublishedApi 可能保留链接符号，不能据此推断仍可由宿主调用 */
    for (uint32_t i = 0; i < old_mod->host_func_count; ++i) {
        const char* key = old_mod->host_funcs[i].export_symbol_key;
        if (!key)
            continue;
        uint32_t j = 0;
        for (; j < new_mod->host_func_count; ++j) {
            const char* next = new_mod->host_funcs[j].export_symbol_key;
            if (next && strcmp(key, next) == 0)
                break;
        }
        if (j == new_mod->host_func_count) {
            set_reason(reason, reason_cap, "incompatible host function visibility change on", key, new_mod->name);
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
    out_plan->new_global_from_old = alloc_unmapped(new_mod->global_count);
    out_plan->new_singleton_from_old = alloc_unmapped(new_mod->singleton_count);
    uint32_t* old_type_to_new = alloc_unmapped(old_mod->type_count);
    YkVmCompatStatus st = YK_VM_COMPAT_OK;
    if (out_plan->closure_func_map == NULL || out_plan->new_global_from_old == NULL || out_plan->new_singleton_from_old == NULL || old_type_to_new == NULL) {
        st = YK_VM_COMPAT_OOM;
    }
    if (st == YK_VM_COMPAT_OK) {
        st = judge_types(old_mod, new_mod, in_scope, scope_ctx, out_plan, old_type_to_new, reason, reason_cap);
    }
    if (st == YK_VM_COMPAT_OK) {
        st = judge_funcs(old_mod, new_mod, in_scope, scope_ctx, old_type_to_new, out_plan, reason, reason_cap);
    }
    if (st == YK_VM_COMPAT_OK) {
        st = judge_globals(old_mod, new_mod, out_plan, reason, reason_cap);
    }
    if (st == YK_VM_COMPAT_OK) {
        st = judge_singletons(old_mod, new_mod, old_type_to_new, out_plan, reason, reason_cap);
    }
    if (st == YK_VM_COMPAT_OK)
        st = judge_exports(old_mod, new_mod, reason, reason_cap);
    free(old_type_to_new);
    if (st == YK_VM_COMPAT_OOM && reason != NULL && reason_cap > 0u) {
        snprintf(reason, reason_cap, "out of memory checking hot-replace compatibility of module '%s'", new_mod->name != NULL ? new_mod->name : "<module>");
    }
    if (st != YK_VM_COMPAT_OK) {
        ykvm_compat_free_plan(out_plan);
    }
    return st;
}
