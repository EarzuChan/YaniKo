#include "core/host_call.h"
#include "core/module_instance.h"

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

/* 校验规范函数类型签名 Fn(P0,P1,...)->R 的括号配对与返回段结构 */
static int validate_fn_type_sig_rec(const char* sig, size_t sig_len, const char** out_ret_sig, size_t* out_ret_len, uint32_t depth) {
    if (sig == NULL || sig_len < 7u || depth > 32u || memcmp(sig, "Fn(", 3u) != 0) {
        return 0;
    }
    int paren_depth = 1;
    int angle_depth = 0;
    size_t close_pos = SIZE_MAX;
    size_t param_start = 3u;
    for (size_t i = 3u; i < sig_len; ++i) {
        char ch = sig[i];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            return 0;
        }
        if (ch == '(') {
            ++paren_depth;
        } else if (ch == ')') {
            --paren_depth;
            if (paren_depth == 0) {
                if (angle_depth != 0) {
                    return 0;
                }
                close_pos = i;
                break;
            }
        } else if (ch == '<') {
            ++angle_depth;
        } else if (ch == '>' && !(i > 0u && sig[i - 1u] == '-')) {
            --angle_depth;
            if (angle_depth < 0) {
                return 0;
            }
        } else if (ch == ',' && paren_depth == 1 && angle_depth == 0) {
            if (i == param_start) {
                return 0;
            }
            size_t plen = i - param_start;
            if (plen >= 3u && memcmp(sig + param_start, "Fn(", 3u) == 0 && !validate_fn_type_sig_rec(sig + param_start, plen, NULL, NULL, depth + 1u)) {
                return 0;
            }
            param_start = i + 1u;
        }
    }
    if (close_pos == SIZE_MAX) {
        return 0;
    }
    if (close_pos > 3u) {
        if (param_start == close_pos) {
            return 0;
        }
        size_t plen = close_pos - param_start;
        if (plen >= 3u && memcmp(sig + param_start, "Fn(", 3u) == 0 && !validate_fn_type_sig_rec(sig + param_start, plen, NULL, NULL, depth + 1u)) {
            return 0;
        }
    }
    if (close_pos + 3u >= sig_len || sig[close_pos + 1u] != '-' || sig[close_pos + 2u] != '>') {
        return 0;
    }
    const char* ret_s = sig + close_pos + 3u;
    size_t ret_l = sig_len - (close_pos + 3u);
    for (size_t i = 0u; i < ret_l; ++i) {
        if (ret_s[i] == ' ' || ret_s[i] == '\t' || ret_s[i] == '\r' || ret_s[i] == '\n') {
            return 0;
        }
    }
    if (ret_l >= 3u && memcmp(ret_s, "Fn(", 3u) == 0 && !validate_fn_type_sig_rec(ret_s, ret_l, NULL, NULL, depth + 1u)) {
        return 0;
    }
    if (out_ret_sig != NULL) {
        *out_ret_sig = ret_s;
    }
    if (out_ret_len != NULL) {
        *out_ret_len = ret_l;
    }
    return 1;
}

