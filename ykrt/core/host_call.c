#include "core/host_call.h"
#include "core/hot_swap_txn.h"
#include "core/module_instance.h"
#include "core/type_sig.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct YkFuncHandle {
    YkSpace* owner_space;
    int is_aot;
    const YkModuleDesc* aot_desc;
    char* module_name;
    char* qualified_name;
    char* export_symbol_key;
    uint64_t sig_hash;
    uint32_t param_count;
    char** param_type_sigs;
    uint8_t* param_is_pod_prim;
    size_t* param_offsets;
    char* ret_type_sig;
    uint8_t is_void_ret;
    /* 候选初始化期间取得的句柄记录事务号；事务回滚后永久失效，不再随同名函数重新生效 */
    uint8_t failed;
    uint64_t txn_id;
};

static size_t align_up_sz(size_t v, size_t a) {
    if (a <= 1u) {
        return v;
    }
    return (v + a - 1u) & ~(a - 1u);
}

static char* dup_str_len(const char* s, size_t n) {
    if (s == NULL) {
        return NULL;
    }
    char* out = (char*)malloc(n + 1u);
    if (out == NULL) {
        return NULL;
    }
    if (n > 0u) {
        memcpy(out, s, n);
    }
    out[n] = '\0';
    return out;
}

static char* dup_str(const char* s) {
    return (s != NULL) ? dup_str_len(s, strlen(s)) : NULL;
}

static void free_str_array(char** arr, uint32_t count) {
    if (arr == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < count; ++i) {
        free(arr[i]);
    }
    free(arr);
}

static int dup_str_array(const char* const* src, uint32_t count, char*** out_dst) {
    *out_dst = NULL;
    if (count == 0u) {
        return 1;
    }
    if (src == NULL) {
        return 0;
    }
    char** dst = (char**)calloc(count, sizeof(char*));
    if (dst == NULL) {
        return 0;
    }
    for (uint32_t i = 0u; i < count; ++i) {
        if (src[i] == NULL) {
            free_str_array(dst, count);
            return 0;
        }
        dst[i] = dup_str(src[i]);
        if (dst[i] == NULL) {
            free_str_array(dst, count);
            return 0;
        }
    }
    *out_dst = dst;
    return 1;
}

static void free_func_handle_node(YkFuncHandle* h) {
    if (h == NULL) {
        return;
    }
    free(h->module_name);
    free(h->qualified_name);
    free(h->export_symbol_key);
    free_str_array(h->param_type_sigs, h->param_count);
    free(h->param_is_pod_prim);
    free(h->param_offsets);
    free(h->ret_type_sig);
    memset(h, 0, sizeof(*h));
    free(h);
}

static void free_implicit_binding_contents(YkImplicitCallBinding* b) {
    if (b == NULL) {
        return;
    }
    free(b->module_name);
    free(b->qualified_name);
    free(b->short_name);
    free_str_array(b->param_type_sigs, b->param_count);
    free(b->ret_type_sig);
    free(b->export_symbol_key);
    memset(b, 0, sizeof(*b));
}

void ykrt_host_destroy_space_bindings(YkSpace* space) {
    if (space == NULL) {
        return;
    }
    if (space->func_handles != NULL) {
        for (uint32_t i = 0u; i < space->func_handle_count; ++i) {
            free_func_handle_node(space->func_handles[i]);
        }
        free(space->func_handles);
        space->func_handles = NULL;
    }
    space->func_handle_count = 0u;
    space->func_handle_cap = 0u;

    if (space->implicit_call_bindings != NULL) {
        for (uint32_t i = 0u; i < space->implicit_call_binding_count; ++i) {
            free_implicit_binding_contents(&space->implicit_call_bindings[i]);
        }
        free(space->implicit_call_bindings);
        space->implicit_call_bindings = NULL;
    }
    space->implicit_call_binding_count = 0u;
    space->implicit_call_binding_cap = 0u;
}

