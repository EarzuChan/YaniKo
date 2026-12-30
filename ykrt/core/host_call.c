#include "core/host_call.h"
#include "core/coro.h"
#include "core/host_types.h"
#include "core/hot_swap_txn.h"
#include "core/module_instance.h"
#include "core/type_sig.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int ykrt_main_contract_matches(const YkHostExportFuncDesc* fn, int present, int is_suspend, int returns_int) {
    if (!fn->is_root_ns || !fn->short_name || strcmp(fn->short_name, "main") != 0)
        return 1;
    return present && !fn->param_count && !fn->has_hidden_context && fn->is_suspend == is_suspend && fn->ret_type_sig && strcmp(fn->ret_type_sig, returns_int ? "Int" : "Unit") == 0;
}

typedef struct YkBoundParam {
    size_t offset;
    uint32_t node_count;
    YkSigNode* nodes;
} YkBoundParam;

typedef enum YkBindingFailure {
    YKRT_BINDING_VALID,
    YKRT_BINDING_FAILED_LOAD,
    YKRT_BINDING_FAILED_REPLACE
} YkBindingFailure;

struct YkFuncHandle {
    char* short_name;
    uint8_t is_root_ns;
    int is_aot;
    const YkModuleDesc* aot_desc;
    char* module_name;
    char* qualified_name;
    char* export_symbol_key;
    uint64_t sig_hash;
    uint32_t param_count;
    char** param_type_sigs;
    YkBoundParam* params;
    char* ret_type_sig;
    uint8_t is_suspend;
    uint8_t aggregate;
    size_t args_size;
    size_t padded_size;
    YkSigAbiLayout result;
    /* 初始化失败后句柄永久失效，不再随同名函数重新生效 */
    YkBindingFailure failure;
    uint64_t txn_id;
};

struct YkImplicitCallBinding {
    YkFuncHandle call;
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

static void free_call_binding(YkFuncHandle* h) {
    free(h->module_name);
    free(h->qualified_name);
    free(h->short_name);
    free(h->export_symbol_key);
    free_str_array(h->param_type_sigs, h->param_count);
    if (h->params) {
        for (uint32_t i = 0u; i < h->param_count; ++i)
            free(h->params[i].nodes);
        free(h->params);
    }
    free(h->ret_type_sig);
    memset(h, 0, sizeof(*h));
}

static void free_func_handle_node(YkFuncHandle* h) {
    free_call_binding(h);
    free(h);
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
            free_call_binding(&space->implicit_call_bindings[i].call);
        }
        free(space->implicit_call_bindings);
        space->implicit_call_bindings = NULL;
    }
    space->implicit_call_binding_count = 0u;
    space->implicit_call_binding_cap = 0u;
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
    }
    return YK_OK;
}

static YkStatus validate_export_query(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig) {
    if (!module_name || !*module_name || !func_name || !*func_name) {
        ykrt_space_set_error(space, "invalid module_name or func_name");
        return YK_ERR_INVALID_ARG;
    }
    return validate_host_func_sig_input(space, func_name, sig);
}

/* B8-7 的隐式引用与显式句柄受同样的热替换预检和失败回滚保护。按名命中后仍逐次核验实参值 */
static uint32_t find_implicit_call(const YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig) {
    for (uint32_t i = 0u; i < space->implicit_call_binding_count; ++i) {
        const YkFuncHandle* b = &space->implicit_call_bindings[i].call;
        if (b->param_count == sig->param_count && strcmp(b->module_name, module_name) == 0 && host_func_name_matches(module_name, func_name, b->qualified_name, b->short_name, b->is_root_ns) &&
            host_param_list_matches(sig->param_count, (const char* const*)b->param_type_sigs, sig->param_types) && strcmp(b->ret_type_sig, sig->return_type) == 0)
            return i;
    }
    return UINT32_MAX;
}