int ykrt_is_valid_fn_type_sig(const char* sig, size_t sig_len, const char** out_ret_sig, size_t* out_ret_len) {
    return validate_fn_type_sig_rec(sig, sig_len, out_ret_sig, out_ret_len, 0u);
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

typedef struct YkSpaceOwnScanCtx {
    const YkSpace* space;
    int ok;
} YkSpaceOwnScanCtx;

static void check_space_own_visitor(void* ctx_ptr, void* obj) {
    YkSpaceOwnScanCtx* ctx = (YkSpaceOwnScanCtx*)ctx_ptr;
    if (!ctx->ok || obj == NULL) {
        return;
    }
    if (!ykrt_gc_owns_object(ctx->space, obj)) {
        ctx->ok = 0;
    }
}

/* 深度核对任意跨界值、引用、数组与嵌套闭包的真实运行期类型及闭包签名（B8-7 / R03） */
YkStatus ykrt_validate_value_against_sig(YkSpace* space, const char* loading_mod, uint32_t loading_type_count, const YkTypeContractDesc* loading_types, const char* sig, size_t sig_len, const void* val_ptr, int allow_unloaded_nominal,
                                         int ref_slot_only, char* err_buf, size_t err_cap, uint32_t depth) {
    if (space == NULL || sig == NULL || sig_len == 0u || depth > 32u) {
        if (err_buf != NULL && err_cap > 0u) {
            snprintf(err_buf, err_cap, "invalid type signature in value validation");
        }
        return YK_ERR_INVALID_ARG;
    }
    for (size_t i = 0u; i < sig_len; ++i) {
        if (sig[i] == ' ' || sig[i] == '\t' || sig[i] == '\r' || sig[i] == '\n') {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "malformed whitespace in type signature '%.*s'", (int)sig_len, sig);
            }
            return YK_ERR_INVALID_ARG;
        }
    }

    if (sig_len == 4u && memcmp(sig, "Unit", 4u) == 0) {
        if (ref_slot_only) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "value type 'Unit' cannot be provided as an object reference");
            }
            return YK_ERR_INVALID_ARG;
        }
        return YK_OK;
    }
    if (sig_len == 7u && memcmp(sig, "Nothing", 7u) == 0) {
        if (err_buf != NULL && err_cap > 0u) {
            snprintf(err_buf, err_cap, "uninhabited type 'Nothing' cannot have a runtime value");
        }
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_is_builtin_pure_value_prim_sig(sig, sig_len, NULL, NULL)) {
        if (ref_slot_only) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "primitive value type '%.*s' cannot be provided as an object reference", (int)sig_len, sig);
            }
            return YK_ERR_INVALID_ARG;
        }
        return (val_ptr != NULL) ? YK_OK : YK_ERR_INVALID_ARG;
    }
    if (val_ptr == NULL) {
        if (err_buf != NULL && err_cap > 0u) {
            snprintf(err_buf, err_cap, "null value buffer for type '%.*s'", (int)sig_len, sig);
        }
        return YK_ERR_INVALID_ARG;
    }

    if (sig_len == 8u && memcmp(sig, "Nothing?", 8u) == 0) {
        void* obj = NULL;
        memcpy(&obj, val_ptr, sizeof(void*));
        if (obj != NULL) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "expected null for type 'Nothing?'");
            }
            return YK_ERR_INVALID_ARG;
        }
        return YK_OK;
    }

    /* 可空类型：(Fn(...)->R)? 或 T? */
    if (sig_len >= 2u && sig[sig_len - 1u] == '?') {
        if (sig[0] == '(' && sig[sig_len - 2u] == ')') {
            const char* inner = sig + 1u;
            size_t inner_len = sig_len - 3u;
            if (!ykrt_is_valid_fn_type_sig(inner, inner_len, NULL, NULL)) {
                if (err_buf != NULL && err_cap > 0u) {
                    snprintf(err_buf, err_cap, "malformed nullable function type signature '%.*s'", (int)sig_len, sig);
                }
                return YK_ERR_INVALID_ARG;
            }
            void* obj = NULL;
            memcpy(&obj, val_ptr, sizeof(void*));
            if (obj == NULL) {
                return YK_OK;
            }
            return ykrt_validate_value_against_sig(space, loading_mod, loading_type_count, loading_types, inner, inner_len, val_ptr, allow_unloaded_nominal, ref_slot_only, err_buf, err_cap, depth + 1u);
        }
        const char* inner = sig;
        size_t inner_len = sig_len - 1u;
        if (inner_len >= 3u && memcmp(inner, "Fn(", 3u) == 0) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "nullable function type must be parenthesized as '(%.*s)?'", (int)inner_len, inner);
            }
            return YK_ERR_INVALID_ARG;
        }
        YkSigAbiLayout inner_layout;
        if (ykrt_resolve_sig_abi_layout(space, loading_mod, loading_type_count, loading_types, inner, inner_len, depth + 1u, &inner_layout)) {
            if (inner_layout.is_ref != 0u) {
                void* obj = NULL;
                memcpy(&obj, val_ptr, sizeof(void*));
                if (obj == NULL) {
                    return YK_OK;
                }
                return ykrt_validate_value_against_sig(space, loading_mod, loading_type_count, loading_types, inner, inner_len, val_ptr, allow_unloaded_nominal, ref_slot_only, err_buf, err_cap, depth + 1u);
            }
            if (ref_slot_only) {
                if (err_buf != NULL && err_cap > 0u) {
                    snprintf(err_buf, err_cap, "nullable value type '%.*s' cannot be provided as an object reference", (int)sig_len, sig);
                }
                return YK_ERR_INVALID_ARG;
            }
            uint32_t isz = inner_layout.size > 0u ? inner_layout.size : 1u;
            uint8_t has = *((const uint8_t*)val_ptr + isz);
            if (has == 0u) {
                return YK_OK;
            }
            return ykrt_validate_value_against_sig(space, loading_mod, loading_type_count, loading_types, inner, inner_len, val_ptr, allow_unloaded_nominal, 0, err_buf, err_cap, depth + 1u);
        }
        if (allow_unloaded_nominal && memchr(inner, '.', inner_len) != NULL) {
            if (ref_slot_only) {
                void* obj = NULL;
                memcpy(&obj, val_ptr, sizeof(void*));
                if (obj == NULL) {
                    return YK_OK;
                }
                return ykrt_validate_value_against_sig(space, loading_mod, loading_type_count, loading_types, inner, inner_len, val_ptr, 1, 1, err_buf, err_cap, depth + 1u);
            }
            return YK_OK;
        }
        if (err_buf != NULL && err_cap > 0u) {
            snprintf(err_buf, err_cap, "unknown or non-public nullable target type '%.*s'", (int)sig_len, sig);
        }
        return YK_ERR_INVALID_ARG;
    }

    /* 闭包引用 Fn(P0,...)->R */
    if (sig_len >= 3u && memcmp(sig, "Fn(", 3u) == 0) {
        if (!ykrt_is_valid_fn_type_sig(sig, sig_len, NULL, NULL)) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "malformed function type signature '%.*s'", (int)sig_len, sig);
            }
            return YK_ERR_INVALID_ARG;
        }
        void* obj = NULL;
        memcpy(&obj, val_ptr, sizeof(void*));
        if (obj == NULL) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "null closure passed for non-nullable function type '%.*s'", (int)sig_len, sig);
            }
            return YK_ERR_INVALID_ARG;
        }
        if (!ykrt_gc_owns_object(space, obj) || !yk_is_instance(obj, YK_CLOSURE_TYPE_ID)) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "object is not a valid closure belonging to this space (expected '%.*s')", (int)sig_len, sig);
            }
            return YK_ERR_INVALID_ARG;
        }
        const YkClosure* clo = (const YkClosure*)obj;
        if (clo->entry == NULL || clo->type_sig == NULL || strlen(clo->type_sig) != sig_len || memcmp(clo->type_sig, sig, sig_len) != 0) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "closure signature mismatch: expected '%.*s', got '%s'", (int)sig_len, sig, (clo->type_sig != NULL) ? clo->type_sig : "<untyped>");
            }
            return YK_ERR_INVALID_ARG;
        }
        return YK_OK;
    }

    /* 内置引用类型：String / AnyRef / NativeHandle */
    if (sig_len == 6u && memcmp(sig, "String", 6u) == 0) {
        void* obj = NULL;
        memcpy(&obj, val_ptr, sizeof(void*));
        if (obj == NULL || !ykrt_gc_owns_object(space, obj) || !yk_is_instance(obj, YK_STRING_TYPE_ID)) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "value is not a valid non-null 'String' belonging to this space");
            }
            return YK_ERR_INVALID_ARG;
        }
        return YK_OK;
    }
    if (sig_len == 6u && memcmp(sig, "AnyRef", 6u) == 0) {
        void* obj = NULL;
        memcpy(&obj, val_ptr, sizeof(void*));
        if (obj == NULL || !ykrt_gc_owns_object(space, obj)) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "value is not a valid non-null 'AnyRef' belonging to this space");
            }
            return YK_ERR_INVALID_ARG;
        }
        return YK_OK;
    }
    if (sig_len == 12u && memcmp(sig, "NativeHandle", 12u) == 0) {
        void* obj = NULL;
        memcpy(&obj, val_ptr, sizeof(void*));
        if (obj == NULL || !ykrt_gc_owns_object(space, obj) || !yk_is_instance(obj, YK_NATIVE_HANDLE_TYPE_ID)) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "value is not a valid non-null 'NativeHandle' belonging to this space");
            }
            return YK_ERR_INVALID_ARG;
        }
        return YK_OK;
    }

    /* 动态数组引用 Array<E> / RawArray<E> */
    if (((sig_len > 7u && memcmp(sig, "Array<", 6u) == 0) || (sig_len > 10u && memcmp(sig, "RawArray<", 9u) == 0)) && sig[sig_len - 1u] == '>') {
        size_t pfx = (sig[0] == 'A') ? 6u : 9u;
        const char* elem_sig = sig + pfx;
        size_t elem_len = sig_len - pfx - 1u;
        void* obj = NULL;
        memcpy(&obj, val_ptr, sizeof(void*));
        if (obj == NULL || !ykrt_gc_owns_object(space, obj)) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "value is not a valid non-null '%.*s' belonging to this space", (int)sig_len, sig);
            }
            return YK_ERR_INVALID_ARG;
        }
        const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
        if (td == NULL || td->kind != YK_TYPE_RAW_ARRAY) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "object is not an Array instance (expected '%.*s')", (int)sig_len, sig);
            }
            return YK_ERR_INVALID_ARG;
        }
        if (pfx == 6u) {
            uint64_t expected_arr_tid = 0ULL;
            if (ykrt_is_builtin_pure_value_prim_sig(elem_sig, elem_len, NULL, NULL)) {
                expected_arr_tid = ykrt_compute_array_class_type_id(elem_sig, elem_len);
            } else if (memchr(elem_sig, '<', elem_len) == NULL && elem_sig[elem_len - 1u] != '?') {
                const YkTypeContractDesc* emt = ykrt_find_type_contract_in_space_or_loading(space, loading_mod, loading_type_count, loading_types, elem_sig, elem_len);
                if (emt != NULL && (emt->kind == (uint8_t)YK_HOST_TYPE_STRUCT || emt->kind == (uint8_t)YK_HOST_TYPE_ENUM) && (emt->flags & YK_HOST_TYPE_HAS_GC_REFS) == 0u) {
                    expected_arr_tid = ykrt_compute_array_class_type_id(elem_sig, elem_len);
                }
            }
            if (expected_arr_tid != 0ULL) {
                if (td->type_id != expected_arr_tid) {
                    if (err_buf != NULL && err_cap > 0u) {
                        snprintf(err_buf, err_cap, "value Array element type mismatch for '%.*s'", (int)sig_len, sig);
                    }
                    return YK_ERR_INVALID_ARG;
                }
                return YK_OK;
            }
        }
        const YkRawArray* arr = (const YkRawArray*)obj;
        if (arr->length > 0u && td->elem_stride > 0u && !ykrt_is_builtin_pure_value_prim_sig(elem_sig, elem_len, NULL, NULL)) {
            YkSigAbiLayout elem_layout;
            if (ykrt_resolve_sig_abi_layout(space, loading_mod, loading_type_count, loading_types, elem_sig, elem_len, depth + 1u, &elem_layout)) {
                uint32_t need_stride = (uint32_t)align_up_sz(elem_layout.size > 0u ? elem_layout.size : 1u, elem_layout.align > 0u ? elem_layout.align : 1u);
                if (td->elem_stride != need_stride || ((elem_layout.is_ref != 0u) && td->elem_desc == NULL)) {
                    if (err_buf != NULL && err_cap > 0u) {
                        snprintf(err_buf, err_cap, "Array element layout mismatch for '%.*s'", (int)sig_len, sig);
                    }
                    return YK_ERR_INVALID_ARG;
                }
                const uint8_t* elem_base = (const uint8_t*)arr + arr->data_offset;
                for (uint32_t idx = 0u; idx < arr->length; ++idx) {
                    YkStatus est = ykrt_validate_value_against_sig(space, loading_mod, loading_type_count, loading_types, elem_sig, elem_len, elem_base + ((size_t)idx * (size_t)td->elem_stride), allow_unloaded_nominal, 0, err_buf, err_cap,
                                                                   depth + 1u);
                    if (est != YK_OK) {
                        return est;
                    }
                }
            }
        }
        return YK_OK;
    }

    /* 内联定长值数组 InlineArray<E,N> */
    if (sig_len > 13u && memcmp(sig, "InlineArray<", 12u) == 0 && sig[sig_len - 1u] == '>') {
        if (ref_slot_only) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "value type '%.*s' cannot be provided as an object reference", (int)sig_len, sig);
            }
            return YK_ERR_INVALID_ARG;
        }
        const char* inner = sig + 12u;
        size_t inner_len = sig_len - 13u;
        int nest = 0;
        size_t comma_pos = SIZE_MAX;
        for (size_t i = 0u; i < inner_len; ++i) {
            char ch = inner[i];
            if (ch == '<' || ch == '(') {
                ++nest;
            } else if ((ch == '>' && !(i > 0u && inner[i - 1u] == '-')) || ch == ')') {
                --nest;
            } else if (ch == ',' && nest == 0) {
                comma_pos = i;
            }
        }
        if (comma_pos == SIZE_MAX || comma_pos == 0u || comma_pos + 1u >= inner_len) {
            return YK_ERR_INVALID_ARG;
        }
        uint64_t arr_len = 0ULL;
        for (size_t i = comma_pos + 1u; i < inner_len; ++i) {
            if (inner[i] < '0' || inner[i] > '9') {
                return YK_ERR_INVALID_ARG;
            }
            arr_len = arr_len * 10ULL + (uint64_t)(inner[i] - '0');
            if (arr_len > 100000000ULL) {
                return YK_ERR_INVALID_ARG;
            }
        }
        if (ykrt_is_builtin_pure_value_prim_sig(inner, comma_pos, NULL, NULL)) {
            return YK_OK;
        }
        YkSigAbiLayout elem_layout;
        if (!ykrt_resolve_sig_abi_layout(space, loading_mod, loading_type_count, loading_types, inner, comma_pos, depth + 1u, &elem_layout)) {
            if (allow_unloaded_nominal) {
                return YK_OK;
            }
            return YK_ERR_INVALID_ARG;
        }
        size_t stride = align_up_sz(elem_layout.size > 0u ? elem_layout.size : 1u, elem_layout.align > 0u ? elem_layout.align : 1u);
        for (uint64_t idx = 0ULL; idx < arr_len; ++idx) {
            YkStatus est = ykrt_validate_value_against_sig(space, loading_mod, loading_type_count, loading_types, inner, comma_pos, (const uint8_t*)val_ptr + ((size_t)idx * stride), allow_unloaded_nominal, 0, err_buf, err_cap, depth + 1u);
            if (est != YK_OK) {
                return est;
            }
        }
        return YK_OK;
    }

    if (sig_len > 7u && memcmp(sig, "Range<", 6u) == 0 && sig[sig_len - 1u] == '>') {
        if (ref_slot_only) {
            return YK_ERR_INVALID_ARG;
        }
        return YK_OK;
    }

    if (memchr(sig, '<', sig_len) != NULL) {
        if (sig_len > 4u && memcmp(sig, "std.", 4u) == 0) {
            void* obj = NULL;
            memcpy(&obj, val_ptr, sizeof(void*));
            if (obj == NULL || !ykrt_gc_owns_object(space, obj)) {
                if (err_buf != NULL && err_cap > 0u) {
                    snprintf(err_buf, err_cap, "value is not a valid non-null '%.*s' belonging to this space", (int)sig_len, sig);
                }
                return YK_ERR_INVALID_ARG;
            }
            const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
            if (td == NULL || (td->kind != YK_TYPE_CLASS && td->kind != YK_TYPE_STRING && td->kind != YK_TYPE_RAW_ARRAY)) {
                if (err_buf != NULL && err_cap > 0u) {
                    snprintf(err_buf, err_cap, "object is not a valid instance for '%.*s'", (int)sig_len, sig);
                }
                return YK_ERR_INVALID_ARG;
            }
            return YK_OK;
        }
        if (err_buf != NULL && err_cap > 0u) {
            snprintf(err_buf, err_cap, "unsupported generic host type signature '%.*s'", (int)sig_len, sig);
        }
        return YK_ERR_INVALID_ARG;
    }

    const YkTypeContractDesc* mt = ykrt_find_type_contract_in_space_or_loading(space, loading_mod, loading_type_count, loading_types, sig, sig_len);
    if (mt == NULL) {
        if (allow_unloaded_nominal && memchr(sig, '.', sig_len) != NULL) {
            if (ref_slot_only) {
                void* obj = NULL;
                memcpy(&obj, val_ptr, sizeof(void*));
                if (obj == NULL || !ykrt_gc_owns_object(space, obj)) {
                    if (err_buf != NULL && err_cap > 0u) {
                        snprintf(err_buf, err_cap, "provided object for '%.*s' is null or does not belong to this space", (int)sig_len, sig);
                    }
                    return YK_ERR_INVALID_ARG;
                }
                const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
                if (td == NULL || td->kind != YK_TYPE_CLASS) {
                    if (err_buf != NULL && err_cap > 0u) {
                        snprintf(err_buf, err_cap, "provided object is not a nominal class/interface instance for '%.*s'", (int)sig_len, sig);
                    }
                    return YK_ERR_INVALID_ARG;
                }
            }
            return YK_OK;
        }
        if (err_buf != NULL && err_cap > 0u) {
            snprintf(err_buf, err_cap, "type '%.*s' is not loaded as a public host-bindable type in space", (int)sig_len, sig);
        }
        return YK_ERR_INVALID_ARG;
    }

    if (mt->kind == (uint8_t)YK_HOST_TYPE_CLASS || mt->kind == (uint8_t)YK_HOST_TYPE_INTERFACE) {
        void* obj = NULL;
        memcpy(&obj, val_ptr, sizeof(void*));
        if (obj == NULL || !ykrt_gc_owns_object(space, obj) || !yk_is_instance(obj, mt->type_id)) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "object is not a valid instance of '%.*s' in this space", (int)sig_len, sig);
            }
            return YK_ERR_INVALID_ARG;
        }
        return YK_OK;
    }

    if (ref_slot_only) {
        if (err_buf != NULL && err_cap > 0u) {
            snprintf(err_buf, err_cap, "value type '%.*s' cannot be provided via yk_space_provide_ref", (int)sig_len, sig);
        }
        return YK_ERR_INVALID_ARG;
    }

    if (mt->kind == (uint8_t)YK_HOST_TYPE_STRUCT) {
        if ((mt->flags & YK_HOST_TYPE_POD_VALUE) != 0u) {
            return YK_OK;
        }
        if ((mt->flags & YK_HOST_TYPE_HAS_GC_REFS) != 0u && mt->value_gc_desc != NULL) {
            YkSpaceOwnScanCtx own_ctx = {space, 1};
            ykrt_gc_scan_value(val_ptr, mt->value_gc_desc, check_space_own_visitor, &own_ctx);
            if (!own_ctx.ok) {
                if (err_buf != NULL && err_cap > 0u) {
                    snprintf(err_buf, err_cap, "struct '%.*s' contains a GC reference not owned by this space", (int)sig_len, sig);
                }
                return YK_ERR_INVALID_ARG;
            }
        }
        if (mt->field_count > 0u && mt->fields != NULL) {
            int sub_allow_unloaded = allow_unloaded_nominal || ((mt->flags & YK_HOST_TYPE_HAS_NON_PUBLIC_FIELDS) != 0u);
            for (uint32_t fi = 0u; fi < mt->field_count; ++fi) {
                const YkTypeFieldContractDesc* mf = &mt->fields[fi];
                if (mf->type_sig == NULL) {
                    continue;
                }
                YkStatus fst =
                    ykrt_validate_value_against_sig(space, loading_mod, loading_type_count, loading_types, mf->type_sig, strlen(mf->type_sig), (const uint8_t*)val_ptr + mf->offset, sub_allow_unloaded, 0, err_buf, err_cap, depth + 1u);
                if (fst != YK_OK) {
                    return fst;
                }
            }
        }
        return YK_OK;
    }

    if (mt->kind == (uint8_t)YK_HOST_TYPE_ENUM) {
        uint32_t tag = 0u;
        memcpy(&tag, val_ptr, sizeof(uint32_t));
        if (tag >= mt->variant_count) {
            if (err_buf != NULL && err_cap > 0u) {
                snprintf(err_buf, err_cap, "enum '%.*s' tag %u is out of range (variant_count=%u)", (int)sig_len, sig, (unsigned)tag, (unsigned)mt->variant_count);
            }
            return YK_ERR_INVALID_ARG;
        }
        if ((mt->flags & YK_HOST_TYPE_POD_VALUE) != 0u || mt->variants == NULL) {
            return YK_OK;
        }
        if ((mt->flags & YK_HOST_TYPE_HAS_GC_REFS) != 0u && mt->value_gc_desc != NULL) {
            YkSpaceOwnScanCtx own_ctx = {space, 1};
            ykrt_gc_scan_value(val_ptr, mt->value_gc_desc, check_space_own_visitor, &own_ctx);
            if (!own_ctx.ok) {
                if (err_buf != NULL && err_cap > 0u) {
                    snprintf(err_buf, err_cap, "enum '%.*s' contains a GC reference not owned by this space", (int)sig_len, sig);
                }
                return YK_ERR_INVALID_ARG;
            }
        }
        const YkEnumVariantContractDesc* mv = NULL;
        if (mt->variants[tag].ordinal == tag) {
            mv = &mt->variants[tag];
        } else {
            for (uint32_t vi = 0u; vi < mt->variant_count; ++vi) {
                if (mt->variants[vi].ordinal == tag) {
                    mv = &mt->variants[vi];
                    break;
                }
            }
        }
        if (mv == NULL) {
            return YK_ERR_INVALID_ARG;
        }
        for (uint32_t pfi = 0u; pfi < mv->payload_field_count; ++pfi) {
            const YkTypeFieldContractDesc* pf = &mv->payload_fields[pfi];
            if (pf->type_sig == NULL) {
                continue;
            }
            YkStatus pst = ykrt_validate_value_against_sig(space, loading_mod, loading_type_count, loading_types, pf->type_sig, strlen(pf->type_sig), (const uint8_t*)val_ptr + pf->offset, 1, 0, err_buf, err_cap, depth + 1u);
            if (pst != YK_OK) {
                return pst;
            }
        }
        return YK_OK;
    }

    return YK_OK;
}