static int format_fn_sig_into(const YkHostFuncSig* sig, char* stack_buf, size_t stack_cap, char** out_str, char** out_heap) {
    *out_str = NULL;
    *out_heap = NULL;
    if (sig == NULL || sig->is_val != 0u || sig->return_type == NULL || sig->return_type[0] == '\0' || sig->param_count > 65535u || (sig->param_count > 0u && sig->param_types == NULL)) {
        return 0;
    }
    size_t total = 3u + 3u + strlen(sig->return_type); /* "Fn(" + ")->" + ret */
    for (uint32_t i = 0u; i < sig->param_count; ++i) {
        if (sig->param_types[i] == NULL || sig->param_types[i][0] == '\0') {
            return 0;
        }
        if (i > 0u) {
            total += 1u;
        }
        total += strlen(sig->param_types[i]);
    }
    char* buf = stack_buf;
    if (stack_buf == NULL || total + 1u > stack_cap) {
        buf = (char*)malloc(total + 1u);
        if (buf == NULL) {
            return 0;
        }
        *out_heap = buf;
    }
    size_t w = 0u;
    memcpy(buf + w, "Fn(", 3u);
    w += 3u;
    for (uint32_t i = 0u; i < sig->param_count; ++i) {
        if (i > 0u) {
            buf[w++] = ',';
        }
        size_t plen = strlen(sig->param_types[i]);
        memcpy(buf + w, sig->param_types[i], plen);
        w += plen;
    }
    memcpy(buf + w, ")->", 3u);
    w += 3u;
    size_t rlen = strlen(sig->return_type);
    memcpy(buf + w, sig->return_type, rlen);
    w += rlen;
    buf[w] = '\0';
    if (!ykrt_is_valid_fn_type_sig(buf, w, NULL, NULL)) {
        free(*out_heap);
        *out_heap = NULL;
        return 0;
    }
    *out_str = buf;
    return 1;
}

char* ykrt_format_canonical_fn_sig(const YkHostFuncSig* sig) {
    char* str = NULL;
    char* heap = NULL;
    if (!format_fn_sig_into(sig, NULL, 0u, &str, &heap)) {
        return NULL;
    }
    return heap;
}

static int host_func_name_matches(const char* module_name, const char* query_name, const char* entry_qualified, const char* entry_short, uint8_t entry_is_root_ns) {
    if (module_name == NULL || query_name == NULL || entry_qualified == NULL || entry_short == NULL) {
        return 0;
    }
    if (strchr(query_name, '.') == NULL) {
        return (entry_is_root_ns != 0u && strcmp(entry_short, query_name) == 0) ? 1 : 0;
    }
    if (strcmp(entry_qualified, query_name) == 0) {
        return 1;
    }
    size_t mlen = strlen(module_name);
    if (!(strncmp(query_name, module_name, mlen) == 0 && query_name[mlen] == '.')) {
        size_t qlen = strlen(query_name);
        size_t eqlen = strlen(entry_qualified);
        if (eqlen == mlen + 1u + qlen && strncmp(entry_qualified, module_name, mlen) == 0 && entry_qualified[mlen] == '.' && strcmp(entry_qualified + mlen + 1u, query_name) == 0) {
            return 1;
        }
    }
    return 0;
}

static int host_param_list_matches(uint32_t param_count, const char* const* a, const char* const* b) {
    if (param_count == 0u) {
        return 1;
    }
    if (a == NULL || b == NULL) {
        return 0;
    }
    for (uint32_t i = 0u; i < param_count; ++i) {
        if (a[i] == NULL || b[i] == NULL || strcmp(a[i], b[i]) != 0) {
            return 0;
        }
    }
    return 1;
}

static YkStatus validate_host_func_sig_input(YkSpace* space, const char* func_name, const YkHostFuncSig* sig) {
    if (sig == NULL) {
        ykrt_space_format_error(space, "missing function signature for '%s'", func_name != NULL ? func_name : "<func>");
        return YK_ERR_INVALID_ARG;
    }
    if (sig->is_val != 0u || sig->return_type == NULL || sig->return_type[0] == '\0' || sig->param_count > 65535u || (sig->param_count > 0u && sig->param_types == NULL)) {
        ykrt_space_format_error(space, "invalid YkHostFuncSig for function '%s'", func_name != NULL ? func_name : "<func>");
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t pi = 0u; pi < sig->param_count; ++pi) {
        if (sig->param_types[pi] == NULL || sig->param_types[pi][0] == '\0') {
            ykrt_space_format_error(space, "empty parameter #%u type signature for function '%s'", (unsigned)pi, func_name != NULL ? func_name : "<func>");
            return YK_ERR_INVALID_ARG;
        }
        if (!ykrt_type_sig_well_formed(sig->param_types[pi], strlen(sig->param_types[pi]))) {
            ykrt_space_format_error(space, "malformed parameter #%u type signature '%s' for function '%s'", (unsigned)pi, sig->param_types[pi], func_name != NULL ? func_name : "<func>");
            return YK_ERR_INVALID_ARG;
        }
    }
    if (!ykrt_type_sig_well_formed(sig->return_type, strlen(sig->return_type))) {
        ykrt_space_format_error(space, "malformed return type signature '%s' for function '%s'", sig->return_type, func_name != NULL ? func_name : "<func>");
        return YK_ERR_INVALID_ARG;
    }
    /* 宿主调用脚本：实参宿主流向脚本，返回值脚本流向宿主；不允许的签名在解析时拒绝，函数体不会执行 */
    return ykrt_admit_func_sig(space, func_name != NULL ? func_name : "<func>", sig->param_count, sig->param_types, sig->return_type, 1);
}