static YkStatus resolve_host_export_contract(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, int suspend, int* out_is_aot, const YkModuleDesc** out_aot_desc,
                                             const YkHostExportFuncDesc** out_entry) {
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
    if (matched->is_suspend != suspend) {
        ykrt_space_format_error(space, "function '%s' requires %s", matched->qualified_name, matched->is_suspend ? "a task" : "an ordinary call");
        return YK_ERR_DENIED;
    }
    if (matched->ret_type_sig == NULL || strcmp(matched->ret_type_sig, sig->return_type) != 0) {
        ykrt_space_format_error(space, "function '%s' return type mismatch: caller expected '%s', module declares '%s'", matched->qualified_name, sig->return_type, matched->ret_type_sig != NULL ? matched->ret_type_sig : "<unknown>");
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
    return YK_OK;
}

/* 句柄保存自己的签名，装载映像退役不会影响节点的文本区间。无需取值检查的数值类型只记录槽位 */
static YkStatus prepare_call_binding(YkSpace* space, const char* module_name, int is_aot, const YkModuleDesc* aot_desc, const YkHostExportFuncDesc* matched, YkFuncHandle* h) {
    h->txn_id = ykrt_hot_swap_txn_id(space);
    h->is_aot = is_aot;
    h->aot_desc = aot_desc;
    h->module_name = dup_str(module_name);
    h->qualified_name = dup_str(matched->qualified_name);
    h->short_name = dup_str(matched->short_name);
    h->is_root_ns = matched->is_root_ns;
    h->export_symbol_key = dup_str(matched->export_symbol_key);
    h->sig_hash = matched->sig_hash;
    h->param_count = matched->param_count;
    h->ret_type_sig = dup_str(matched->ret_type_sig);
    h->is_suspend = matched->is_suspend;
    if (h->param_count)
        h->params = (YkBoundParam*)calloc(h->param_count, sizeof(YkBoundParam));
    if (!h->module_name || !h->qualified_name || !h->short_name || !h->export_symbol_key || !h->ret_type_sig || (h->param_count && !h->params) || !dup_str_array(matched->param_type_sigs, matched->param_count, &h->param_type_sigs))
        goto oom;

    size_t off = 0u;
    size_t alignment = 1;
    for (uint32_t i = 0u; i <= h->param_count; ++i) {
        int result = i == h->param_count;
        const char* text = result ? h->ret_type_sig : h->param_type_sigs[i];
        YkTypeSig ts;
        YkStatus st = ykrt_parse_host_sig(space, h->qualified_name, NULL, text, result ? YKRT_FLOW_SCRIPT_TO_HOST : YKRT_FLOW_HOST_TO_SCRIPT, &ts);
        if (st != YK_OK)
            return st;
        YkSigAbiLayout layout;
        if (!ykrt_type_sig_node_layout(space, NULL, &ts, &ts.nodes[0], 0u, &layout)) {
            ykrt_space_format_error(space, "cannot resolve ABI layout for '%s' of function '%s'", text, h->qualified_name);
            return YK_ERR_INVALID_ARG;
        }
        if (result) {
            h->result = layout;
            h->aggregate = layout.size && !layout.is_ref && ts.nodes[0].kind != YK_SIGK_PRIM;
            h->args_size = off;
            h->padded_size = align_up_sz(off, alignment);
            break;
        }
        if (alignment < layout.align)
            alignment = layout.align;
        YkBoundParam* param = &h->params[i];
        param->offset = align_up_sz(off, layout.align);
        off = param->offset + (layout.size ? layout.size : 1u);
        if (!ykrt_sig_accepts_all_bits(&ts.nodes[0])) {
            param->node_count = ts.node_count;
            size_t bytes = ts.node_count * sizeof(YkSigNode);
            param->nodes = (YkSigNode*)malloc(bytes);
            if (!param->nodes)
                goto oom;
            memcpy(param->nodes, ts.nodes, bytes);
        }
    }
    return YK_OK;
oom:
    ykrt_space_set_error(space, "out of memory preparing host call contract");
    return YK_ERR_OOM;
}

static YkStatus register_implicit_call_binding(YkSpace* space, const char* module_name, int is_aot, const YkModuleDesc* aot_desc, const YkHostExportFuncDesc* entry, const YkFuncHandle** out) {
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

    YkFuncHandle fresh = {0};
    YkStatus st = prepare_call_binding(space, module_name, is_aot, aot_desc, entry, &fresh);
    if (st != YK_OK) {
        free_call_binding(&fresh);
        return st;
    }
    YkFuncHandle* b = &space->implicit_call_bindings[space->implicit_call_binding_count++].call;
    *b = fresh;
    *out = b;
    return YK_OK;
}

static YkStatus resolve_func(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, int suspend, YkFuncHandle** out_handle) {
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

    YkStatus query = validate_export_query(space, module_name, func_name, sig);
    if (query != YK_OK)
        return query;
    int is_aot = 0;
    const YkModuleDesc* aot_desc = NULL;
    const YkHostExportFuncDesc* matched = NULL;
    YkStatus rst = resolve_host_export_contract(space, module_name, func_name, sig, suspend, &is_aot, &aot_desc, &matched);
    if (rst != YK_OK) {
        return rst;
    }

    YkFuncHandle* h = (YkFuncHandle*)calloc(1u, sizeof(YkFuncHandle));
    if (h == NULL) {
        ykrt_space_set_error(space, "out of memory allocating YkFuncHandle");
        return YK_ERR_OOM;
    }
    YkStatus st = prepare_call_binding(space, module_name, is_aot, aot_desc, matched, h);
    if (st != YK_OK) {
        free_func_handle_node(h);
        return st;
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

YkStatus yk_space_resolve_func(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, YkFuncHandle** out_handle) {
    return resolve_func(space, module_name, func_name, sig, 0, out_handle);
}

YkStatus yk_space_resolve_suspend(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, YkFuncHandle** out_handle) {
    return resolve_func(space, module_name, func_name, sig, 1, out_handle);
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

static int valid_args_size(size_t size, size_t required, size_t padded) {
    return size == required || size == padded;
}

static YkStatus invoke_binding(YkSpace* space, const YkFuncHandle* handle, void* args, void* ret, size_t args_size, YkTask** task) {
    if (handle->is_suspend != (task != NULL)) {
        ykrt_space_format_error(space, "function '%s' requires %s", handle->qualified_name, handle->is_suspend ? "a task" : "an ordinary call");
        return YK_ERR_DENIED;
    }
    if (task && !valid_args_size(args_size, handle->args_size, handle->padded_size)) {
        ykrt_space_format_error(space, "invalid argument buffer size for task '%s'", handle->qualified_name);
        return YK_ERR_INVALID_ARG;
    }
    if (handle->param_count > 0u && args == NULL) {
        ykrt_space_format_error(space, "missing argument buffer for function '%s'", handle->qualified_name);
        return YK_ERR_INVALID_ARG;
    }
    if (!task && handle->result.size && ret == NULL) {
        ykrt_space_format_error(space, "return buffer cannot be null for non-Unit function '%s' returning '%s'", handle->qualified_name, handle->ret_type_sig);
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0u; i < handle->param_count; ++i) {
        const YkBoundParam* param = &handle->params[i];
        if (!param->nodes)
            continue;
        YkTypeSig ts;
        ts.text = handle->param_type_sigs[i];
        ts.node_count = param->node_count;
        ts.len = param->nodes[0].text_len;
        memcpy(ts.nodes, param->nodes, ts.node_count * sizeof(YkSigNode));
        YkStatus st = ykrt_validate_host_node(space, handle->qualified_name, &ts, &ts.nodes[0], (const uint8_t*)args + param->offset);
        if (st != YK_OK)
            return st;
    }
    if (task) {
        YkTaskTarget target = {.aot_desc = handle->aot_desc,
                               .module_name = handle->module_name,
                               .symbol_key = handle->export_symbol_key,
                               .args = handle->param_count ? args : NULL,
                               .return_type = handle->ret_type_sig,
                               .layout = handle->result,
                               .aggregate = handle->aggregate};
        return ykrt_coro_launch(space, &target, task);
    }
    return ykrt_run_protected_export_call(space, handle->is_aot, handle->aot_desc, handle->module_name, handle->export_symbol_key, handle->param_count > 0u ? args : NULL, ret, NULL);
}

static YkStatus invoke_handle(YkSpace* space, YkFuncHandle* handle, void* args, void* ret, size_t args_size, YkTask** task) {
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
    if (handle->failure != YKRT_BINDING_VALID) {
        const char* reason = handle->failure == YKRT_BINDING_FAILED_LOAD ? "module initialization" : "hot-replace";
        ykrt_space_format_error(space, "function handle for '%s' was acquired during a failed %s and is permanently invalid", handle->qualified_name, reason);
        return YK_ERR_DENIED;
    }
    return invoke_binding(space, handle, args, ret, args_size, task);
}

YkStatus yk_func_handle_call(YkSpace* space, YkFuncHandle* handle, void* args, void* ret) {
    return invoke_handle(space, handle, args, ret, 0, NULL);
}

YkStatus yk_func_handle_start(YkSpace* space, YkFuncHandle* handle, void* args, size_t args_size, YkTask** out_task) {
    YkStatus status = ykrt_coro_begin(space, out_task);
    if (status != YK_OK)
        return status;
    return ykrt_coro_finish(space, invoke_handle(space, handle, args, NULL, args_size, out_task));
}

static YkStatus invoke_by_name(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, void* args, void* ret, size_t args_size, YkTask** task) {
    int suspend = task != NULL;
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    YkStatus query = validate_export_query(space, module_name, func_name, sig);
    if (query != YK_OK)
        return query;
    uint32_t index = find_implicit_call(space, module_name, func_name, sig);
    if (index != UINT32_MAX)
        return invoke_binding(space, &space->implicit_call_bindings[index].call, args, ret, args_size, task);

    int is_aot = 0;
    const YkModuleDesc* aot_desc = NULL;
    const YkHostExportFuncDesc* matched = NULL;
    YkStatus rst = resolve_host_export_contract(space, module_name, func_name, sig, suspend, &is_aot, &aot_desc, &matched);
    if (rst != YK_OK) {
        return rst;
    }
    /* B8-7：解析成功即按空间去重登记隐式引用，与参数核验结果及函数体是否正常返回无关 */
    const YkFuncHandle* bound = NULL;
    YkStatus bst = register_implicit_call_binding(space, module_name, is_aot, aot_desc, matched, &bound);
    return bst == YK_OK ? invoke_binding(space, bound, args, ret, args_size, task) : bst;
}

YkStatus yk_space_call(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, void* args, void* ret) {
    return invoke_by_name(space, module_name, func_name, sig, args, ret, 0, NULL);
}

YkStatus yk_space_start_task(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, void* args, size_t args_size, YkTask** out_task) {
    YkStatus status = ykrt_coro_begin(space, out_task);
    if (status != YK_OK)
        return status;
    return ykrt_coro_finish(space, invoke_by_name(space, module_name, func_name, sig, args, NULL, args_size, out_task));
}

YkStatus yk_space_unbind_call(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    YkStatus query = validate_export_query(space, module_name, func_name, sig);
    if (query != YK_OK)
        return query;
    if (ykrt_admit_func_sig(space, func_name, sig->param_count, sig->param_types, sig->return_type, 1) != YK_OK)
        return YK_ERR_INVALID_ARG;
    uint32_t index = find_implicit_call(space, module_name, func_name, sig);
    if (index != UINT32_MAX) {
        free_call_binding(&space->implicit_call_bindings[index].call);
        space->implicit_call_bindings[index] = space->implicit_call_bindings[--space->implicit_call_binding_count];
        return YK_OK;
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

/* 创建和调用都只解析整个闭包一次，逐段比对防止参数中混入逗号或括号 */
static YkStatus check_closure_contract(YkSpace* space, const YkHostFuncSig* sig, const char* text, int creating, const void* args, void* ret, size_t args_size, YkTaskTarget* task) {
    YkTypeSig ts;
    if (ykrt_parse_host_sig(space, "closure signature mismatch", NULL, text, creating ? YKRT_FLOW_HOST_TO_SCRIPT : YKRT_FLOW_SCRIPT_TO_HOST, &ts) != YK_OK)
        return YK_ERR_INVALID_ARG;
    const YkSigNode* fn = &ts.nodes[0];
    /* 直接调用时接收者是第一个待核验的参数，调用入口只决定能否挂起 */
    if (fn->kind != YK_SIGK_FN || (fn->flags & YKRT_SIG_SUSPEND) != (task ? YKRT_SIG_SUSPEND : 0u) || fn->child_count != sig->param_count + 1u) {
        ykrt_space_format_error(space, "closure signature mismatch: closure has '%s'", text);
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0; i < fn->child_count; ++i) {
        const YkSigNode* node = ykrt_type_sig_child(&ts, fn, i);
        const char* expected = i < sig->param_count ? sig->param_types[i] : sig->return_type;
        if (strlen(expected) != node->text_len || memcmp(ts.text + node->text_off, expected, node->text_len) != 0) {
            ykrt_space_format_error(space, "closure signature mismatch: caller expected '%s', closure has '%.*s'", expected, (int)node->text_len, ts.text + node->text_off);
            return YK_ERR_INVALID_ARG;
        }
    }
    if (!creating && sig->param_count && !args) {
        ykrt_space_set_error(space, "missing arguments for closure call");
        return YK_ERR_INVALID_ARG;
    }
    size_t off = 0u;
    size_t alignment = 1;
    for (uint32_t i = 0; i < fn->child_count; ++i) {
        const YkSigNode* node = ykrt_type_sig_child(&ts, fn, i);
        YkSigAbiLayout layout;
        if (!ykrt_type_sig_node_layout(space, NULL, &ts, node, 0u, &layout)) {
            ykrt_space_format_error(space, "cannot resolve ABI layout for closure type '%.*s'", (int)node->text_len, ts.text + node->text_off);
            return YK_ERR_INVALID_ARG;
        }
        if (creating) {
            YkStatus st = ykrt_host_types_check_value_node(space, NULL, "host closure", "<closure>", &ts, node);
            if (st != YK_OK)
                return st;
        } else if (i == sig->param_count) {
            if (task) {
                if (!valid_args_size(args_size, off, align_up_sz(off, alignment))) {
                    ykrt_space_set_error(space, "invalid argument buffer size for suspend closure");
                    return YK_ERR_INVALID_ARG;
                }
                task->return_type = sig->return_type;
                task->layout = layout;
                task->aggregate = layout.size && !layout.is_ref && node->kind != YK_SIGK_PRIM;
            } else if (node->kind != YK_SIGK_UNIT && node->kind != YK_SIGK_NOTHING && !ret) {
                ykrt_space_format_error(space, "return buffer cannot be null for non-Unit closure returning '%s'", sig->return_type);
                return YK_ERR_INVALID_ARG;
            }
        } else {
            if (alignment < layout.align)
                alignment = layout.align;
            off = align_up_sz(off, layout.align);
            if (task && (off > args_size || layout.size > args_size - off)) {
                ykrt_space_set_error(space, "argument buffer too short for suspend closure");
                return YK_ERR_INVALID_ARG;
            }
            YkStatus st = ykrt_validate_host_node(space, "<closure>", &ts, node, (const uint8_t*)args + off);
            if (st != YK_OK)
                return st;
            off += layout.size ? layout.size : 1u;
        }
    }
    return YK_OK;
}

YkStatus ykrt_prepare_host_closure_sig(YkSpace* space, const YkHostFuncSig* sig, char** out) {
    if (validate_host_func_sig_input(space, "<closure>", sig) != YK_OK)
        return YK_ERR_INVALID_ARG;
    size_t return_len = strlen(sig->return_type);
    size_t total = 6u + return_len;
    for (uint32_t i = 0u; total <= 4096u && i < sig->param_count; ++i)
        total += strlen(sig->param_types[i]) + (i ? 1u : 0u);
    if (total > 4096u) {
        ykrt_space_set_error(space, "host closure signature is too long");
        return YK_ERR_INVALID_ARG;
    }
    char* buf = (char*)malloc(total + 1u);
    if (!buf)
        return YK_ERR_OOM;
    size_t w = 3u;
    memcpy(buf, "Fn(", 3u);
    for (uint32_t i = 0u; i < sig->param_count; ++i) {
        if (i)
            buf[w++] = ',';
        size_t len = strlen(sig->param_types[i]);
        memcpy(buf + w, sig->param_types[i], len);
        w += len;
    }
    memcpy(buf + w, ")->", 3u);
    memcpy(buf + w + 3u, sig->return_type, return_len + 1u);
    YkStatus st = check_closure_contract(space, sig, buf, 1, NULL, NULL, 0, NULL);
    if (st != YK_OK)
        free(buf);
    else
        *out = buf;
    return st;
}

static YkStatus invoke_closure(YkSpace* space, YkClosure* closure, const YkHostFuncSig* sig, void* args, void* ret, size_t args_size, YkTask** task) {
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

    if (validate_host_func_sig_input(space, "<closure>", sig) != YK_OK)
        return YK_ERR_INVALID_ARG;
    if (closure->param_count != sig->param_count) {
        ykrt_space_set_error(space, "closure signature mismatch: parameter count differs");
        return YK_ERR_INVALID_ARG;
    }
    YkTaskTarget target = {.closure = closure, .args = sig->param_count ? args : NULL};
    YkStatus st = check_closure_contract(space, sig, closure->type_sig, 0, args, ret, args_size, task ? &target : NULL);
    if (st != YK_OK)
        return st;
    if (task)
        return ykrt_coro_launch(space, &target, task);
    return ykrt_run_protected_closure_entry(space, closure, target.args, ret);
}

YkStatus yk_closure_call(YkSpace* space, YkClosure* closure, const YkHostFuncSig* sig, void* args, void* ret) {
    return invoke_closure(space, closure, sig, args, ret, 0, NULL);
}

YkStatus yk_closure_start(YkSpace* space, YkClosure* closure, const YkHostFuncSig* sig, void* args, size_t args_size, YkTask** out_task) {
    YkStatus status = ykrt_coro_begin(space, out_task);
    if (status != YK_OK)
        return status;
    return ykrt_coro_finish(space, invoke_closure(space, closure, sig, args, NULL, args_size, out_task));
}

static YkStatus verify_one_protected_contract(YkSpace* space, const YkHotSwapOverlayOps* overlay, const char* module_name, const char* qualified_name, uint32_t param_count, const char* const* param_type_sigs, const char* ret_type_sig,
                                              const char* export_symbol_key, uint64_t sig_hash, uint8_t is_suspend) {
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
    if (strcmp(matched->export_symbol_key, export_symbol_key) != 0 || matched->sig_hash != sig_hash || matched->is_suspend != is_suspend) {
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
        if (h->failure != YKRT_BINDING_VALID) {
            continue;
        }
        YkStatus st = verify_one_protected_contract(space, overlay, h->module_name, h->qualified_name, h->param_count, (const char* const*)h->param_type_sigs, h->ret_type_sig, h->export_symbol_key, h->sig_hash, h->is_suspend);
        if (st != YK_OK) {
            return st;
        }
    }
    for (uint32_t i = 0u; i < space->implicit_call_binding_count; ++i) {
        const YkFuncHandle* b = &space->implicit_call_bindings[i].call;
        YkStatus st = verify_one_protected_contract(space, overlay, b->module_name, b->qualified_name, b->param_count, (const char* const*)b->param_type_sigs, b->ret_type_sig, b->export_symbol_key, b->sig_hash, b->is_suspend);
        if (st != YK_OK) {
            return st;
        }
    }
    return YK_OK;
}

/* 首次装载失败只撤销当前模块的绑定，热替换按事务号撤销整批候选期间新增的绑定 */
static void finish_bindings(YkSpace* space, const char* failed_module, uint64_t txn_id, int commit) {
    for (uint32_t i = 0u; i < space->func_handle_count; ++i) {
        YkFuncHandle* h = space->func_handles[i];
        if (h->failure != YKRT_BINDING_VALID || (failed_module ? strcmp(h->module_name, failed_module) != 0 : h->txn_id != txn_id)) {
            continue;
        }
        h->txn_id = 0u;
        if (!commit) {
            h->failure = failed_module ? YKRT_BINDING_FAILED_LOAD : YKRT_BINDING_FAILED_REPLACE;
            h->aot_desc = NULL;
        }
    }
    uint32_t w = 0u;
    for (uint32_t i = 0u; i < space->implicit_call_binding_count; ++i) {
        YkFuncHandle* b = &space->implicit_call_bindings[i].call;
        if (failed_module ? strcmp(b->module_name, failed_module) == 0 : b->txn_id == txn_id) {
            b->txn_id = 0u;
            if (!commit) {
                free_call_binding(b);
                continue;
            }
        }
        if (w != i) {
            space->implicit_call_bindings[w].call = *b;
        }
        ++w;
    }
    space->implicit_call_binding_count = w;
}

void ykrt_host_bindings_end_txn(YkSpace* space, uint64_t txn_id, int commit) {
    if (space && txn_id)
        finish_bindings(space, NULL, txn_id, commit);
}

void ykrt_host_bindings_fail_load(YkSpace* space, const char* module_name) {
    finish_bindings(space, module_name, 0u, 0);
}