YkStatus ykrt_validate_host_arg_or_error(YkSpace* space, const char* context_label, const char* sig, size_t sig_len, const void* val_ptr) {
    if (ykrt_is_builtin_pure_value_prim_sig(sig, sig_len, NULL, NULL)) {
        return YK_OK;
    }
    char err_buf[320];
    err_buf[0] = '\0';
    YkStatus st = ykrt_validate_value_against_sig(space, NULL, 0u, NULL, sig, sig_len, val_ptr, 0, 0, err_buf, sizeof(err_buf), 0u);
    if (st != YK_OK) {
        if (context_label != NULL && context_label[0] != '\0') {
            ykrt_space_format_error(space, "%s: %s", context_label, err_buf[0] != '\0' ? err_buf : "argument contract mismatch");
        } else {
            ykrt_space_set_error(space, err_buf[0] != '\0' ? err_buf : "argument contract mismatch");
        }
    }
    return st;
}

YkStatus ykrt_check_native_return(YkSpace* space, const char* module_name, const char* func_label, const char* ret_sig, size_t ret_sig_len, const void* ret_ptr, char* err_buf, size_t err_cap) {
    if (ret_sig == NULL || ret_sig_len == 0u) {
        return YK_OK;
    }
    if (module_name != NULL && strcmp(module_name, "std") == 0) {
        return YK_OK;
    }
    if ((ret_sig_len == 4u && memcmp(ret_sig, "Unit", 4u) == 0) || (ret_sig_len == 7u && memcmp(ret_sig, "Nothing", 7u) == 0) || ykrt_is_builtin_pure_value_prim_sig(ret_sig, ret_sig_len, NULL, NULL)) {
        return YK_OK;
    }
    char detail[256];
    detail[0] = '\0';
    YkStatus st = ykrt_validate_value_against_sig(space, NULL, 0u, NULL, ret_sig, ret_sig_len, ret_ptr, 0, 0, detail, sizeof(detail), 0u);
    if (st != YK_OK && err_buf != NULL && err_cap > 0u) {
        snprintf(err_buf, err_cap, "invalid return value from '%s': %s", (func_label != NULL) ? func_label : "<native>", detail[0] != '\0' ? detail : "signature mismatch");
    }
    return st;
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
    if (space == NULL || out_handle == NULL) {
        if (ykrt_space_thread_owns(space)) {
            ykrt_space_set_error(space, "out_handle cannot be null");
        }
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

    YkFuncHandle* h = (YkFuncHandle*)calloc(1u, sizeof(YkFuncHandle));
    if (h == NULL) {
        ykrt_space_set_error(space, "out of memory allocating YkFuncHandle");
        return YK_ERR_OOM;
    }
    h->owner_space = space;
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
    if (space == NULL || handle == NULL) {
        if (ykrt_space_thread_owns(space)) {
            ykrt_space_set_error(space, "handle cannot be null");
        }
        return YK_ERR_INVALID_ARG;
    }
    YkStatus tst = ykrt_space_check_thread_access(space);
    if (tst != YK_OK) {
        return tst;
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
    if (space == NULL || handle == NULL) {
        if (ykrt_space_thread_owns(space)) {
            ykrt_space_set_error(space, "handle cannot be null");
        }
        return YK_ERR_INVALID_ARG;
    }
    YkStatus tst = ykrt_space_check_thread_access(space);
    if (tst != YK_OK) {
        return tst;
    }
    if (!find_owned_handle_index(space, handle, NULL)) {
        ykrt_space_set_error(space, "YkFuncHandle does not belong to this space or has already been released");
        return YK_ERR_INVALID_ARG;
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

    YkStatus call_st = ykrt_run_protected_export_call(space, is_aot, aot_desc, module_name, matched->export_symbol_key, matched->param_count > 0u ? args : NULL, ret, NULL);
    if (call_st != YK_OK) {
        return call_st;
    }
    return register_implicit_call_binding(space, module_name, matched);
}

YkStatus yk_space_unbind_call(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig) {
    if (space == NULL || module_name == NULL || module_name[0] == '\0' || func_name == NULL || func_name[0] == '\0') {
        if (ykrt_space_thread_owns(space)) {
            ykrt_space_set_error(space, "invalid module_name or func_name in yk_space_unbind_call");
        }
        return YK_ERR_INVALID_ARG;
    }
    YkStatus tst = ykrt_space_check_thread_access(space);
    if (tst != YK_OK) {
        return tst;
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
    if (space == NULL || module_name == NULL || module_name[0] == '\0' || entry_symbol == NULL || entry_symbol[0] == '\0') {
        if (ykrt_space_thread_owns(space)) {
            ykrt_space_set_error(space, "invalid arguments for yk_space_call_test_entry");
        }
        return YK_ERR_INVALID_ARG;
    }
    YkStatus tst = ykrt_space_check_thread_access(space);
    if (tst != YK_OK) {
        return tst;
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
    if (space == NULL || closure == NULL || sig == NULL) {
        if (ykrt_space_thread_owns(space)) {
            ykrt_space_set_error(space, (closure == NULL) ? "closure is null" : "closure signature descriptor is null");
        }
        return YK_ERR_INVALID_ARG;
    }
    YkStatus tst = ykrt_space_check_thread_access(space);
    if (tst != YK_OK) {
        return tst;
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
    if (closure->param_count != sig->param_count || strcmp(closure->type_sig, fn_sig) != 0) {
        ykrt_space_format_error(space, "closure signature mismatch: caller expected '%s', closure has '%s'", fn_sig, closure->type_sig);
        free(heap_fn_sig);
        return YK_ERR_INVALID_ARG;
    }
    free(heap_fn_sig);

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