static YkStatus resolve_host_export_contract(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, int* out_is_aot, const YkModuleDesc** out_aot_desc, const YkHostExportFuncDesc** out_entry,
                                             uint8_t* out_is_void_ret) {
    if (space == NULL || module_name == NULL || module_name[0] == '\0' || func_name == NULL || func_name[0] == '\0') {
        if (space != NULL) {
            ykrt_space_set_error(space, "invalid module_name or func_name");
        }
        return YK_ERR_INVALID_ARG;
    }
    YkStatus sst = validate_host_func_sig_input(space, func_name, sig);
    if (sst != YK_OK) {
        return sst;
    }

    int is_aot = 0;
    const YkModuleDesc* aot_desc = NULL;
    const YkHostExportFuncDesc* funcs = NULL;
    uint32_t func_count = 0u;
    if (!ykrt_find_loaded_host_export_funcs(space, module_name, &is_aot, &aot_desc, &funcs, &func_count)) {
        ykrt_space_format_error(space, "module '%s' is not loaded in space", module_name);
        return YK_ERR_NOT_FOUND;
    }

    uint32_t name_matches = 0u;
    uint32_t param_matches = 0u;
    uint32_t public_param_matches = 0u;
    const YkHostExportFuncDesc* matched = NULL;
    const YkHostExportFuncDesc* matched_public = NULL;

    for (uint32_t i = 0u; i < func_count; ++i) {
        const YkHostExportFuncDesc* e = &funcs[i];
        if (!host_func_name_matches(module_name, func_name, e->qualified_name, e->short_name, e->is_root_ns)) {
            continue;
        }
        ++name_matches;
        if (e->param_count == sig->param_count && host_param_list_matches(sig->param_count, e->param_type_sigs, sig->param_types)) {
            ++param_matches;
            matched = e;
            if (e->visibility == 0u) {
                ++public_param_matches;
                matched_public = e;
            }
        }
    }

    if (name_matches == 0u) {
        ykrt_space_format_error(space, "function '%s' not found in module '%s'", func_name, module_name);
        return YK_ERR_NOT_FOUND;
    }
    if (param_matches == 0u) {
        ykrt_space_format_error(space, "no overload of function '%s' in module '%s' matches the given %u parameter type(s)", func_name, module_name, (unsigned)sig->param_count);
        return YK_ERR_INVALID_ARG;
    }
    if (param_matches > 1u) {
        if (public_param_matches == 0u) {
            ykrt_space_format_error(space, "function '%s' in module '%s' is not public", matched->qualified_name, module_name);
            return YK_ERR_DENIED;
        }
        ykrt_space_format_error(space, "ambiguous overload for function '%s' in module '%s'", func_name, module_name);
        return YK_ERR_INVALID_ARG;
    }

    if (matched_public != NULL) {
        matched = matched_public;
    }
    if (matched->visibility != 0u) {
        ykrt_space_format_error(space, "function '%s' in module '%s' is not public", matched->qualified_name, module_name);
        return YK_ERR_DENIED;
    }
    if (matched->has_hidden_context != 0u || matched->export_symbol_key == NULL) {
        ykrt_space_format_error(space, "cannot bind function '%s' from host because it requires a compiler plugin hidden context parameter", matched->qualified_name);
        return YK_ERR_DENIED;
    }
    if (matched->ret_type_sig == NULL || strcmp(matched->ret_type_sig, sig->return_type) != 0) {
        ykrt_space_format_error(space, "function '%s' return type mismatch: caller expected '%s', module declares '%s'", matched->qualified_name, sig->return_type, matched->ret_type_sig != NULL ? matched->ret_type_sig : "<unknown>");
        return YK_ERR_INVALID_ARG;
    }

    YkSigAbiLayout ret_layout;
    if (!ykrt_resolve_sig_abi_layout(space, NULL, 0u, NULL, sig->return_type, strlen(sig->return_type), 0u, &ret_layout)) {
        ykrt_space_format_error(space, "cannot resolve ABI layout for return type '%s' of function '%s'", sig->return_type, matched->qualified_name);
        return YK_ERR_INVALID_ARG;
    }

    if (out_is_aot != NULL) {
        *out_is_aot = is_aot;
    }
    if (out_aot_desc != NULL) {
        *out_aot_desc = aot_desc;
    }
    if (out_entry != NULL) {
        *out_entry = matched;
    }
    if (out_is_void_ret != NULL) {
        *out_is_void_ret = (uint8_t)((strcmp(sig->return_type, "Unit") == 0 || strcmp(sig->return_type, "Nothing") == 0) ? 1u : 0u);
    }
    return YK_OK;
}

static YkStatus register_implicit_call_binding(YkSpace* space, const char* module_name, const YkHostExportFuncDesc* entry) {
    for (uint32_t i = 0u; i < space->implicit_call_binding_count; ++i) {
        const YkImplicitCallBinding* b = &space->implicit_call_bindings[i];
        if (strcmp(b->module_name, module_name) == 0 && strcmp(b->qualified_name, entry->qualified_name) == 0 && b->param_count == entry->param_count &&
            host_param_list_matches(entry->param_count, (const char* const*)b->param_type_sigs, entry->param_type_sigs) && strcmp(b->ret_type_sig, entry->ret_type_sig) == 0) {
            return YK_OK;
        }
    }
    if (space->implicit_call_binding_count >= space->implicit_call_binding_cap) {
        uint32_t new_cap = (space->implicit_call_binding_cap == 0u) ? 8u : (space->implicit_call_binding_cap * 2u);
        YkImplicitCallBinding* grown = (YkImplicitCallBinding*)realloc(space->implicit_call_bindings, sizeof(YkImplicitCallBinding) * (size_t)new_cap);
        if (grown == NULL) {
            ykrt_space_set_error(space, "out of memory registering implicit host call contract");
            return YK_ERR_OOM;
        }
        space->implicit_call_bindings = grown;
        space->implicit_call_binding_cap = new_cap;
    }
    YkImplicitCallBinding fresh;
    memset(&fresh, 0, sizeof(fresh));
    fresh.module_name = dup_str(module_name);
    fresh.qualified_name = dup_str(entry->qualified_name);
    fresh.short_name = dup_str(entry->short_name);
    fresh.is_root_ns = entry->is_root_ns;
    fresh.param_count = entry->param_count;
    fresh.ret_type_sig = dup_str(entry->ret_type_sig);
    fresh.export_symbol_key = dup_str(entry->export_symbol_key);
    fresh.sig_hash = entry->sig_hash;
    fresh.txn_id = ykrt_hot_swap_txn_id(space);
    if (fresh.module_name == NULL || fresh.qualified_name == NULL || fresh.short_name == NULL || fresh.ret_type_sig == NULL || fresh.export_symbol_key == NULL ||
        !dup_str_array(entry->param_type_sigs, entry->param_count, &fresh.param_type_sigs)) {
        free_implicit_binding_contents(&fresh);
        ykrt_space_set_error(space, "out of memory copying implicit host call contract");
        return YK_ERR_OOM;
    }
    space->implicit_call_bindings[space->implicit_call_binding_count++] = fresh;
    return YK_OK;
}

YkStatus yk_space_resolve_func(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, YkFuncHandle** out_handle) {
    if (out_handle != NULL) {
        *out_handle = NULL;
    }
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (out_handle == NULL) {
        ykrt_space_set_error(space, "out_handle cannot be null");
        return YK_ERR_INVALID_ARG;
    }

    int is_aot = 0;
    const YkModuleDesc* aot_desc = NULL;
    const YkHostExportFuncDesc* matched = NULL;
    uint8_t is_void_ret = 0u;
    YkStatus rst = resolve_host_export_contract(space, module_name, func_name, sig, &is_aot, &aot_desc, &matched, &is_void_ret);
    if (rst != YK_OK) {
        return rst;
    }

    YkFuncHandle* h = (YkFuncHandle*)calloc(1u, sizeof(YkFuncHandle));
    if (h == NULL) {
        ykrt_space_set_error(space, "out of memory allocating YkFuncHandle");
        return YK_ERR_OOM;
    }
    h->owner_space = space;
    h->txn_id = ykrt_hot_swap_txn_id(space);
    h->is_aot = is_aot;
    h->aot_desc = aot_desc;
    h->module_name = dup_str(module_name);
    h->qualified_name = dup_str(matched->qualified_name);
    h->export_symbol_key = dup_str(matched->export_symbol_key);
    h->sig_hash = matched->sig_hash;
    h->param_count = matched->param_count;
    h->ret_type_sig = dup_str(matched->ret_type_sig);
    h->is_void_ret = is_void_ret;
    if (h->module_name == NULL || h->qualified_name == NULL || h->export_symbol_key == NULL || h->ret_type_sig == NULL || !dup_str_array(matched->param_type_sigs, matched->param_count, &h->param_type_sigs)) {
        free_func_handle_node(h);
        ykrt_space_set_error(space, "out of memory initializing YkFuncHandle");
        return YK_ERR_OOM;
    }
    if (h->param_count > 0u) {
        h->param_is_pod_prim = (uint8_t*)calloc(h->param_count, sizeof(uint8_t));
        h->param_offsets = (size_t*)calloc(h->param_count, sizeof(size_t));
        if (h->param_is_pod_prim == NULL || h->param_offsets == NULL) {
            free_func_handle_node(h);
            ykrt_space_set_error(space, "out of memory allocating YkFuncHandle parameter layout table");
            return YK_ERR_OOM;
        }
        size_t off = 0u;
        for (uint32_t pi = 0u; pi < h->param_count; ++pi) {
            const char* psig = h->param_type_sigs[pi];
            size_t plen = strlen(psig);
            YkSigAbiLayout layout;
            if (!ykrt_resolve_sig_abi_layout(space, NULL, 0u, NULL, psig, plen, 0u, &layout)) {
                free_func_handle_node(h);
                ykrt_space_format_error(space, "cannot resolve ABI layout for parameter #%u ('%s') of '%s'", (unsigned)pi, psig, matched->qualified_name);
                return YK_ERR_INVALID_ARG;
            }
            uint32_t al = layout.align > 0u ? layout.align : 1u;
            uint32_t sz = layout.size > 0u ? layout.size : 1u;
            off = align_up_sz(off, (size_t)al);
            h->param_offsets[pi] = off;
            h->param_is_pod_prim[pi] = (uint8_t)(ykrt_is_builtin_pure_value_prim_sig(psig, plen, NULL, NULL) ? 1u : 0u);
            off += (size_t)sz;
        }
    }

    if (space->func_handle_count >= space->func_handle_cap) {
        uint32_t new_cap = (space->func_handle_cap == 0u) ? 8u : (space->func_handle_cap * 2u);
        YkFuncHandle** grown = (YkFuncHandle**)realloc(space->func_handles, sizeof(YkFuncHandle*) * (size_t)new_cap);
        if (grown == NULL) {
            free_func_handle_node(h);
            ykrt_space_set_error(space, "out of memory registering YkFuncHandle");
            return YK_ERR_OOM;
        }
        space->func_handles = grown;
        space->func_handle_cap = new_cap;
    }
    space->func_handles[space->func_handle_count++] = h;
    *out_handle = h;
    return YK_OK;
}

static int find_owned_handle_index(const YkSpace* space, const YkFuncHandle* handle, uint32_t* out_idx) {
    if (space == NULL || handle == NULL || space->func_handles == NULL) {
        return 0;
    }
    for (uint32_t i = 0u; i < space->func_handle_count; ++i) {
        if (space->func_handles[i] == handle) {
            if (out_idx != NULL) {
                *out_idx = i;
            }
            return 1;
        }
    }
    return 0;
}

YkStatus yk_func_handle_release(YkSpace* space, YkFuncHandle* handle) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YkStatus gst = ykrt_space_check_release_access(space);
    if (gst != YK_OK) {
        return gst;
    }
    if (handle == NULL) {
        ykrt_space_set_error(space, "handle cannot be null");
        return YK_ERR_INVALID_ARG;
    }
    uint32_t idx = 0u;
    if (!find_owned_handle_index(space, handle, &idx)) {
        ykrt_space_set_error(space, "YkFuncHandle does not belong to this space or has already been released");
        return YK_ERR_INVALID_ARG;
    }
    space->func_handles[idx] = space->func_handles[space->func_handle_count - 1u];
    --space->func_handle_count;
    free_func_handle_node(handle);
    return YK_OK;
}

YkStatus yk_func_handle_call(YkSpace* space, YkFuncHandle* handle, void* args, void* ret) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (handle == NULL) {
        ykrt_space_set_error(space, "handle cannot be null");
        return YK_ERR_INVALID_ARG;
    }
    if (!find_owned_handle_index(space, handle, NULL)) {
        ykrt_space_set_error(space, "YkFuncHandle does not belong to this space or has already been released");
        return YK_ERR_INVALID_ARG;
    }
    if (handle->failed != 0u) {
        ykrt_space_format_error(space, "function handle for '%s' was acquired during a failed hot-replace and is permanently invalid", handle->qualified_name);
        return YK_ERR_DENIED;
    }
    if (handle->param_count > 0u && args == NULL) {
        ykrt_space_format_error(space, "missing argument buffer for function '%s'", handle->qualified_name);
        return YK_ERR_INVALID_ARG;
    }
    if (handle->is_void_ret == 0u && ret == NULL) {
        ykrt_space_format_error(space, "return buffer cannot be null for non-Unit function '%s' returning '%s'", handle->qualified_name, handle->ret_type_sig);
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t pi = 0u; pi < handle->param_count; ++pi) {
        if (handle->param_is_pod_prim[pi] != 0u) {
            continue;
        }
        const char* psig = handle->param_type_sigs[pi];
        YkStatus vst = ykrt_validate_host_arg_or_error(space, handle->qualified_name, psig, strlen(psig), (const uint8_t*)args + handle->param_offsets[pi]);
        if (vst != YK_OK) {
            return vst;
        }
    }
    return ykrt_run_protected_export_call(space, handle->is_aot, handle->aot_desc, handle->module_name, handle->export_symbol_key, handle->param_count > 0u ? args : NULL, ret, NULL);
}

YkStatus yk_space_call(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, void* args, void* ret) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YkStatus tst = ykrt_space_check_thread_access(space);
    if (tst != YK_OK) {
        return tst;
    }

    int is_aot = 0;
    const YkModuleDesc* aot_desc = NULL;
    const YkHostExportFuncDesc* matched = NULL;
    uint8_t is_void_ret = 0u;
    YkStatus rst = resolve_host_export_contract(space, module_name, func_name, sig, &is_aot, &aot_desc, &matched, &is_void_ret);
    if (rst != YK_OK) {
        return rst;
    }
    /* B8-7：解析成功即按空间去重登记隐式引用，与参数核验结果及函数体是否正常返回无关 */
    YkStatus bst = register_implicit_call_binding(space, module_name, matched);
    if (bst != YK_OK) {
        return bst;
    }
    if (matched->param_count > 0u && args == NULL) {
        ykrt_space_format_error(space, "missing argument buffer for function '%s'", matched->qualified_name);
        return YK_ERR_INVALID_ARG;
    }
    if (is_void_ret == 0u && ret == NULL) {
        ykrt_space_format_error(space, "return buffer cannot be null for non-Unit function '%s' returning '%s'", matched->qualified_name, matched->ret_type_sig);
        return YK_ERR_INVALID_ARG;
    }

    size_t off = 0u;
    for (uint32_t pi = 0u; pi < matched->param_count; ++pi) {
        const char* psig = matched->param_type_sigs[pi];
        size_t plen = strlen(psig);
        YkSigAbiLayout layout;
        if (!ykrt_resolve_sig_abi_layout(space, NULL, 0u, NULL, psig, plen, 0u, &layout)) {
            ykrt_space_format_error(space, "cannot resolve ABI layout for parameter #%u ('%s') of '%s'", (unsigned)pi, psig, matched->qualified_name);
            return YK_ERR_INVALID_ARG;
        }
        uint32_t al = layout.align > 0u ? layout.align : 1u;
        uint32_t sz = layout.size > 0u ? layout.size : 1u;
        off = align_up_sz(off, (size_t)al);
        YkStatus vst = ykrt_validate_host_arg_or_error(space, matched->qualified_name, psig, plen, (const uint8_t*)args + off);
        if (vst != YK_OK) {
            return vst;
        }
        off += (size_t)sz;
    }

    return ykrt_run_protected_export_call(space, is_aot, aot_desc, module_name, matched->export_symbol_key, matched->param_count > 0u ? args : NULL, ret, NULL);
}

YkStatus yk_space_unbind_call(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (module_name == NULL || module_name[0] == '\0' || func_name == NULL || func_name[0] == '\0') {
        ykrt_space_set_error(space, "invalid module_name or func_name in yk_space_unbind_call");
        return YK_ERR_INVALID_ARG;
    }
    YkStatus sst = validate_host_func_sig_input(space, func_name, sig);
    if (sst != YK_OK) {
        return sst;
    }
    for (uint32_t i = 0u; i < space->implicit_call_binding_count; ++i) {
        YkImplicitCallBinding* b = &space->implicit_call_bindings[i];
        if (strcmp(b->module_name, module_name) != 0) {
            continue;
        }
        if (!host_func_name_matches(module_name, func_name, b->qualified_name, b->short_name, b->is_root_ns)) {
            continue;
        }
        if (b->param_count == sig->param_count && host_param_list_matches(sig->param_count, (const char* const*)b->param_type_sigs, sig->param_types) && strcmp(b->ret_type_sig, sig->return_type) == 0) {
            free_implicit_binding_contents(b);
            space->implicit_call_bindings[i] = space->implicit_call_bindings[space->implicit_call_binding_count - 1u];
            --space->implicit_call_binding_count;
            return YK_OK;
        }
    }
    ykrt_space_format_error(space, "no active implicit host call binding found for '%s' in module '%s'", func_name, module_name);
    return YK_ERR_NOT_FOUND;
}

YkStatus yk_space_call_test_entry(YkSpace* space, const char* module_name, const char* entry_symbol) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (module_name == NULL || module_name[0] == '\0' || entry_symbol == NULL || entry_symbol[0] == '\0') {
        ykrt_space_set_error(space, "invalid arguments for yk_space_call_test_entry");
        return YK_ERR_INVALID_ARG;
    }
    const YkAotModuleInstance* test_inst = ykrt_aot_instance_find_active(space, module_name);
    if (test_inst != NULL) {
        const YkModuleDesc* aot_desc = test_inst->desc;
        for (uint32_t i = 0u; i < aot_desc->test_entry_count; ++i) {
            if (aot_desc->test_entries[i].symbol != NULL && strcmp(aot_desc->test_entries[i].symbol, entry_symbol) == 0 && aot_desc->test_entries[i].entry != NULL) {
                return ykrt_run_protected_aot_fn(space, aot_desc->test_entries[i].entry, test_inst->inst_id, NULL, NULL);
            }
        }
        ykrt_space_format_error(space, "test entry '%s' not found in module '%s'", entry_symbol, module_name);
        return YK_ERR_NOT_FOUND;
    }
    return ykrt_run_protected_vm_test_entry(space, module_name, entry_symbol);
}

YkStatus yk_closure_call(YkSpace* space, YkClosure* closure, const YkHostFuncSig* sig, void* args, void* ret) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (closure == NULL || sig == NULL) {
        ykrt_space_set_error(space, (closure == NULL) ? "closure is null" : "closure signature descriptor is null");
        return YK_ERR_INVALID_ARG;
    }
    if (!ykrt_gc_owns_object(space, closure) || !yk_is_instance(closure, YK_CLOSURE_TYPE_ID)) {
        ykrt_space_set_error(space, "expected a closure belonging to this space");
        return YK_ERR_INVALID_ARG;
    }
    if (closure->entry == NULL || closure->type_sig == NULL) {
        ykrt_space_set_error(space, "closure has no entry point or runtime signature");
        return YK_ERR_INVALID_ARG;
    }

    char stack_fn_sig[256];
    char* fn_sig = NULL;
    char* heap_fn_sig = NULL;
    if (!format_fn_sig_into(sig, stack_fn_sig, sizeof(stack_fn_sig), &fn_sig, &heap_fn_sig)) {
        ykrt_space_set_error(space, "invalid YkHostFuncSig for yk_closure_call");
        return YK_ERR_INVALID_ARG;
    }
    if (closure->param_count != sig->param_count || !ykrt_type_sig_same(closure->type_sig, strlen(closure->type_sig), fn_sig, strlen(fn_sig))) {
        ykrt_space_format_error(space, "closure signature mismatch: caller expected '%s', closure has '%s'", fn_sig, closure->type_sig);
        free(heap_fn_sig);
        return YK_ERR_INVALID_ARG;
    }
    free(heap_fn_sig);
    if (ykrt_admit_func_sig(space, "yk_closure_call", sig->param_count, sig->param_types, sig->return_type, 1) != YK_OK) {
        return YK_ERR_INVALID_ARG;
    }

    if (sig->param_count > 0u && args == NULL) {
        ykrt_space_set_error(space, "missing arguments for closure call");
        return YK_ERR_INVALID_ARG;
    }
    YkSigAbiLayout ret_layout;
    if (!ykrt_resolve_sig_abi_layout(space, NULL, 0u, NULL, sig->return_type, strlen(sig->return_type), 0u, &ret_layout)) {
        ykrt_space_format_error(space, "cannot resolve ABI layout for closure return type '%s'", sig->return_type);
        return YK_ERR_INVALID_ARG;
    }
    if (strcmp(sig->return_type, "Unit") != 0 && strcmp(sig->return_type, "Nothing") != 0 && ret == NULL) {
        ykrt_space_format_error(space, "return buffer cannot be null for non-Unit closure returning '%s'", sig->return_type);
        return YK_ERR_INVALID_ARG;
    }

    size_t off = 0u;
    for (uint32_t pi = 0u; pi < sig->param_count; ++pi) {
        const char* psig = sig->param_types[pi];
        size_t plen = strlen(psig);
        YkSigAbiLayout layout;
        if (!ykrt_resolve_sig_abi_layout(space, NULL, 0u, NULL, psig, plen, 0u, &layout)) {
            ykrt_space_format_error(space, "cannot resolve ABI layout for closure parameter #%u ('%s')", (unsigned)pi, psig);
            return YK_ERR_INVALID_ARG;
        }
        uint32_t al = layout.align > 0u ? layout.align : 1u;
        uint32_t sz = layout.size > 0u ? layout.size : 1u;
        off = align_up_sz(off, (size_t)al);
        YkStatus vst = ykrt_validate_host_arg_or_error(space, "<closure>", psig, plen, (const uint8_t*)args + off);
        if (vst != YK_OK) {
            return vst;
        }
        off += (size_t)sz;
    }

    return ykrt_run_protected_closure_entry(space, closure, sig->param_count > 0u ? args : NULL, ret);
}

static YkStatus verify_one_protected_contract(YkSpace* space, const YkHotSwapOverlayOps* overlay, const char* module_name, const char* qualified_name, uint32_t param_count, const char* const* param_type_sigs, const char* ret_type_sig,
                                              const char* export_symbol_key, uint64_t sig_hash) {
    if (overlay == NULL || overlay->has_patched_module == NULL || !overlay->has_patched_module(overlay->ctx, module_name)) {
        return YK_OK;
    }
    const YkHostExportFuncDesc* new_funcs = NULL;
    uint32_t new_count = 0u;
    if (overlay->find_host_export_funcs == NULL || !overlay->find_host_export_funcs(overlay->ctx, module_name, &new_funcs, &new_count)) {
        ykrt_space_format_error(space, "hot-replace rejected: missing host export table in patched module '%s'", module_name);
        return YK_ERR_DENIED;
    }
    uint32_t matches = 0u;
    const YkHostExportFuncDesc* matched = NULL;
    for (uint32_t i = 0u; i < new_count; ++i) {
        const YkHostExportFuncDesc* e = &new_funcs[i];
        if (e->qualified_name != NULL && strcmp(e->qualified_name, qualified_name) == 0 && e->param_count == param_count && host_param_list_matches(param_count, e->param_type_sigs, param_type_sigs)) {
            ++matches;
            matched = e;
        }
    }
    if (matches == 0u) {
        ykrt_space_format_error(space, "hot-replace rejected: active host function binding '%s' in module '%s' was removed or changed parameter signature", qualified_name, module_name);
        return YK_ERR_DENIED;
    }
    if (matches > 1u) {
        ykrt_space_format_error(space, "hot-replace rejected: active host function binding '%s' in module '%s' became ambiguous", qualified_name, module_name);
        return YK_ERR_DENIED;
    }
    if (matched->visibility != 0u) {
        ykrt_space_format_error(space, "hot-replace rejected: active host function binding '%s' in module '%s' is no longer public", qualified_name, module_name);
        return YK_ERR_DENIED;
    }
    if (matched->has_hidden_context != 0u || matched->export_symbol_key == NULL) {
        ykrt_space_format_error(space, "hot-replace rejected: active host function binding '%s' in module '%s' now requires a compiler plugin hidden context parameter", qualified_name, module_name);
        return YK_ERR_DENIED;
    }
    if (matched->ret_type_sig == NULL || strcmp(matched->ret_type_sig, ret_type_sig) != 0) {
        ykrt_space_format_error(space, "hot-replace rejected: active host function binding '%s' in module '%s' changed return type from '%s' to '%s'", qualified_name, module_name, ret_type_sig,
                                matched->ret_type_sig != NULL ? matched->ret_type_sig : "<unknown>");
        return YK_ERR_DENIED;
    }
    if (strcmp(matched->export_symbol_key, export_symbol_key) != 0 || matched->sig_hash != sig_hash) {
        ykrt_space_format_error(space, "hot-replace rejected: active host function binding '%s' in module '%s' changed implementation call contract", qualified_name, module_name);
        return YK_ERR_DENIED;
    }
    return YK_OK;
}

YkStatus ykrt_host_verify_hot_swap_contracts(YkSpace* space, const YkHotSwapOverlayOps* overlay) {
    if (space == NULL || overlay == NULL) {
        return YK_OK;
    }
    for (uint32_t i = 0u; i < space->func_handle_count; ++i) {
        const YkFuncHandle* h = space->func_handles[i];
        if (h->failed != 0u) {
            continue;
        }
        YkStatus st = verify_one_protected_contract(space, overlay, h->module_name, h->qualified_name, h->param_count, (const char* const*)h->param_type_sigs, h->ret_type_sig, h->export_symbol_key, h->sig_hash);
        if (st != YK_OK) {
            return st;
        }
    }
    for (uint32_t i = 0u; i < space->implicit_call_binding_count; ++i) {
        const YkImplicitCallBinding* b = &space->implicit_call_bindings[i];
        YkStatus st = verify_one_protected_contract(space, overlay, b->module_name, b->qualified_name, b->param_count, (const char* const*)b->param_type_sigs, b->ret_type_sig, b->export_symbol_key, b->sig_hash);
        if (st != YK_OK) {
            return st;
        }
    }
    return YK_OK;
}

void ykrt_host_bindings_end_txn(YkSpace* space, uint64_t txn_id, int commit) {
    if (space == NULL || txn_id == 0u) {
        return;
    }
    for (uint32_t i = 0u; i < space->func_handle_count; ++i) {
        YkFuncHandle* h = space->func_handles[i];
        if (h->txn_id != txn_id) {
            continue;
        }
        h->txn_id = 0u;
        if (!commit) {
            h->failed = 1u;
        }
    }
    uint32_t w = 0u;
    for (uint32_t i = 0u; i < space->implicit_call_binding_count; ++i) {
        YkImplicitCallBinding* b = &space->implicit_call_bindings[i];
        if (b->txn_id == txn_id) {
            b->txn_id = 0u;
            if (!commit) {
                free_implicit_binding_contents(b);
                continue;
            }
        }
        if (w != i) {
            space->implicit_call_bindings[w] = *b;
        }
        ++w;
    }
    space->implicit_call_binding_count = w;
}
