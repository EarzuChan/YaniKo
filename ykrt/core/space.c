#include "core/host_call.h"
#include "core/host_types.h"
#include "core/hot_swap_txn.h"
#include "core/type_sig.h"
#include "core/module_instance.h"
#include "core/space_internal.h"
#include "core/yklib_format.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define YKRT_DEFAULT_VM_MAX_FRAMES 16384u
#define YKRT_STACK_SAFETY_MARGIN ((uintptr_t)(64u * 1024u))

static YkVmHooks g_vm_hooks = {0};
static int g_vm_registered = 0;

void ykrt_register_vm(const YkVmHooks* hooks) {
    if (hooks != NULL) {
        g_vm_hooks = *hooks;
        g_vm_registered = 1;
    }
}

void ykrt_space_set_error(YkSpace* space, const char* message) {
    if (space == NULL) {
        return;
    }
    if (message == NULL) {
        space->last_error[0] = '\0';
        return;
    }
    snprintf(space->last_error, sizeof(space->last_error), "%s", message);
}

void ykrt_space_format_error(YkSpace* space, const char* fmt, ...) {
    if (space == NULL) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    vsnprintf(space->last_error, sizeof(space->last_error), fmt, args);
    va_end(args);
}

void ykrt_scan_vm_roots(YkSpace* space, YkRootVisitFn visitor, YkVersionVisitFn ver_visitor, void* ctx) {
    if (space != NULL && g_vm_registered && g_vm_hooks.scan_vm_roots != NULL && space->vm_state != NULL && visitor != NULL) {
        g_vm_hooks.scan_vm_roots(space->vm_state, visitor, ver_visitor, ctx);
    }
}

void ykrt_swap_vm_exec(YkSpace* space, YkVmExecSlot* slot) {
    if (g_vm_registered && g_vm_hooks.swap_exec != NULL && space->vm_state != NULL) {
        g_vm_hooks.swap_exec(space->vm_state, slot);
    }
}

void ykrt_scan_vm_exec_roots(const YkVmExecSlot* slot, YkRootVisitFn visitor, YkVersionVisitFn ver_visitor, void* ctx) {
    if (g_vm_registered && g_vm_hooks.scan_exec_roots != NULL) {
        g_vm_hooks.scan_exec_roots(slot, visitor, ver_visitor, ctx);
    }
}

void ykrt_dispose_vm_exec(YkVmExecSlot* slot) {
    if (g_vm_registered && g_vm_hooks.dispose_exec != NULL) {
        g_vm_hooks.dispose_exec(slot);
    }
}

void ykrt_trace_retired_vm_version(YkSpace* space, void* version, YkRootVisitFn visitor, YkVersionVisitFn ver_visitor, void* ctx) {
    if (space != NULL && g_vm_registered && g_vm_hooks.trace_retired_version != NULL && space->vm_state != NULL) {
        g_vm_hooks.trace_retired_version(space->vm_state, version, visitor, ver_visitor, ctx);
    }
}

void ykrt_release_unmarked_vm_versions(YkSpace* space, uint32_t epoch) {
    if (space != NULL && g_vm_registered && g_vm_hooks.release_unmarked_versions != NULL && space->vm_state != NULL) {
        g_vm_hooks.release_unmarked_versions(space->vm_state, epoch);
    }
}

void ykrt_call_vm_vmethod(YkSpace* space, void* vm_module, uint32_t vm_func_idx, void* args, void* ret) {
    if (space == NULL || vm_module == NULL || !g_vm_registered || g_vm_hooks.call_vm_vmethod == NULL || space->vm_state == NULL) {
        yk_panic(space, "missing virtual dispatch target");
    }
    g_vm_hooks.call_vm_vmethod(space, space->vm_state, vm_module, vm_func_idx, args, ret);
}

int ykrt_space_in_coroutine(const YkSpace* space) {
    return (space != NULL && space->exec.coroutine != NULL) ? 1 : 0;
}

int ykrt_space_has_active_frames(const YkSpace* space) {
    return (space != NULL && (space->exec.top_frame != NULL || space->exec.coroutine != NULL)) ? 1 : 0;
}

static void* get_vm_watermark(YkSpace* space) {
    if (g_vm_registered && g_vm_hooks.get_frame_watermark != NULL && space->vm_state != NULL) {
        return g_vm_hooks.get_frame_watermark(space->vm_state);
    }
    return NULL;
}

static void restore_vm_watermark(YkSpace* space, void* wm) {
    if (g_vm_registered && g_vm_hooks.restore_frame_watermark != NULL && space->vm_state != NULL) {
        g_vm_hooks.restore_frame_watermark(space, space->vm_state, wm);
    }
}

YkSpace* yk_space_create(void) {
    YkSpace* space = (YkSpace*)calloc(1, sizeof(YkSpace));
    if (space != NULL) {
        space->vm_max_frames = YKRT_DEFAULT_VM_MAX_FRAMES;
        space->identity_rng_state = 0x9E3779B97F4A7C15ULL;
        ykrt_gc_init_space(space);
    }
    return space;
}

void ykrt_run_host_cleanup(YkSpace* space, YkHostCleanupFn cleanup, void* user_data) {
    if (cleanup == NULL) {
        return;
    }
    int prev = (space != NULL) ? space->in_host_cleanup : 0;
    if (space != NULL) {
        space->in_host_cleanup = 1;
    }
    cleanup(user_data);
    if (space != NULL) {
        space->in_host_cleanup = prev;
    }
}

/* 带载荷绑定的最后一份引用释放时，在宿主清理上下文中调用 cleanup（不得重入空间） */
static void native_binding_release(YkNativeBinding* b) {
    if (b == NULL || b->refs == 0u || --b->refs != 0u) {
        return;
    }
    ykrt_run_host_cleanup(b->space, b->cleanup, b->user_data);
    free(b);
}

void ykrt_release_bound_natives(YkBoundNative* natives, uint32_t count) {
    for (uint32_t i = 0u; natives != NULL && i < count; ++i) {
        native_binding_release(natives[i].binding);
        natives[i].binding = NULL;
        natives[i].fn = NULL;
    }
}

void ykrt_call_bound_native(YkSpace* space, const YkBoundNative* bn, void* args, void* ret) {
    if (bn->binding == NULL) {
        yk_call_native(space, bn->fn, args, ret);
        return;
    }
    ++space->exec.native_depth;
    bn->binding->fn(space, bn->binding->user_data, args, ret);
    if (space->exec.native_depth > 0u) {
        --space->exec.native_depth;
    }
}

static void free_native_entry_contents(YkNativeEntry* entry) {
    if (entry == NULL) {
        return;
    }
    native_binding_release(entry->binding);
    free(entry->name);
    if (entry->param_types != NULL) {
        for (uint32_t i = 0u; i < entry->param_count; ++i) {
            free(entry->param_types[i]);
        }
        free(entry->param_types);
    }
    free(entry->return_type);
    memset(entry, 0, sizeof(*entry));
}

static void free_stored_host_arg_contents(YkStoredHostArg* arg) {
    if (arg == NULL) {
        return;
    }
    free(arg->type_sig);
    free(arg->val_bytes);
    free(arg->utf8_str);
    memset(arg, 0, sizeof(*arg));
}

static void free_val_provider_contents(YkNativeValProvider* vp) {
    if (vp == NULL) {
        return;
    }
    free(vp->name);
    free(vp->type_sig);
    free(vp->val_bytes);
    free(vp->ctor_qualified_type);
    if (vp->ctor_args != NULL) {
        for (uint32_t ai = 0u; ai < vp->ctor_arg_count; ++ai) {
            free_stored_host_arg_contents(&vp->ctor_args[ai]);
        }
        free(vp->ctor_args);
    }
    memset(vp, 0, sizeof(*vp));
}

YkStatus yk_space_destroy(YkSpace* space) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (space->exec.enter_depth != 0u || space->exec.unwind_top != NULL) {
        ykrt_space_set_error(space, "cannot destroy a space while it is executing");
        return YK_ERR_DENIED;
    }
    if (space->parked_execs != NULL) {
        ykrt_space_set_error(space, "cannot destroy a space with unfinished coroutines");
        return YK_ERR_DENIED;
    }
    /* 先销毁 GC 堆（此时全部活跃与退役 VM/AOT 类型描述符仍然有效），再释放 VM 模块，最后释放 AOT 活跃槽、退役槽并归还 .ykn 映像引用 */
    ykrt_gc_destroy_space(space);
    if (g_vm_registered && g_vm_hooks.destroy_space != NULL && space->vm_state != NULL) {
        g_vm_hooks.destroy_space(space->vm_state);
        space->vm_state = NULL;
    }
    ykrt_aot_instances_destroy_all(space);
    ykrt_exec_free_storage(&space->exec);
    ykrt_type_rep_destroy_space(space);
    if (space->natives != NULL) {
        for (uint32_t i = 0; i < space->native_count; ++i) {
            free_native_entry_contents(&space->natives[i]);
        }
        free(space->natives);
    }
    if (space->val_providers != NULL) {
        for (uint32_t i = 0u; i < space->val_provider_count; ++i) {
            free_val_provider_contents(&space->val_providers[i]);
        }
        free(space->val_providers);
    }
    ykrt_host_types_destroy_space(space);
    if (space->external_dlls != NULL) {
        for (uint32_t i = 0; i < space->external_dll_count; ++i) {
            if (space->external_dlls[i] != NULL) {
                FreeLibrary((HMODULE)space->external_dlls[i]);
            }
        }
        free(space->external_dlls);
    }
    if (space->external_search_dirs != NULL) {
        for (uint32_t i = 0; i < space->external_search_dir_count; ++i) {
            free(space->external_search_dirs[i]);
        }
        free(space->external_search_dirs);
    }
    if (space->synth_array_descs != NULL) {
        for (uint32_t i = 0u; i < space->synth_array_desc_count; ++i) {
            if (space->synth_array_descs[i] != NULL) {
                free(space->synth_array_descs[i]->elem_type_sig);
                free(space->synth_array_descs[i]->runtime_name);
                free(space->synth_array_descs[i]);
            }
        }
        free(space->synth_array_descs);
    }
    if (space->proven_body_overrides != NULL) {
        for (uint32_t i = 0u; i < space->proven_body_override_count; ++i) {
            free(space->proven_body_overrides[i].importer_module);
            free(space->proven_body_overrides[i].provider_module);
            free(space->proven_body_overrides[i].body_key);
        }
        free(space->proven_body_overrides);
    }
    if (space->pending_body_overrides != NULL) {
        for (uint32_t i = 0u; i < space->pending_body_override_count; ++i) {
            free(space->pending_body_overrides[i].importer_module);
            free(space->pending_body_overrides[i].provider_module);
            free(space->pending_body_overrides[i].body_key);
        }
        free(space->pending_body_overrides);
    }
    for (uint32_t i = space->host_context_count; i > 0u; --i) {
        ykrt_run_host_cleanup(space, space->host_contexts[i - 1u].cleanup, space->host_contexts[i - 1u].context);
    }
    /* 宿主 cleanup 全部结束后才释放调用句柄、显式根与复合值根：cleanup 中仍可释放先前持有的资源 */
    ykrt_host_destroy_space_bindings(space);
    ykrt_gc_destroy_roots(space);
    free(space->host_contexts);
    free(space);
    return YK_OK;
}

YkStatus ykrt_space_check_thread_access(YkSpace* space) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    long tid = (long)GetCurrentThreadId();
    long pinned = InterlockedCompareExchange(&space->pinned_thread_id, 0L, 0L);
    long owner = InterlockedCompareExchange(&space->owner_thread_id, 0L, 0L);
    if (pinned != 0L && pinned != tid) {
        return YK_ERR_DENIED;
    }
    if (owner != 0L && owner != tid) {
        yk_panic(NULL, "space cannot be entered concurrently by multiple threads");
    }
    if (space->in_finalizer || space->in_host_cleanup) {
        ykrt_space_set_error(space, "space re-entry is forbidden inside a finalizer or host cleanup callback");
        return YK_ERR_DENIED;
    }
    return YK_OK;
}

YkStatus ykrt_space_check_release_access(YkSpace* space) {
    YkStatus st = ykrt_space_check_thread_affinity(space);
    if (st != YK_OK) {
        return st;
    }
    if (space->in_finalizer) {
        ykrt_space_set_error(space, "space re-entry is forbidden inside a finalizer");
        return YK_ERR_DENIED;
    }
    return YK_OK;
}

YkStatus ykrt_space_check_thread_affinity(YkSpace* space) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    long tid = (long)GetCurrentThreadId();
    long pinned = InterlockedCompareExchange(&space->pinned_thread_id, 0L, 0L);
    if (pinned != 0L && pinned != tid) {
        return YK_ERR_DENIED;
    }
    long owner = InterlockedCompareExchange(&space->owner_thread_id, 0L, 0L);
    if (owner != 0L && owner != tid) {
        yk_panic(NULL, "space cannot be entered concurrently by multiple threads");
    }
    return YK_OK;
}

int ykrt_space_thread_owns(const YkSpace* space) {
    if (space == NULL) {
        return 0;
    }
    long tid = (long)GetCurrentThreadId();
    long pinned = InterlockedCompareExchange((volatile long*)&space->pinned_thread_id, 0L, 0L);
    long owner = InterlockedCompareExchange((volatile long*)&space->owner_thread_id, 0L, 0L);
    return (pinned == 0L || pinned == tid) && (owner == 0L || owner == tid);
}

YkStatus yk_space_pin_current_thread(YkSpace* space) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    long tid = (long)GetCurrentThreadId();
    long owner = InterlockedCompareExchange(&space->owner_thread_id, 0L, 0L);
    if (owner != 0L && owner != tid) {
        return YK_ERR_DENIED;
    }
    long prev_pin = InterlockedCompareExchange(&space->pinned_thread_id, tid, 0L);
    if (prev_pin != 0L && prev_pin != tid) {
        return YK_ERR_DENIED;
    }
    return YK_OK;
}

YkStatus yk_space_unpin_thread(YkSpace* space) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    long tid = (long)GetCurrentThreadId();
    long owner = InterlockedCompareExchange(&space->owner_thread_id, 0L, 0L);
    if (owner != 0L && owner != tid) {
        return YK_ERR_DENIED;
    }
    long prev_pin = InterlockedCompareExchange(&space->pinned_thread_id, 0L, 0L);
    if (prev_pin == 0L) {
        return YK_OK;
    }
    if (prev_pin != tid) {
        return YK_ERR_DENIED;
    }
    InterlockedCompareExchange(&space->pinned_thread_id, 0L, tid);
    return YK_OK;
}

uint32_t yk_space_get_pinned_thread_id(const YkSpace* space) {
    if (space == NULL) {
        return 0u;
    }
    return (uint32_t)InterlockedCompareExchange((volatile long*)&space->pinned_thread_id, 0L, 0L);
}

void ykrt_space_enter(YkSpace* space) {
    if (space == NULL) {
        yk_panic(NULL, "cannot enter NULL space");
    }
    long tid = (long)GetCurrentThreadId();
    long pinned = InterlockedCompareExchange(&space->pinned_thread_id, 0L, 0L);
    if (pinned != 0L && pinned != tid) {
        yk_panic(NULL, "space cannot be entered from a non-pinned thread");
    }
    long prev = InterlockedCompareExchange(&space->owner_thread_id, tid, 0L);
    if (prev != 0L && prev != tid) {
        yk_panic(NULL, "space cannot be entered concurrently by multiple threads");
    }
    if (space->in_finalizer || space->in_host_cleanup) {
        yk_panic(space, "space re-entry is forbidden inside a finalizer");
    }
    if (space->exec.enter_depth == 0u) {
        ULONG_PTR low_limit = 0;
        ULONG_PTR high_limit = 0;
        GetCurrentThreadStackLimits(&low_limit, &high_limit);
        space->exec.stack_low_limit = (uintptr_t)low_limit;
        space->exec.stack_high_limit = (uintptr_t)high_limit;
    }
    ++space->exec.enter_depth;
}

void ykrt_space_leave(YkSpace* space) {
    if (space == NULL || space->exec.enter_depth == 0) {
        return;
    }
    --space->exec.enter_depth;
    if (space->exec.enter_depth == 0) {
        space->exec.stack_low_limit = 0u;
        space->exec.stack_high_limit = 0u;
        InterlockedExchange(&space->owner_thread_id, 0L);
    }
}

YkStatus yk_space_set_external_enabled(YkSpace* space, int enabled) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    space->external_enabled = (enabled != 0) ? 1 : 0;
    return YK_OK;
}

int yk_space_get_external_enabled(const YkSpace* space) {
    return (space != NULL) ? space->external_enabled : 0;
}

static wchar_t* utf8_to_wide_alloc(const char* utf8) {
    if (utf8 == NULL || utf8[0] == '\0') {
        return NULL;
    }
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, NULL, 0);
    if (n <= 0) {
        return NULL;
    }
    wchar_t* out = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (out == NULL) {
        return NULL;
    }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, out, n) <= 0) {
        free(out);
        return NULL;
    }
    return out;
}

static wchar_t* to_full_path_alloc(const wchar_t* path) {
    if (path == NULL || path[0] == L'\0') {
        return NULL;
    }
    DWORD needed = GetFullPathNameW(path, 0u, NULL, NULL);
    if (needed == 0u) {
        return NULL;
    }
    wchar_t* full = (wchar_t*)malloc(((size_t)needed + 1u) * sizeof(wchar_t));
    if (full == NULL) {
        return NULL;
    }
    DWORD written = GetFullPathNameW(path, needed + 1u, full, NULL);
    if (written == 0u || written > needed) {
        free(full);
        return NULL;
    }
    return full;
}

YkStatus yk_space_add_external_search_dir(YkSpace* space, const char* dir_utf8) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (dir_utf8 == NULL || dir_utf8[0] == '\0') {
        ykrt_space_set_error(space, "invalid arguments for yk_space_add_external_search_dir");
        return YK_ERR_INVALID_ARG;
    }
    wchar_t* wide = utf8_to_wide_alloc(dir_utf8);
    if (wide == NULL) {
        ykrt_space_set_error(space, "invalid UTF-8 path for external search directory");
        return YK_ERR_INVALID_ARG;
    }
    wchar_t* full = to_full_path_alloc(wide);
    free(wide);
    if (full == NULL) {
        ykrt_space_set_error(space, "failed resolving external search directory path");
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0u; i < space->external_search_dir_count; ++i) {
        if (_wcsicmp(space->external_search_dirs[i], full) == 0) {
            free(full);
            return YK_OK;
        }
    }
    if (space->external_search_dir_count >= space->external_search_dir_cap) {
        uint32_t new_cap = (space->external_search_dir_cap == 0u) ? 4u : (space->external_search_dir_cap * 2u);
        wchar_t** grown = (wchar_t**)realloc(space->external_search_dirs, sizeof(wchar_t*) * new_cap);
        if (grown == NULL) {
            free(full);
            ykrt_space_set_error(space, "out of memory registering external search directory");
            return YK_ERR_OOM;
        }
        space->external_search_dirs = grown;
        space->external_search_dir_cap = new_cap;
    }
    space->external_search_dirs[space->external_search_dir_count++] = full;
    return YK_OK;
}

int ykrt_space_external_enabled(const YkSpace* space) {
    return (space != NULL && space->external_enabled != 0) ? 1 : 0;
}

static int is_absolute_wide_path(const wchar_t* path) {
    if (path == NULL || path[0] == L'\0') {
        return 0;
    }
    if (path[0] == L'\\' || path[0] == L'/') {
        return 1;
    }
    if (path[1] == L':') {
        return 1;
    }
    return 0;
}

static wchar_t* join_wide_path_alloc(const wchar_t* dir, const wchar_t* rel) {
    size_t dlen = wcslen(dir);
    size_t rlen = wcslen(rel);
    int need_sep = (dlen > 0u && dir[dlen - 1u] != L'\\' && dir[dlen - 1u] != L'/') ? 1 : 0;
    size_t total = dlen + (size_t)need_sep + rlen + 1u;
    wchar_t* out = (wchar_t*)malloc(total * sizeof(wchar_t));
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, dir, dlen * sizeof(wchar_t));
    size_t pos = dlen;
    if (need_sep) {
        out[pos++] = L'\\';
    }
    memcpy(out + pos, rel, (rlen + 1u) * sizeof(wchar_t));
    return out;
}

static YkStatus space_track_external_dll(YkSpace* space, HMODULE hmod) {
    void* key = (void*)hmod;
    for (uint32_t i = 0u; i < space->external_dll_count; ++i) {
        if (space->external_dlls[i] == key) {
            /* 空间已持有该 HMODULE 引用，释放本次重复加载带来的额外引用计数 */
            FreeLibrary(hmod);
            return YK_OK;
        }
    }
    if (space->external_dll_count >= space->external_dll_cap) {
        uint32_t new_cap = (space->external_dll_cap == 0u) ? 8u : (space->external_dll_cap * 2u);
        void** grown = (void**)realloc(space->external_dlls, sizeof(void*) * new_cap);
        if (grown == NULL) {
            FreeLibrary(hmod);
            ykrt_space_set_error(space, "out of memory tracking external library");
            return YK_ERR_OOM;
        }
        space->external_dlls = grown;
        space->external_dll_cap = new_cap;
    }
    space->external_dlls[space->external_dll_count++] = key;
    return YK_OK;
}

YkStatus ykrt_space_resolve_external(YkSpace* space, const char* dll_name, const char* symbol_name, void** out_fn) {
    if (space == NULL || dll_name == NULL || dll_name[0] == '\0' || symbol_name == NULL || symbol_name[0] == '\0' || out_fn == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    *out_fn = NULL;
    if (!space->external_enabled) {
        ykrt_space_set_error(space, "@External is disabled in this space");
        return YK_ERR_DENIED;
    }

    wchar_t* wide_dll = utf8_to_wide_alloc(dll_name);
    if (wide_dll == NULL) {
        ykrt_space_format_error(space, "invalid UTF-8 external library name '%s'", dll_name);
        return YK_ERR_INVALID_ARG;
    }

    HMODULE hmod = NULL;
    if (!is_absolute_wide_path(wide_dll)) {
        for (uint32_t i = 0u; i < space->external_search_dir_count; ++i) {
            wchar_t* candidate = join_wide_path_alloc(space->external_search_dirs[i], wide_dll);
            if (candidate == NULL) {
                free(wide_dll);
                ykrt_space_set_error(space, "out of memory resolving external library path");
                return YK_ERR_OOM;
            }
            DWORD attrs = GetFileAttributesW(candidate);
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
                wchar_t* full_cand = to_full_path_alloc(candidate);
                const wchar_t* load_path = (full_cand != NULL) ? full_cand : candidate;
                hmod = LoadLibraryExW(load_path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
                free(full_cand);
                free(candidate);
                if (hmod != NULL) {
                    break;
                }
            } else {
                free(candidate);
            }
        }
        if (hmod == NULL) {
            hmod = LoadLibraryW(wide_dll);
        }
    } else {
        wchar_t* full_abs = to_full_path_alloc(wide_dll);
        const wchar_t* load_path = (full_abs != NULL) ? full_abs : wide_dll;
        hmod = LoadLibraryExW(load_path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (hmod == NULL) {
            hmod = LoadLibraryW(load_path);
        }
        free(full_abs);
    }
    free(wide_dll);

    if (hmod == NULL) {
        ykrt_space_format_error(space, "external library '%s' not found", dll_name);
        return YK_ERR_NOT_FOUND;
    }

    FARPROC proc = GetProcAddress(hmod, symbol_name);
    if (proc == NULL) {
        FreeLibrary(hmod);
        ykrt_space_format_error(space, "external symbol '%s' not found in '%s'", symbol_name, dll_name);
        return YK_ERR_NOT_FOUND;
    }

    YkStatus st = space_track_external_dll(space, hmod);
    if (st != YK_OK) {
        return st;
    }
    *out_fn = (void*)(uintptr_t)proc;
    return YK_OK;
}

const char* yk_space_last_error(const YkSpace* space) {
    if (space == NULL) {
        return "";
    }
    return space->last_error;
}

YkStatus yk_space_set_panic_hook(YkSpace* space, YkPanicHookFn hook, void* user_data) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    space->panic_hook = hook;
    space->panic_hook_user_data = user_data;
    return YK_OK;
}

YkStatus yk_space_set_vm_max_frames(YkSpace* space, uint32_t max_frames) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    space->vm_max_frames = (max_frames == 0u) ? YKRT_DEFAULT_VM_MAX_FRAMES : max_frames;
    return YK_OK;
}

uint32_t yk_space_get_vm_max_frames(const YkSpace* space) {
    if (space == NULL) {
        return 0u;
    }
    return (space->vm_max_frames > 0u) ? space->vm_max_frames : YKRT_DEFAULT_VM_MAX_FRAMES;
}

uint32_t ykrt_space_vm_max_frames(const YkSpace* space) {
    return yk_space_get_vm_max_frames(space);
}

static char* dup_cstr(const char* src) {
    if (src == NULL) {
        return NULL;
    }
    size_t len = strlen(src);
    char* copy = (char*)malloc(len + 1u);
    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, src, len + 1u);
    return copy;
}

static int dup_cstr_array(const char* const* src, uint32_t count, char*** out_arr) {
    *out_arr = NULL;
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
        if (src[i] == NULL || src[i][0] == '\0') {
            for (uint32_t j = 0u; j < i; ++j) {
                free(dst[j]);
            }
            free(dst);
            return 0;
        }
        dst[i] = dup_cstr(src[i]);
        if (dst[i] == NULL) {
            for (uint32_t j = 0u; j < i; ++j) {
                free(dst[j]);
            }
            free(dst);
            return 0;
        }
    }
    *out_arr = dst;
    return 1;
}

YkStatus ykrt_space_register_internal_native(YkSpace* space, const char* name, YkNativeFn fn) {
    if (space == NULL || name == NULL || name[0] == '\0' || fn == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0u; i < space->native_count; ++i) {
        if (strcmp(space->natives[i].name, name) == 0) {
            char* kept_name = space->natives[i].name;
            space->natives[i].name = NULL;
            free_native_entry_contents(&space->natives[i]);
            space->natives[i].name = kept_name;
            space->natives[i].fn = fn;
            space->natives[i].is_internal_std = 1u;
            return YK_OK;
        }
    }
    if (space->native_count >= space->native_cap) {
        uint32_t new_cap = (space->native_cap == 0u) ? 32u : (space->native_cap * 2u);
        YkNativeEntry* grown = (YkNativeEntry*)realloc(space->natives, sizeof(YkNativeEntry) * new_cap);
        if (grown == NULL) {
            ykrt_space_format_error(space, "out of memory registering internal native '%s'", name);
            return YK_ERR_OOM;
        }
        space->natives = grown;
        space->native_cap = new_cap;
    }
    char* copy = dup_cstr(name);
    if (copy == NULL) {
        return YK_ERR_OOM;
    }
    memset(&space->natives[space->native_count], 0, sizeof(YkNativeEntry));
    space->natives[space->native_count].name = copy;
    space->natives[space->native_count].fn = fn;
    space->natives[space->native_count].is_internal_std = 1u;
    ++space->native_count;
    return YK_OK;
}

/* 普通与带载荷原生函数共用的注册路径；binding 的初始引用在成功时转入注册表，失败时由调用方释放 */
static YkStatus bind_native_common(YkSpace* space, const char* name, YkNativeFn fn, YkNativeBinding* binding, const YkHostFuncSig* sig) {
    if (ykrt_space_has_active_frames(space)) {
        ykrt_space_set_error(space, "cannot bind native function while space has active call frames");
        return YK_ERR_INVALID_ARG;
    }
    if (sig->is_val > 1u || sig->return_type == NULL || sig->return_type[0] == '\0' || (sig->param_count > 0u && sig->param_types == NULL)) {
        ykrt_space_format_error(space, "invalid signature descriptor for native '%s'", name);
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t pi = 0u; pi < sig->param_count; ++pi) {
        if (sig->param_types[pi] == NULL || sig->param_types[pi][0] == '\0') {
            ykrt_space_format_error(space, "invalid empty parameter #%u signature for native '%s'", (unsigned)pi, name);
            return YK_ERR_INVALID_ARG;
        }
    }
    /* 原生函数：脚本传入实参（脚本流向宿主），宿主返回结果（宿主流向脚本）；装载前允许待取得声明，正式预检再完整核对 */
    YkStatus admit_st = ykrt_admit_func_sig_in_scope(space, name, NULL, sig->param_count, sig->param_types, sig->return_type, 0, 1);
    if (admit_st != YK_OK) {
        return admit_st;
    }

    int32_t replace_idx = -1;
    for (uint32_t i = 0u; i < space->native_count; ++i) {
        if (strcmp(space->natives[i].name, name) == 0) {
            if (space->natives[i].is_internal_std != 0u) {
                ykrt_space_format_error(space, "cannot overwrite internal std runtime primitive '%s'", name);
                return YK_ERR_INVALID_ARG;
            }
            replace_idx = (int32_t)i;
            break;
        }
    }

    YkNativeEntry fresh;
    memset(&fresh, 0, sizeof(fresh));
    fresh.name = dup_cstr(name);
    fresh.return_type = dup_cstr(sig->return_type);
    fresh.fn = fn;
    fresh.is_internal_std = 0u;
    if (fresh.name == NULL || fresh.return_type == NULL) {
        free(fresh.name);
        free(fresh.return_type);
        ykrt_space_format_error(space, "out of memory binding native '%s'", name);
        return YK_ERR_OOM;
    }
    fresh.is_val = sig->is_val;
    fresh.param_count = sig->param_count;
    if (!dup_cstr_array(sig->param_types, sig->param_count, &fresh.param_types)) {
        free_native_entry_contents(&fresh);
        ykrt_space_format_error(space, "out of memory binding native '%s'", name);
        return YK_ERR_OOM;
    }

    if (space->native_count >= space->native_cap && replace_idx < 0) {
        uint32_t new_cap = (space->native_cap == 0u) ? 32u : (space->native_cap * 2u);
        YkNativeEntry* grown = (YkNativeEntry*)realloc(space->natives, sizeof(YkNativeEntry) * new_cap);
        if (grown == NULL) {
            free_native_entry_contents(&fresh);
            ykrt_space_format_error(space, "out of memory expanding native binding table for '%s'", name);
            return YK_ERR_OOM;
        }
        space->natives = grown;
        space->native_cap = new_cap;
    }
    /* 自此不再失败：载荷引用转入注册表；重绑只释放注册表持有的旧引用，已装载模块仍保留各自的原绑定 */
    fresh.binding = binding;

    if (replace_idx >= 0) {
        free_native_entry_contents(&space->natives[replace_idx]);
        space->natives[replace_idx] = fresh;
        return YK_OK;
    }
    space->natives[space->native_count++] = fresh;
    return YK_OK;
}

YkStatus yk_space_bind_native(YkSpace* space, const char* name, YkNativeFn fn, const YkHostFuncSig* sig) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (name == NULL || name[0] == '\0' || fn == NULL || sig == NULL) {
        ykrt_space_set_error(space, "yk_space_bind_native requires a name, a function and a signature");
        return YK_ERR_INVALID_ARG;
    }
    return bind_native_common(space, name, fn, NULL, sig);
}

YkStatus yk_space_bind_native_ex(YkSpace* space, const char* name, YkNativeExFn fn, void* user_data, YkHostCleanupFn cleanup, const YkHostFuncSig* sig) {
    YkStatus st = (space != NULL) ? ykrt_space_check_thread_access(space) : YK_ERR_INVALID_ARG;
    if (st != YK_OK) {
        /* 门禁拒绝：不触碰空间状态，载荷直接交还宿主 */
        if (cleanup != NULL) {
            cleanup(user_data);
        }
        return st;
    }
    if (name == NULL || name[0] == '\0' || fn == NULL || sig == NULL) {
        ykrt_space_set_error(space, "yk_space_bind_native_ex requires a name, a function and a signature");
        st = YK_ERR_INVALID_ARG;
    }
    YkNativeBinding* binding = NULL;
    if (st == YK_OK) {
        binding = (YkNativeBinding*)calloc(1u, sizeof(YkNativeBinding));
        if (binding == NULL) {
            ykrt_space_format_error(space, "out of memory binding native '%s'", name);
            st = YK_ERR_OOM;
        } else {
            binding->space = space;
            binding->fn = fn;
            binding->user_data = user_data;
            binding->cleanup = cleanup;
            binding->refs = 1u;
            st = bind_native_common(space, name, NULL, binding, sig);
        }
    }
    if (st != YK_OK) {
        /* 注册失败：载荷从未被空间引用，立即在宿主清理上下文中交还 */
        free(binding);
        ykrt_run_host_cleanup(space, cleanup, user_data);
    }
    return st;
}

YkStatus yk_space_set_host_context(YkSpace* space, const void* key, void* context, YkHostCleanupFn cleanup) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (key == NULL) {
        ykrt_space_set_error(space, "host context key cannot be null");
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0u; i < space->host_context_count; ++i) {
        YkHostContextSlot* slot = &space->host_contexts[i];
        if (slot->key == key) {
            YkHostContextSlot old = *slot;
            slot->context = context;
            slot->cleanup = cleanup;
            if (old.context != context) {
                ykrt_run_host_cleanup(space, old.cleanup, old.context);
            }
            return YK_OK;
        }
    }
    if (space->host_context_count >= space->host_context_cap) {
        uint32_t new_cap = (space->host_context_cap == 0u) ? 4u : space->host_context_cap * 2u;
        YkHostContextSlot* grown = (YkHostContextSlot*)realloc(space->host_contexts, sizeof(YkHostContextSlot) * new_cap);
        if (grown == NULL) {
            ykrt_space_set_error(space, "out of memory registering host context");
            return YK_ERR_OOM;
        }
        space->host_contexts = grown;
        space->host_context_cap = new_cap;
    }
    space->host_contexts[space->host_context_count].key = key;
    space->host_contexts[space->host_context_count].context = context;
    space->host_contexts[space->host_context_count].cleanup = cleanup;
    ++space->host_context_count;
    return YK_OK;
}

void* yk_space_get_host_context(const YkSpace* space, const void* key) {
    if (space == NULL || ykrt_space_check_thread_access((YkSpace*)space) != YK_OK) {
        return NULL;
    }
    for (uint32_t i = 0u; i < space->host_context_count; ++i) {
        if (space->host_contexts[i].key == key) {
            return space->host_contexts[i].context;
        }
    }
    return NULL;
}

const YkTypeContractDesc* ykrt_find_type_contract_in_space_or_loading(const YkSpace* space, const char* loading_mod, uint32_t loading_type_count, const YkTypeContractDesc* loading_types, const char* qname, size_t qlen) {
    if (space == NULL || qname == NULL || qlen == 0u) {
        return NULL;
    }
    const char* dot = (const char*)memchr(qname, '.', qlen);
    if (dot == NULL || dot == qname) {
        return NULL;
    }
    size_t mod_len = (size_t)(dot - qname);
    if (loading_mod != NULL && strlen(loading_mod) == mod_len && memcmp(loading_mod, qname, mod_len) == 0) {
        if (loading_types == NULL) {
            return NULL;
        }
        for (uint32_t i = 0u; i < loading_type_count; ++i) {
            const char* cur = loading_types[i].qualified_name;
            if (cur != NULL && strlen(cur) == qlen && memcmp(cur, qname, qlen) == 0) {
                return &loading_types[i];
            }
        }
        return NULL;
    }

    char owner_buf[256];
    char qname_buf[512];
    if (mod_len >= sizeof(owner_buf) || qlen >= sizeof(qname_buf)) {
        return NULL;
    }
    memcpy(owner_buf, qname, mod_len);
    owner_buf[mod_len] = '\0';
    memcpy(qname_buf, qname, qlen);
    qname_buf[qlen] = '\0';

    {
        const YkAotModuleInstance* owner = ykrt_aot_instance_find_active(space, owner_buf);
        if (owner != NULL) {
            const YkModuleDesc* d = owner->desc;
            {
                for (uint32_t ti = 0u; ti < d->host_type_count; ++ti) {
                    if (d->host_types[ti].qualified_name != NULL && strcmp(d->host_types[ti].qualified_name, qname_buf) == 0) {
                        return &d->host_types[ti];
                    }
                }
                return NULL;
            }
        }
    }
    if (space->hot_swap_overlay != NULL && space->hot_swap_overlay->has_patched_module != NULL && space->hot_swap_overlay->has_patched_module(space->hot_swap_overlay->ctx, owner_buf)) {
        const YkTypeContractDesc* ov_desc = NULL;
        if (space->hot_swap_overlay->find_host_type_contract != NULL && space->hot_swap_overlay->find_host_type_contract(space->hot_swap_overlay->ctx, owner_buf, qname_buf, &ov_desc)) {
            return ov_desc;
        }
        return NULL;
    }
    if (g_vm_registered && g_vm_hooks.find_host_type_contract != NULL) {
        const YkTypeContractDesc* vm_desc = NULL;
        if (g_vm_hooks.find_host_type_contract(space->vm_state, owner_buf, qname_buf, &vm_desc)) {
            return vm_desc;
        }
    }
    return NULL;
}

static const YkNativeValProvider* find_val_provider(const YkSpace* space, const char* name) {
    if (space == NULL || name == NULL) {
        return NULL;
    }
    for (uint32_t i = 0u; i < space->val_provider_count; ++i) {
        if (space->val_providers[i].name != NULL && strcmp(space->val_providers[i].name, name) == 0) {
            return &space->val_providers[i];
        }
    }
    return NULL;
}

static uint64_t fnv1a64_bytes(const char* data, size_t len, uint64_t seed) {
    uint64_t h = seed;
    for (size_t i = 0u; i < len; ++i) {
        h ^= (uint64_t)(unsigned char)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t ykrt_compute_array_class_type_id(const char* elem_sig, size_t elem_len) {
    const char* prefix = "class:std.Array$";
    uint64_t h = fnv1a64_bytes(prefix, 16u, 14695981039346656037ULL);
    h = fnv1a64_bytes(elem_sig, elem_len, h);
    return (h == 0ULL) ? 1ULL : h;
}

int ykrt_is_builtin_pure_value_prim_sig(const char* sig, size_t sig_len, uint32_t* out_size, uint32_t* out_align) {
    uint32_t sz = 0u;
    uint32_t al = 0u;
    if ((sig_len == 7u && memcmp(sig, "Boolean", 7u) == 0) || (sig_len == 4u && memcmp(sig, "Byte", 4u) == 0) || (sig_len == 5u && memcmp(sig, "UByte", 5u) == 0)) {
        sz = 1u;
        al = 1u;
    } else if ((sig_len == 5u && memcmp(sig, "Short", 5u) == 0) || (sig_len == 6u && memcmp(sig, "UShort", 6u) == 0)) {
        sz = 2u;
        al = 2u;
    } else if ((sig_len == 3u && memcmp(sig, "Int", 3u) == 0) || (sig_len == 4u && memcmp(sig, "UInt", 4u) == 0) || (sig_len == 5u && memcmp(sig, "Float", 5u) == 0) || (sig_len == 4u && memcmp(sig, "Char", 4u) == 0)) {
        sz = 4u;
        al = 4u;
    } else if ((sig_len == 4u && memcmp(sig, "Long", 4u) == 0) || (sig_len == 5u && memcmp(sig, "ULong", 5u) == 0) || (sig_len == 6u && memcmp(sig, "Double", 6u) == 0)) {
        sz = 8u;
        al = 8u;
    } else if ((sig_len == 4u && memcmp(sig, "NInt", 4u) == 0) || (sig_len == 5u && memcmp(sig, "NUInt", 5u) == 0)) {
        sz = (uint32_t)sizeof(size_t);
        al = (uint32_t)_Alignof(size_t);
    } else {
        return 0;
    }
    if (out_size != NULL) {
        *out_size = sz;
    }
    if (out_align != NULL) {
        *out_align = al;
    }
    return 1;
}

static size_t align_up_abi(size_t v, size_t a) {
    if (a <= 1u) {
        return v;
    }
    return (v + a - 1u) & ~(a - 1u);
}

static YkStatus install_val_provider(YkSpace* space, YkNativeValProvider* fresh) {
    for (uint32_t i = 0u; i < space->val_provider_count; ++i) {
        if (strcmp(space->val_providers[i].name, fresh->name) == 0) {
            free_val_provider_contents(&space->val_providers[i]);
            space->val_providers[i] = *fresh;
            memset(fresh, 0, sizeof(*fresh));
            return YK_OK;
        }
    }
    if (space->val_provider_count >= space->val_provider_cap) {
        uint32_t new_cap = (space->val_provider_cap == 0u) ? 16u : (space->val_provider_cap * 2u);
        YkNativeValProvider* grown = (YkNativeValProvider*)realloc(space->val_providers, sizeof(YkNativeValProvider) * new_cap);
        if (grown == NULL) {
            ykrt_space_format_error(space, "out of memory expanding @Native val provider table for '%s'", fresh->name);
            free_val_provider_contents(fresh);
            return YK_ERR_OOM;
        }
        space->val_providers = grown;
        space->val_provider_cap = new_cap;
    }
    space->val_providers[space->val_provider_count++] = *fresh;
    memset(fresh, 0, sizeof(*fresh));
    return YK_OK;
}

YkStatus yk_space_provide_val(YkSpace* space, const char* name, const char* type_sig, const void* value_ptr, size_t value_size) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (name == NULL || name[0] == '\0' || type_sig == NULL || type_sig[0] == '\0' || value_ptr == NULL || value_size == 0u) {
        ykrt_space_set_error(space, "invalid arguments for yk_space_provide_val");
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_space_has_active_frames(space)) {
        ykrt_space_set_error(space, "cannot provide @Native val while space has active call frames");
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_admit_value_sig_in_scope(space, name, NULL, type_sig, strlen(type_sig), YKRT_FLOW_HOST_TO_SCRIPT, 1) != YK_OK) {
        return YK_ERR_INVALID_ARG;
    }
    YkSigAbiLayout layout;
    if (ykrt_resolve_sig_abi_layout(space, NULL, 0u, NULL, type_sig, strlen(type_sig), 0u, &layout)) {
        if (layout.is_ref != 0u) {
            if (value_size != sizeof(void*)) {
                ykrt_space_format_error(space, "reference @Native val '%s' ('%s') requires value_size == sizeof(void*)", name, type_sig);
                return YK_ERR_INVALID_ARG;
            }
            void* obj = NULL;
            memcpy(&obj, value_ptr, sizeof(void*));
            return yk_space_provide_ref(space, name, type_sig, obj);
        }
        if (layout.size > 0u && value_size != (size_t)layout.size) {
            ykrt_space_format_error(space, "@Native val '%s' ('%s') size mismatch: got %zu byte(s), expected %u", name, type_sig, value_size, (unsigned)layout.size);
            return YK_ERR_INVALID_ARG;
        }
        char err_buf[384];
        err_buf[0] = '\0';
        YkStatus vst = ykrt_validate_value_against_sig(space, NULL, 0u, NULL, type_sig, strlen(type_sig), value_ptr, 1, 0, err_buf, sizeof(err_buf), 0u);
        if (vst != YK_OK) {
            ykrt_space_format_error(space, "invalid value provided for @Native val '%s' ('%s'): %s", name, type_sig, err_buf[0] != '\0' ? err_buf : "type mismatch");
            return vst;
        }
    }

    YkNativeValProvider fresh;
    memset(&fresh, 0, sizeof(fresh));
    fresh.kind = YK_PROVIDE_VALUE;
    fresh.name = dup_cstr(name);
    fresh.type_sig = dup_cstr(type_sig);
    fresh.val_bytes = (uint8_t*)malloc(value_size);
    fresh.val_size = value_size;
    if (fresh.name == NULL || fresh.type_sig == NULL || fresh.val_bytes == NULL) {
        free_val_provider_contents(&fresh);
        ykrt_space_format_error(space, "out of memory providing @Native val '%s'", name);
        return YK_ERR_OOM;
    }
    memcpy(fresh.val_bytes, value_ptr, value_size);
    return install_val_provider(space, &fresh);
}

YkStatus yk_space_provide_ref(YkSpace* space, const char* name, const char* type_sig, void* obj) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (name == NULL || name[0] == '\0' || type_sig == NULL || type_sig[0] == '\0') {
        ykrt_space_set_error(space, "invalid arguments for yk_space_provide_ref");
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_space_has_active_frames(space)) {
        ykrt_space_set_error(space, "cannot provide @Native val reference while space has active call frames");
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_admit_value_sig_in_scope(space, name, NULL, type_sig, strlen(type_sig), YKRT_FLOW_HOST_TO_SCRIPT, 1) != YK_OK) {
        return YK_ERR_INVALID_ARG;
    }
    if (obj != NULL && !ykrt_gc_owns_object(space, obj)) {
        ykrt_space_format_error(space, "provided object reference for @Native val '%s' does not belong to this space", name);
        return YK_ERR_INVALID_ARG;
    }
    {
        char err_buf[384];
        err_buf[0] = '\0';
        YkStatus vst = ykrt_validate_value_against_sig(space, NULL, 0u, NULL, type_sig, strlen(type_sig), &obj, 1, 1, err_buf, sizeof(err_buf), 0u);
        if (vst != YK_OK) {
            ykrt_space_format_error(space, "invalid reference provided for @Native val '%s' ('%s'): %s", name, type_sig, err_buf[0] != '\0' ? err_buf : "type mismatch");
            return vst;
        }
    }
    YkNativeValProvider fresh;
    memset(&fresh, 0, sizeof(fresh));
    fresh.kind = YK_PROVIDE_REF;
    fresh.name = dup_cstr(name);
    fresh.type_sig = dup_cstr(type_sig);
    fresh.ref_obj = obj;
    if (fresh.name == NULL || fresh.type_sig == NULL) {
        free_val_provider_contents(&fresh);
        ykrt_space_format_error(space, "out of memory providing @Native val '%s'", name);
        return YK_ERR_OOM;
    }
    return install_val_provider(space, &fresh);
}

YkStatus yk_space_provide_construct(YkSpace* space, const char* name, const char* qualified_type_name, uint32_t arg_count, const YkHostArg* args) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (name == NULL || name[0] == '\0' || qualified_type_name == NULL || qualified_type_name[0] == '\0' || (arg_count > 0u && args == NULL)) {
        ykrt_space_set_error(space, "invalid arguments for yk_space_provide_construct");
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_space_has_active_frames(space)) {
        ykrt_space_set_error(space, "cannot register deferred construction plan while space has active call frames");
        return YK_ERR_INVALID_ARG;
    }
    if (strchr(qualified_type_name, '.') == NULL) {
        ykrt_space_format_error(space, "deferred construction target '%s' for @Native val '%s' must be a module-qualified type name", qualified_type_name, name);
        return YK_ERR_INVALID_ARG;
    }
    /* 装载前登记即对所有延迟构造实参签名执行流向准入（包括 null），已知非法立即拒绝且不被 pending 实参掩盖 */
    for (uint32_t ai = 0u; ai < arg_count; ++ai) {
        const YkHostArg* src = &args[ai];
        const char* eff_sig = NULL;
        if (src->kind == YK_ARG_UTF8_STR) {
            eff_sig = (src->type_sig != NULL && src->type_sig[0] != '\0') ? src->type_sig : "String";
        } else if (src->kind == YK_ARG_VALUE || src->kind == YK_ARG_REF) {
            if (src->type_sig == NULL || src->type_sig[0] == '\0') {
                ykrt_space_format_error(space, "invalid empty type_sig in argument #%u for @Native val '%s'", (unsigned)ai, name);
                return YK_ERR_INVALID_ARG;
            }
            eff_sig = src->type_sig;
        } else {
            ykrt_space_format_error(space, "unknown YkHostArgKind %d in argument #%u for @Native val '%s'", (int)src->kind, (unsigned)ai, name);
            return YK_ERR_INVALID_ARG;
        }
        YkStatus admit_st = ykrt_admit_value_sig_in_scope(space, name, NULL, eff_sig, strlen(eff_sig), YKRT_FLOW_HOST_TO_SCRIPT, 1);
        if (admit_st != YK_OK) {
            return admit_st;
        }
    }

    YkNativeValProvider fresh;
    memset(&fresh, 0, sizeof(fresh));
    fresh.kind = YK_PROVIDE_CONSTRUCT;
    fresh.name = dup_cstr(name);
    fresh.ctor_qualified_type = dup_cstr(qualified_type_name);
    fresh.ctor_arg_count = arg_count;
    if (fresh.name == NULL || fresh.ctor_qualified_type == NULL) {
        free_val_provider_contents(&fresh);
        ykrt_space_format_error(space, "out of memory registering deferred construction plan for '%s'", name);
        return YK_ERR_OOM;
    }
    if (arg_count > 0u) {
        fresh.ctor_args = (YkStoredHostArg*)calloc(arg_count, sizeof(YkStoredHostArg));
        if (fresh.ctor_args == NULL) {
            free_val_provider_contents(&fresh);
            return YK_ERR_OOM;
        }
        for (uint32_t ai = 0u; ai < arg_count; ++ai) {
            const YkHostArg* src = &args[ai];
            YkStoredHostArg* dst = &fresh.ctor_args[ai];
            dst->kind = src->kind;
            if (src->kind == YK_ARG_VALUE) {
                if (src->type_sig == NULL || src->type_sig[0] == '\0' || src->data == NULL || src->size == 0u) {
                    free_val_provider_contents(&fresh);
                    ykrt_space_format_error(space, "invalid YK_ARG_VALUE argument #%u for @Native val '%s'", (unsigned)ai, name);
                    return YK_ERR_INVALID_ARG;
                }
                YkSigAbiLayout arg_layout;
                if (ykrt_resolve_sig_abi_layout(space, NULL, 0u, NULL, src->type_sig, strlen(src->type_sig), 0u, &arg_layout)) {
                    if (arg_layout.is_ref != 0u) {
                        free_val_provider_contents(&fresh);
                        ykrt_space_format_error(space, "YK_ARG_VALUE argument #%u ('%s') for @Native val '%s' is a reference type; use YK_ARG_REF", (unsigned)ai, src->type_sig, name);
                        return YK_ERR_INVALID_ARG;
                    }
                    if (arg_layout.size > 0u && src->size != (size_t)arg_layout.size) {
                        free_val_provider_contents(&fresh);
                        ykrt_space_format_error(space, "YK_ARG_VALUE argument #%u ('%s') size mismatch for @Native val '%s': got %zu, expected %u", (unsigned)ai, src->type_sig, name, src->size, (unsigned)arg_layout.size);
                        return YK_ERR_INVALID_ARG;
                    }
                    char err_buf[384];
                    err_buf[0] = '\0';
                    YkStatus vst = ykrt_validate_value_against_sig(space, NULL, 0u, NULL, src->type_sig, strlen(src->type_sig), src->data, 1, 0, err_buf, sizeof(err_buf), 0u);
                    if (vst != YK_OK) {
                        free_val_provider_contents(&fresh);
                        ykrt_space_format_error(space, "invalid YK_ARG_VALUE argument #%u ('%s') for @Native val '%s': %s", (unsigned)ai, src->type_sig, name, err_buf[0] != '\0' ? err_buf : "type mismatch");
                        return vst;
                    }
                }
                dst->type_sig = dup_cstr(src->type_sig);
                dst->val_bytes = (uint8_t*)malloc(src->size);
                dst->val_size = src->size;
                if (dst->type_sig == NULL || dst->val_bytes == NULL) {
                    free_val_provider_contents(&fresh);
                    return YK_ERR_OOM;
                }
                memcpy(dst->val_bytes, src->data, src->size);
            } else if (src->kind == YK_ARG_UTF8_STR) {
                const char* eff_sig = (src->type_sig != NULL && src->type_sig[0] != '\0') ? src->type_sig : "String";
                if (strcmp(eff_sig, "String") != 0 && strcmp(eff_sig, "String?") != 0) {
                    free_val_provider_contents(&fresh);
                    ykrt_space_format_error(space, "YK_ARG_UTF8_STR argument #%u for @Native val '%s' must have type 'String' or 'String?', got '%s'", (unsigned)ai, name, eff_sig);
                    return YK_ERR_INVALID_ARG;
                }
                if ((src->size > 0u && src->data == NULL) || src->size > (size_t)UINT32_MAX) {
                    free_val_provider_contents(&fresh);
                    ykrt_space_format_error(space, "invalid UTF-8 string buffer in argument #%u for @Native val '%s'", (unsigned)ai, name);
                    return YK_ERR_INVALID_ARG;
                }
                dst->type_sig = dup_cstr(eff_sig);
                dst->utf8_str = (char*)malloc(src->size + 1u);
                dst->utf8_len = (uint32_t)src->size;
                if (dst->type_sig == NULL || dst->utf8_str == NULL) {
                    free_val_provider_contents(&fresh);
                    return YK_ERR_OOM;
                }
                if (src->size > 0u) {
                    memcpy(dst->utf8_str, src->data, src->size);
                }
                dst->utf8_str[src->size] = '\0';
            } else if (src->kind == YK_ARG_REF) {
                if (src->type_sig == NULL || src->type_sig[0] == '\0') {
                    free_val_provider_contents(&fresh);
                    ykrt_space_format_error(space, "YK_ARG_REF argument #%u for @Native val '%s' requires a non-empty type_sig", (unsigned)ai, name);
                    return YK_ERR_INVALID_ARG;
                }
                void* obj = (void*)src->data;
                if (obj != NULL && !ykrt_gc_owns_object(space, obj)) {
                    free_val_provider_contents(&fresh);
                    ykrt_space_format_error(space, "deferred constructor argument #%u for @Native val '%s' does not belong to this space", (unsigned)ai, name);
                    return YK_ERR_INVALID_ARG;
                }
                {
                    char err_buf[384];
                    err_buf[0] = '\0';
                    YkStatus vst = ykrt_validate_value_against_sig(space, NULL, 0u, NULL, src->type_sig, strlen(src->type_sig), &obj, 1, 1, err_buf, sizeof(err_buf), 0u);
                    if (vst != YK_OK) {
                        free_val_provider_contents(&fresh);
                        ykrt_space_format_error(space, "invalid YK_ARG_REF argument #%u ('%s') for @Native val '%s': %s", (unsigned)ai, src->type_sig, name, err_buf[0] != '\0' ? err_buf : "type mismatch");
                        return vst;
                    }
                }
                dst->type_sig = dup_cstr(src->type_sig);
                dst->ref_obj = obj;
                if (dst->type_sig == NULL) {
                    free_val_provider_contents(&fresh);
                    return YK_ERR_OOM;
                }
            } else {
                free_val_provider_contents(&fresh);
                ykrt_space_format_error(space, "unknown YkHostArgKind %d in argument #%u for @Native val '%s'", (int)src->kind, (unsigned)ai, name);
                return YK_ERR_INVALID_ARG;
            }
        }
    }
    return install_val_provider(space, &fresh);
}

static int ctor_type_matches_slot_sig(const char* ctor_qname, const char* slot_sig) {
    if (ctor_qname == NULL || slot_sig == NULL) {
        return 0;
    }
    if (strcmp(ctor_qname, slot_sig) == 0) {
        return 1;
    }
    size_t clen = strlen(ctor_qname);
    size_t slen = strlen(slot_sig);
    return (slen == clen + 1u && slot_sig[clen] == '?' && memcmp(ctor_qname, slot_sig, clen) == 0) ? 1 : 0;
}

static const YkTypeCtorContractDesc* match_deferred_plan_ctor(const YkTypeContractDesc* mt, const YkNativeValProvider* vp) {
    if (mt == NULL || vp == NULL) {
        return NULL;
    }
    for (uint32_t ci = 0u; ci < mt->ctor_count; ++ci) {
        const YkTypeCtorContractDesc* mc = &mt->ctors[ci];
        if (mc->param_count != vp->ctor_arg_count) {
            continue;
        }
        int ok = 1;
        for (uint32_t ai = 0u; ai < mc->param_count; ++ai) {
            const YkStoredHostArg* arg = &vp->ctor_args[ai];
            const char* p_sig = mc->param_type_sigs[ai];
            if (p_sig == NULL) {
                ok = 0;
                break;
            }
            if (arg->kind == YK_ARG_UTF8_STR) {
                if (strcmp(p_sig, "String") != 0 && strcmp(p_sig, "String?") != 0) {
                    ok = 0;
                    break;
                }
            } else if (strcmp(arg->type_sig, p_sig) != 0) {
                ok = 0;
                break;
            }
        }
        if (ok) {
            return mc;
        }
    }
    return NULL;
}

YkStatus ykrt_space_validate_native_val_slot(YkSpace* space, const char* module_name, const char* native_name, const char* type_sig, uint32_t expected_size, uint8_t is_ref, uint8_t allows_null, uint64_t expected_ref_type_id,
                                             uint32_t self_type_count, const YkTypeContractDesc* self_types) {
    if (space == NULL || module_name == NULL || native_name == NULL || type_sig == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    const YkNativeValProvider* vp = find_val_provider(space, native_name);
    if (vp == NULL) {
        for (uint32_t ei = 0u; ei < space->native_count; ++ei) {
            if (strcmp(space->natives[ei].name, native_name) == 0 && space->natives[ei].is_internal_std == 0u) {
                ykrt_space_format_error(space, "native '%s' kind mismatch in module '%s': host bound fun, module requires val", native_name, module_name);
                return YK_ERR_BAD_MODULE;
            }
        }
        ykrt_space_format_error(space, "missing @Native val provider '%s' required by module '%s'", native_name, module_name);
        return YK_ERR_NOT_FOUND;
    }

    const YkContractScope scope = {module_name, self_type_count, self_types};
    if (vp->kind == YK_PROVIDE_VALUE) {
        if (ykrt_admit_value_sig_in_scope(space, native_name, &scope, type_sig, strlen(type_sig), YKRT_FLOW_HOST_TO_SCRIPT, 0) != YK_OK) {
            return YK_ERR_BAD_MODULE;
        }
        if (strcmp(vp->type_sig, type_sig) != 0) {
            ykrt_space_format_error(space, "@Native val '%s' type mismatch in module '%s': host provided '%s', module requires '%s'", native_name, module_name, vp->type_sig, type_sig);
            return YK_ERR_BAD_MODULE;
        }
        if (vp->val_size != (size_t)expected_size) {
            ykrt_space_format_error(space, "@Native val '%s' size mismatch in module '%s': host provided %zu byte(s), module requires %u", native_name, module_name, vp->val_size, (unsigned)expected_size);
            return YK_ERR_BAD_MODULE;
        }
        if (is_ref != 0u) {
            void* obj = NULL;
            memcpy(&obj, vp->val_bytes, sizeof(void*));
            if (obj == NULL) {
                if (allows_null == 0u) {
                    ykrt_space_format_error(space, "@Native val '%s' in module '%s' has non-nullable type '%s', but host provided null", native_name, module_name, type_sig);
                    return YK_ERR_BAD_MODULE;
                }
            } else {
                if (!ykrt_gc_owns_object(space, obj) || (expected_ref_type_id != 0ULL && !yk_is_instance(obj, expected_ref_type_id))) {
                    ykrt_space_format_error(space, "provided object for @Native val '%s' in module '%s' is not a valid instance of '%s'", native_name, module_name, type_sig);
                    return YK_ERR_BAD_MODULE;
                }
            }
            char err_buf[384];
            err_buf[0] = '\0';
            if (ykrt_validate_value_against_sig(space, module_name, self_type_count, self_types, type_sig, strlen(type_sig), &obj, 0, 1, err_buf, sizeof(err_buf), 0u) != YK_OK) {
                ykrt_space_format_error(space, "provided object for @Native val '%s' in module '%s' failed '%s' validation: %s", native_name, module_name, type_sig, err_buf);
                return YK_ERR_BAD_MODULE;
            }
            return YK_OK;
        }
        YkStatus cvst = ykrt_host_types_check_value_sig(space, &(YkContractScope){module_name, self_type_count, self_types}, "@Native val", native_name, type_sig, strlen(type_sig));
        if (cvst != YK_OK) {
            return cvst;
        }
        {
            char err_buf[384];
            err_buf[0] = '\0';
            if (ykrt_validate_value_against_sig(space, module_name, self_type_count, self_types, type_sig, strlen(type_sig), vp->val_bytes, 0, 0, err_buf, sizeof(err_buf), 0u) != YK_OK) {
                ykrt_space_format_error(space, "provided value for @Native val '%s' in module '%s' failed '%s' validation: %s", native_name, module_name, type_sig, err_buf);
                return YK_ERR_BAD_MODULE;
            }
        }
        return YK_OK;
    }

    if (vp->kind == YK_PROVIDE_REF) {
        if (ykrt_admit_value_sig_in_scope(space, native_name, &scope, type_sig, strlen(type_sig), YKRT_FLOW_HOST_TO_SCRIPT, 0) != YK_OK) {
            return YK_ERR_BAD_MODULE;
        }
        if (is_ref == 0u) {
            ykrt_space_format_error(space, "@Native val '%s' in module '%s' has value type '%s', cannot provide object reference", native_name, module_name, type_sig);
            return YK_ERR_BAD_MODULE;
        }
        if (strcmp(vp->type_sig, type_sig) != 0) {
            ykrt_space_format_error(space, "@Native val '%s' type mismatch in module '%s': host provided '%s', module requires '%s'", native_name, module_name, vp->type_sig, type_sig);
            return YK_ERR_BAD_MODULE;
        }
        if (vp->ref_obj == NULL) {
            if (allows_null == 0u) {
                ykrt_space_format_error(space, "@Native val '%s' in module '%s' has non-nullable type '%s', but host provided null", native_name, module_name, type_sig);
                return YK_ERR_BAD_MODULE;
            }
        } else {
            if (!ykrt_gc_owns_object(space, vp->ref_obj) || (expected_ref_type_id != 0ULL && !yk_is_instance(vp->ref_obj, expected_ref_type_id))) {
                ykrt_space_format_error(space, "provided object for @Native val '%s' in module '%s' is not a valid instance of '%s'", native_name, module_name, type_sig);
                return YK_ERR_BAD_MODULE;
            }
        }
        {
            char err_buf[384];
            err_buf[0] = '\0';
            if (ykrt_validate_value_against_sig(space, module_name, self_type_count, self_types, type_sig, strlen(type_sig), &vp->ref_obj, 0, 1, err_buf, sizeof(err_buf), 0u) != YK_OK) {
                ykrt_space_format_error(space, "provided object for @Native val '%s' in module '%s' failed '%s' validation: %s", native_name, module_name, type_sig, err_buf);
                return YK_ERR_BAD_MODULE;
            }
        }
        return YK_OK;
    }

    /* YK_PROVIDE_CONSTRUCT：同模块或已加载模块公开类型延迟构造计划 */
    if (ykrt_admit_value_sig_in_scope(space, native_name, &scope, type_sig, strlen(type_sig), YKRT_FLOW_HOST_TO_SCRIPT, 0) != YK_OK) {
        return YK_ERR_BAD_MODULE;
    }
    if (!ctor_type_matches_slot_sig(vp->ctor_qualified_type, type_sig)) {
        ykrt_space_format_error(space, "deferred construction plan for @Native val '%s' in module '%s' targets '%s', but module requires '%s'", native_name, module_name, vp->ctor_qualified_type, type_sig);
        return YK_ERR_BAD_MODULE;
    }
    const YkTypeContractDesc* mt = ykrt_find_type_contract_in_space_or_loading(space, module_name, self_type_count, self_types, vp->ctor_qualified_type, strlen(vp->ctor_qualified_type));
    if (mt == NULL) {
        ykrt_space_format_error(space, "deferred construction target type '%s' for @Native val '%s' was not found as a public non-generic type", vp->ctor_qualified_type, native_name);
        return YK_ERR_BAD_MODULE;
    }
    if (mt->kind != (uint8_t)YK_HOST_TYPE_CLASS && mt->kind != (uint8_t)YK_HOST_TYPE_STRUCT) {
        ykrt_space_format_error(space, "deferred construction target '%s' for @Native val '%s' must be a public class or struct, got %s", vp->ctor_qualified_type, native_name, ykrt_host_type_kind_name(mt->kind));
        return YK_ERR_BAD_MODULE;
    }
    const YkTypeCtorContractDesc* mc = match_deferred_plan_ctor(mt, vp);
    if (mc == NULL) {
        ykrt_space_format_error(space, "deferred construction plan for @Native val '%s' does not match any public constructor of '%s'", native_name, vp->ctor_qualified_type);
        return YK_ERR_BAD_MODULE;
    }
    if (mc->has_hidden_context != 0u || mc->export_symbol_key == NULL) {
        ykrt_space_format_error(space, "constructor of '%s' for @Native val '%s' requires a compiler plugin hidden context parameter and cannot be called from host", vp->ctor_qualified_type, native_name);
        return YK_ERR_BAD_MODULE;
    }
    for (uint32_t ai = 0u; ai < mc->param_count; ++ai) {
        const YkStoredHostArg* arg = &vp->ctor_args[ai];
        const char* p_sig = mc->param_type_sigs[ai];
        if (ykrt_admit_value_sig_in_scope(space, native_name, &scope, p_sig, strlen(p_sig), YKRT_FLOW_HOST_TO_SCRIPT, 0) != YK_OK) {
            return YK_ERR_BAD_MODULE;
        }
        YkSigAbiLayout p_layout;
        if (!ykrt_resolve_sig_abi_layout(space, module_name, self_type_count, self_types, p_sig, strlen(p_sig), 0u, &p_layout)) {
            ykrt_space_format_error(space, "cannot resolve ABI layout for parameter #%u ('%s') in deferred constructor of '%s'", (unsigned)ai, p_sig, vp->ctor_qualified_type);
            return YK_ERR_BAD_MODULE;
        }
        if (arg->kind == YK_ARG_VALUE) {
            if (p_layout.is_ref != 0u) {
                ykrt_space_format_error(space, "deferred constructor argument #%u ('%s') for @Native val '%s' is a reference type; use YK_ARG_REF or YK_ARG_UTF8_STR", (unsigned)ai, p_sig, native_name);
                return YK_ERR_BAD_MODULE;
            }
            if (arg->val_size != (size_t)p_layout.size) {
                ykrt_space_format_error(space, "deferred constructor argument #%u ('%s') size mismatch for @Native val '%s': got %zu, expected %u", (unsigned)ai, p_sig, native_name, arg->val_size, (unsigned)p_layout.size);
                return YK_ERR_BAD_MODULE;
            }
            YkStatus vst = ykrt_host_types_check_value_sig(space, &(YkContractScope){module_name, self_type_count, self_types}, "@Native val", native_name, p_sig, strlen(p_sig));
            if (vst != YK_OK) {
                return vst;
            }
            char err_buf[384];
            err_buf[0] = '\0';
            if (ykrt_validate_value_against_sig(space, module_name, self_type_count, self_types, p_sig, strlen(p_sig), arg->val_bytes, 0, 0, err_buf, sizeof(err_buf), 0u) != YK_OK) {
                ykrt_space_format_error(space, "deferred constructor argument #%u ('%s') for @Native val '%s' failed validation: %s", (unsigned)ai, p_sig, native_name, err_buf);
                return YK_ERR_BAD_MODULE;
            }
        } else if (arg->kind == YK_ARG_REF) {
            if (p_layout.is_ref == 0u) {
                ykrt_space_format_error(space, "deferred constructor argument #%u ('%s') for @Native val '%s' is a value type; use YK_ARG_VALUE", (unsigned)ai, p_sig, native_name);
                return YK_ERR_BAD_MODULE;
            }
            if (arg->ref_obj == NULL) {
                if (p_layout.allows_null == 0u) {
                    ykrt_space_format_error(space, "deferred constructor argument #%u ('%s') for @Native val '%s' is non-nullable, got null", (unsigned)ai, p_sig, native_name);
                    return YK_ERR_BAD_MODULE;
                }
            } else if (!ykrt_gc_owns_object(space, arg->ref_obj) || (p_layout.ref_type_id != 0ULL && !yk_is_instance(arg->ref_obj, p_layout.ref_type_id))) {
                ykrt_space_format_error(space, "deferred constructor argument #%u for @Native val '%s' is not a valid instance of '%s'", (unsigned)ai, native_name, p_sig);
                return YK_ERR_BAD_MODULE;
            }
            char err_buf[384];
            err_buf[0] = '\0';
            if (ykrt_validate_value_against_sig(space, module_name, self_type_count, self_types, p_sig, strlen(p_sig), &arg->ref_obj, 0, 1, err_buf, sizeof(err_buf), 0u) != YK_OK) {
                ykrt_space_format_error(space, "deferred constructor argument #%u ('%s') for @Native val '%s' failed validation: %s", (unsigned)ai, p_sig, native_name, err_buf);
                return YK_ERR_BAD_MODULE;
            }
        }
    }
    return YK_OK;
}

YkStatus ykrt_space_validate_and_bind_host_contracts(YkSpace* space, const char* module_name, uint32_t mod_type_count, const YkTypeContractDesc* mod_types, uint32_t native_req_count, const YkNativeReqDesc* native_reqs,
                                                     YkBoundNative* out_bound_natives) {
    if (space == NULL || module_name == NULL) {
        return YK_ERR_INVALID_ARG;
    }

    /* 1. 校验宿主在当前空间中针对该模块注册的全部 YkHostTypeSpec */
    const YkContractScope scope = {module_name, mod_type_count, mod_types};
    YkStatus hst = ykrt_host_types_validate_module(space, &scope);
    if (hst != YK_OK) {
        return hst;
    }

    /* 2. 校验模块声明的全部 @Native 签名需求，并写入绑定函数表 */
    if (native_req_count > 0u && native_reqs == NULL) {
        ykrt_space_format_error(space, "invalid module '%s': missing native requirement table", module_name);
        return YK_ERR_BAD_MODULE;
    }
    const int is_std_mod = (strcmp(module_name, "std") == 0);
    for (uint32_t ni = 0u; ni < native_req_count; ++ni) {
        const YkNativeReqDesc* req = &native_reqs[ni];
        if (req->name == NULL || req->name[0] == '\0' || req->ret_type_sig == NULL || req->ret_type_sig[0] == '\0' || (req->param_count > 0u && req->param_type_sigs == NULL)) {
            ykrt_space_format_error(space, "invalid module '%s': malformed native requirement entry #%u", module_name, (unsigned)ni);
            return YK_ERR_BAD_MODULE;
        }
        if (req->is_val != 0u) {
            /* @Native val 提供项由阶段 ① 的 ykrt_space_validate_native_val_slot 按全局槽元数据逐项精确核验 */
            if (find_val_provider(space, req->name) == NULL) {
                for (uint32_t ei = 0u; ei < space->native_count; ++ei) {
                    if (strcmp(space->natives[ei].name, req->name) == 0 && space->natives[ei].is_internal_std == 0u) {
                        ykrt_space_format_error(space, "native '%s' kind mismatch in module '%s': host bound fun, module requires val", req->name, module_name);
                        return YK_ERR_BAD_MODULE;
                    }
                }
                ykrt_space_format_error(space, "missing @Native val provider '%s' required by module '%s'", req->name, module_name);
                return YK_ERR_NOT_FOUND;
            }
            continue;
        }
        if (find_val_provider(space, req->name) != NULL) {
            ykrt_space_format_error(space, "native '%s' kind mismatch in module '%s': host provided val, module requires fun", req->name, module_name);
            return YK_ERR_BAD_MODULE;
        }
        const YkNativeEntry* found = NULL;
        for (uint32_t ei = 0u; ei < space->native_count; ++ei) {
            if (strcmp(space->natives[ei].name, req->name) == 0) {
                found = &space->natives[ei];
                break;
            }
        }
        if (found == NULL) {
            ykrt_space_format_error(space, "missing native function '%s'", req->name);
            return YK_ERR_NOT_FOUND;
        }
        if (found->is_internal_std != 0u) {
            if (!is_std_mod) {
                ykrt_space_format_error(space, "native '%s' is an internal std runtime primitive and cannot be bound by module '%s'", req->name, module_name);
                return YK_ERR_BAD_MODULE;
            }
            if (out_bound_natives != NULL) {
                out_bound_natives[ni].fn = found->fn;
                out_bound_natives[ni].binding = NULL;
            }
            continue;
        }
        if (found->is_val != req->is_val) {
            ykrt_space_format_error(space, "native '%s' kind mismatch in module '%s': host bound %s, module requires %s", req->name, module_name, found->is_val ? "val" : "fun", req->is_val ? "val" : "fun");
            return YK_ERR_BAD_MODULE;
        }
        if (found->param_count != req->param_count) {
            ykrt_space_format_error(space, "native '%s' parameter count mismatch in module '%s': host bound %u parameter(s), module requires %u", req->name, module_name, (unsigned)found->param_count, (unsigned)req->param_count);
            return YK_ERR_BAD_MODULE;
        }
        for (uint32_t pi = 0u; pi < req->param_count; ++pi) {
            if (req->param_type_sigs[pi] == NULL || !ykrt_type_sig_same_cstr(found->param_types[pi], req->param_type_sigs[pi])) {
                ykrt_space_format_error(space, "native '%s' parameter #%u type mismatch in module '%s': host bound '%s', module requires '%s'", req->name, (unsigned)pi, module_name, found->param_types[pi],
                                        req->param_type_sigs[pi] != NULL ? req->param_type_sigs[pi] : "<null>");
                return YK_ERR_BAD_MODULE;
            }
        }
        if (!ykrt_type_sig_same_cstr(found->return_type, req->ret_type_sig)) {
            ykrt_space_format_error(space, "native '%s' return type mismatch in module '%s': host bound '%s', module requires '%s'", req->name, module_name, found->return_type, req->ret_type_sig);
            return YK_ERR_BAD_MODULE;
        }
        if (ykrt_admit_func_sig_in_scope(space, req->name, &scope, req->param_count, req->param_type_sigs, req->ret_type_sig, 0, 0) != YK_OK) {
            return YK_ERR_BAD_MODULE;
        }
        for (uint32_t pi = 0u; pi < req->param_count; ++pi) {
            YkStatus vst = ykrt_host_types_check_value_sig(space, &scope, "@Native", req->name, req->param_type_sigs[pi], strlen(req->param_type_sigs[pi]));
            if (vst != YK_OK) {
                return vst;
            }
        }
        YkStatus rvst = ykrt_host_types_check_value_sig(space, &scope, "@Native", req->name, req->ret_type_sig, strlen(req->ret_type_sig));
        if (rvst != YK_OK) {
            return rvst;
        }
        if (out_bound_natives != NULL) {
            out_bound_natives[ni].fn = found->fn;
            out_bound_natives[ni].binding = found->binding;
            if (found->binding != NULL) {
                ++found->binding->refs;
            }
        }
    }

    return YK_OK;
}

static void std_native_print(YkSpace* space, void* args, void* ret) {
    (void)space;
    (void)ret;
    const YkString* str = NULL;
    if (args != NULL) {
        memcpy(&str, args, sizeof(str));
    }
    if (str != NULL && str->byte_len > 0) {
        fwrite(str->data, 1u, str->byte_len, stdout);
        fflush(stdout);
    }
}

static void std_native_println(YkSpace* space, void* args, void* ret) {
    (void)space;
    (void)ret;
    const YkString* str = NULL;
    if (args != NULL) {
        memcpy(&str, args, sizeof(str));
    }
    if (str != NULL && str->byte_len > 0) {
        fwrite(str->data, 1u, str->byte_len, stdout);
    }
    fputc('\n', stdout);
    fflush(stdout);
}

static void std_native_str_byte_at(YkSpace* space, void* args, void* ret) {
    typedef struct {
        YkString* str;
        int32_t index;
    } StrByteAtArgs;
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.str_byte_at");
    }
    StrByteAtArgs a;
    memcpy(&a, args, sizeof(a));
    if (a.str == NULL) {
        yk_panic(space, "null string in yk.str_byte_at");
    }
    uint32_t len = yk_string_len(a.str);
    if (a.index < 0 || (uint32_t)a.index >= len) {
        yk_panic(space, "String.bytes index out of bounds");
    }
    uint8_t byte_val = (uint8_t)yk_string_data(a.str)[a.index];
    if (ret != NULL) {
        memcpy(ret, &byte_val, sizeof(byte_val));
    }
}

static void std_native_raw_decode_utf8(YkSpace* space, void* args, void* ret) {
    typedef struct {
        YkRawArray* raw;
        int32_t start_index;
        int32_t count;
    } RawDecodeUtf8Args;
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.raw_decode_utf8");
    }
    RawDecodeUtf8Args a;
    memcpy(&a, args, sizeof(a));
    if (a.raw == NULL) {
        yk_panic(space, "null buffer in decodeToUtf8");
    }
    if (a.start_index < 0 || a.count < 0 || (uint32_t)a.start_index > a.raw->length || (uint32_t)a.count > a.raw->length - (uint32_t)a.start_index) {
        yk_panic(space, "decodeToUtf8 range out of bounds");
    }
    const char* ptr = (const char*)((const uint8_t*)a.raw + a.raw->data_offset + (size_t)(uint32_t)a.start_index);
    YkString* out = yk_string_new(space, ptr, (uint32_t)a.count);
    if (ret != NULL) {
        memcpy(ret, &out, sizeof(out));
    }
}

static void std_native_raw_copy_str_bytes(YkSpace* space, void* args, void* ret) {
    (void)ret;
    typedef struct {
        const YkString* str;
        YkRawArray* dst;
        int32_t dst_offset;
    } RawCopyStrBytesArgs;
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.raw_copy_str_bytes");
    }
    RawCopyStrBytesArgs a;
    memcpy(&a, args, sizeof(a));
    if (a.str == NULL || a.dst == NULL) {
        yk_panic(space, "null argument in yk.raw_copy_str_bytes");
    }
    uint32_t slen = yk_string_len(a.str);
    if (a.dst_offset < 0 || (uint32_t)a.dst_offset > a.dst->length || slen > a.dst->length - (uint32_t)a.dst_offset) {
        yk_panic(space, "string byte copy range out of bounds");
    }
    if (slen > 0u) {
        uint8_t* dst_ptr = (uint8_t*)a.dst + a.dst->data_offset + (size_t)(uint32_t)a.dst_offset;
        memcpy(dst_ptr, yk_string_data(a.str), (size_t)slen);
    }
}

static void std_native_str_cmp(YkSpace* space, void* args, void* ret) {
    typedef struct {
        const YkString* a;
        const YkString* b;
    } StrCmpArgs;
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.str_cmp");
    }
    StrCmpArgs a;
    memcpy(&a, args, sizeof(a));
    int32_t cmp = ykrt_string_cmp(a.a, a.b);
    if (ret != NULL) {
        memcpy(ret, &cmp, sizeof(cmp));
    }
}

/* 检查空间级 @External 能力开关；std.ffi 所有底层原语入口均须前置调用。 */
static void ffi_require_external(YkSpace* space) {
    if (space == NULL || !space->external_enabled) {
        yk_panic(space, "external interop is disabled in this space");
    }
}

/* 按标准 UTF-8 规则读取下一个码位；遇到孤立/非法字节时回退为 U+FFFD。 */
static uint32_t ffi_utf8_next_cp(const uint8_t* bytes, uint32_t len, uint32_t* io_pos) {
    uint32_t pos = *io_pos;
    uint8_t b0 = bytes[pos];
    if (b0 < 0x80u) {
        *io_pos = pos + 1u;
        return (uint32_t)b0;
    }
    if ((b0 >= 0xC2u && b0 <= 0xDFu) && (pos + 1u) < len) {
        uint8_t b1 = bytes[pos + 1u];
        if ((b1 & 0xC0u) == 0x80u) {
            *io_pos = pos + 2u;
            return ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(b1 & 0x3Fu);
        }
    } else if ((b0 >= 0xE0u && b0 <= 0xEFu) && (pos + 2u) < len) {
        uint8_t b1 = bytes[pos + 1u];
        uint8_t b2 = bytes[pos + 2u];
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
            uint32_t cp = ((uint32_t)(b0 & 0x0Fu) << 12) | ((uint32_t)(b1 & 0x3Fu) << 6) | (uint32_t)(b2 & 0x3Fu);
            if (cp >= 0x800u && (cp < 0xD800u || cp > 0xDFFFu)) {
                *io_pos = pos + 3u;
                return cp;
            }
        }
    } else if ((b0 >= 0xF0u && b0 <= 0xF4u) && (pos + 3u) < len) {
        uint8_t b1 = bytes[pos + 1u];
        uint8_t b2 = bytes[pos + 2u];
        uint8_t b3 = bytes[pos + 3u];
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
            uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(b1 & 0x3Fu) << 12) | ((uint32_t)(b2 & 0x3Fu) << 6) | (uint32_t)(b3 & 0x3Fu);
            if (cp >= 0x10000u && cp <= 0x10FFFFu) {
                *io_pos = pos + 4u;
                return cp;
            }
        }
    }
    *io_pos = pos + 1u;
    return 0xFFFDu;
}

/* 统计 UTF-8 字节串转为 UTF-16LE 所需的码元数（不含末尾 NUL，保留中间 \0）。 */
static uint32_t ffi_utf16_count_from_utf8(const uint8_t* bytes, uint32_t len) {
    uint32_t pos = 0u;
    uint32_t units = 0u;
    while (pos < len) {
        uint32_t cp = ffi_utf8_next_cp(bytes, len, &pos);
        units += (cp <= 0xFFFFu) ? 1u : 2u;
    }
    return units;
}

/* 纯 C11 将 UTF-8 字节串编码为 UTF-16LE 码元并追加末尾 0x0000（绝不触碰 Win32 LastError）。 */
static void ffi_write_utf16_from_utf8(const uint8_t* bytes, uint32_t len, uint16_t* dst) {
    uint32_t pos = 0u;
    uint32_t out_idx = 0u;
    while (pos < len) {
        uint32_t cp = ffi_utf8_next_cp(bytes, len, &pos);
        if (cp <= 0xFFFFu) {
            dst[out_idx++] = (uint16_t)cp;
        } else {
            uint32_t v = cp - 0x10000u;
            dst[out_idx++] = (uint16_t)(0xD800u + (v >> 10));
            dst[out_idx++] = (uint16_t)(0xDC00u + (v & 0x3FFu));
        }
    }
    dst[out_idx] = 0u;
}

static size_t ffi_utf8_len_of_cp(uint32_t cp) {
    if (cp < 0x80u) {
        return 1u;
    }
    if (cp < 0x800u) {
        return 2u;
    }
    if (cp <= 0xFFFFu) {
        return 3u;
    }
    return 4u;
}

static size_t ffi_emit_utf8_cp(uint8_t* dst, size_t off, uint32_t cp) {
    if (cp < 0x80u) {
        dst[off] = (uint8_t)cp;
        return off + 1u;
    }
    if (cp < 0x800u) {
        dst[off] = (uint8_t)(0xC0u | (cp >> 6));
        dst[off + 1u] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return off + 2u;
    }
    if (cp <= 0xFFFFu) {
        dst[off] = (uint8_t)(0xE0u | (cp >> 12));
        dst[off + 1u] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        dst[off + 2u] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return off + 3u;
    }
    dst[off] = (uint8_t)(0xF0u | (cp >> 18));
    dst[off + 1u] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
    dst[off + 2u] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
    dst[off + 3u] = (uint8_t)(0x80u | (cp & 0x3Fu));
    return off + 4u;
}

/* 纯 C11 将 UTF-16LE 码元序列解码为 YaniKo UTF-8 String（孤立代理转 U+FFFD，保留内嵌 \0）。 */
static YkString* ffi_utf16_decode_to_string(YkSpace* space, const uint8_t* raw_bytes, size_t unit_count) {
    if (unit_count == 0u) {
        return yk_string_new(space, "", 0u);
    }
    size_t total_utf8 = 0u;
    for (size_t i = 0u; i < unit_count;) {
        uint16_t u = 0u;
        memcpy(&u, raw_bytes + (i * sizeof(uint16_t)), sizeof(u));
        uint32_t cp = 0u;
        if (u >= 0xD800u && u <= 0xDBFFu) {
            if ((i + 1u) < unit_count) {
                uint16_t u2 = 0u;
                memcpy(&u2, raw_bytes + ((i + 1u) * sizeof(uint16_t)), sizeof(u2));
                if (u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                    cp = 0x10000u + (((uint32_t)(u - 0xD800u) << 10) | (uint32_t)(u2 - 0xDC00u));
                    i += 2u;
                } else {
                    cp = 0xFFFDu;
                    i += 1u;
                }
            } else {
                cp = 0xFFFDu;
                i += 1u;
            }
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            cp = 0xFFFDu;
            i += 1u;
        } else {
            cp = (uint32_t)u;
            i += 1u;
        }
        size_t add = ffi_utf8_len_of_cp(cp);
        if (total_utf8 > ((size_t)UINT32_MAX - 1u) - add) {
            yk_panic(space, "decoded wide string exceeds maximum String length");
        }
        total_utf8 += add;
    }

    uint8_t stack_buf[4096];
    uint8_t* out_buf = stack_buf;
    uint8_t* heap_buf = NULL;
    if (total_utf8 > sizeof(stack_buf)) {
        heap_buf = (uint8_t*)malloc(total_utf8);
        if (heap_buf == NULL) {
            yk_panic(space, "out of memory decoding wide string");
        }
        out_buf = heap_buf;
    }

    size_t w = 0u;
    for (size_t i = 0u; i < unit_count;) {
        uint16_t u = 0u;
        memcpy(&u, raw_bytes + (i * sizeof(uint16_t)), sizeof(u));
        uint32_t cp = 0u;
        if (u >= 0xD800u && u <= 0xDBFFu) {
            if ((i + 1u) < unit_count) {
                uint16_t u2 = 0u;
                memcpy(&u2, raw_bytes + ((i + 1u) * sizeof(uint16_t)), sizeof(u2));
                if (u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                    cp = 0x10000u + (((uint32_t)(u - 0xD800u) << 10) | (uint32_t)(u2 - 0xDC00u));
                    i += 2u;
                } else {
                    cp = 0xFFFDu;
                    i += 1u;
                }
            } else {
                cp = 0xFFFDu;
                i += 1u;
            }
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            cp = 0xFFFDu;
            i += 1u;
        } else {
            cp = (uint32_t)u;
            i += 1u;
        }
        w = ffi_emit_utf8_cp(out_buf, w, cp);
    }

    /* heap_buf 仅做纯临时转换缓冲；为防极端 OOM 下 panic 泄漏，先置空并尽快释放。 */
    YkString* res = yk_string_new(space, (const char*)out_buf, (uint32_t)total_utf8);
    if (heap_buf != NULL) {
        free(heap_buf);
    }
    return res;
}

static void std_native_ffi_check_external(YkSpace* space, void* args, void* ret) {
    (void)args;
    (void)ret;
    ffi_require_external(space);
}

static void std_native_ffi_cstr_addr(YkSpace* space, void* args, void* ret) {
    typedef struct {
        const YkString* str;
    } FfiCStrAddrArgs;
    ffi_require_external(space);
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.ffi.cstr_addr");
    }
    FfiCStrAddrArgs a;
    memcpy(&a, args, sizeof(a));
    if (a.str == NULL) {
        yk_panic(space, "null string in std.ffi");
    }
    int64_t addr = (int64_t)(intptr_t)(const void*)yk_string_data(a.str);
    if (ret != NULL) {
        memcpy(ret, &addr, sizeof(addr));
    }
}

static void std_native_ffi_utf16_len(YkSpace* space, void* args, void* ret) {
    typedef struct {
        const YkString* str;
    } FfiUtf16LenArgs;
    ffi_require_external(space);
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.ffi.utf16_len");
    }
    FfiUtf16LenArgs a;
    memcpy(&a, args, sizeof(a));
    if (a.str == NULL) {
        yk_panic(space, "null string in std.ffi");
    }
    uint32_t len = yk_string_len(a.str);
    uint32_t units = ffi_utf16_count_from_utf8((const uint8_t*)yk_string_data(a.str), len);
    if (units > (uint32_t)INT32_MAX - 1u) {
        yk_panic(space, "wide string length exceeds Int range");
    }
    int32_t out = (int32_t)units;
    if (ret != NULL) {
        memcpy(ret, &out, sizeof(out));
    }
}

static void std_native_ffi_write_utf16(YkSpace* space, void* args, void* ret) {
    (void)ret;
    typedef struct {
        const YkString* str;
        YkRawArray* dst;
    } FfiWriteUtf16Args;
    ffi_require_external(space);
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.ffi.write_utf16");
    }
    FfiWriteUtf16Args a;
    memcpy(&a, args, sizeof(a));
    if (a.str == NULL || a.dst == NULL) {
        yk_panic(space, "null argument in yk.ffi.write_utf16");
    }
    const YkTypeDesc* td = ykrt_obj_type_desc(&a.dst->header);
    if (td == NULL || td->kind != YK_TYPE_RAW_ARRAY || td->elem_stride != (uint32_t)sizeof(uint16_t)) {
        yk_panic(space, "invalid UTF-16 destination array in std.ffi");
    }
    uint32_t len = yk_string_len(a.str);
    const uint8_t* src = (const uint8_t*)yk_string_data(a.str);
    uint32_t units = ffi_utf16_count_from_utf8(src, len);
    if (a.dst->length <= units) {
        yk_panic(space, "UTF-16 destination buffer too small");
    }
    uint16_t* dst_ptr = (uint16_t*)((uint8_t*)a.dst + a.dst->data_offset);
    ffi_write_utf16_from_utf8(src, len, dst_ptr);
}

static void std_native_ffi_raw_array_addr(YkSpace* space, void* args, void* ret) {
    typedef struct {
        YkRawArray* raw;
        int32_t elem_offset;
    } FfiRawArrayAddrArgs;
    ffi_require_external(space);
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.ffi.raw_array_addr");
    }
    FfiRawArrayAddrArgs a;
    memcpy(&a, args, sizeof(a));
    if (a.raw == NULL) {
        yk_panic(space, "null array in std.ffi");
    }
    const YkTypeDesc* td = ykrt_obj_type_desc(&a.raw->header);
    if (td == NULL || td->kind != YK_TYPE_RAW_ARRAY) {
        yk_panic(space, "expected RawArray in std.ffi");
    }
    if (a.elem_offset < 0 || (uint32_t)a.elem_offset > a.raw->length) {
        yk_panic(space, "array pin offset out of bounds");
    }
    uintptr_t p = (uintptr_t)((const uint8_t*)a.raw + a.raw->data_offset + ((size_t)(uint32_t)a.elem_offset * (size_t)td->elem_stride));
    int64_t addr = (int64_t)p;
    if (ret != NULL) {
        memcpy(ret, &addr, sizeof(addr));
    }
}

static void std_native_ffi_read_cstr(YkSpace* space, void* args, void* ret) {
    typedef struct {
        int64_t ptr;
    } FfiReadCStrArgs;
    ffi_require_external(space);
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.ffi.read_cstr");
    }
    FfiReadCStrArgs a;
    memcpy(&a, args, sizeof(a));
    YkString* out = NULL;
    if (a.ptr != 0) {
        const char* p = (const char*)(intptr_t)a.ptr;
        size_t len = strlen(p);
        if (len > (size_t)(UINT32_MAX / 4u)) {
            yk_panic(space, "C string length exceeds limit");
        }
        out = yk_string_new(space, p, (uint32_t)len);
    }
    if (ret != NULL) {
        memcpy(ret, &out, sizeof(out));
    }
}

static void std_native_ffi_read_cstr_n(YkSpace* space, void* args, void* ret) {
    typedef struct {
        int64_t ptr;
        int32_t byte_count;
    } FfiReadCStrNArgs;
    ffi_require_external(space);
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.ffi.read_cstr_n");
    }
    FfiReadCStrNArgs a;
    memcpy(&a, args, sizeof(a));
    if (a.byte_count < 0) {
        yk_panic(space, "readCString byteCount must be non-negative");
    }
    YkString* out = NULL;
    if (a.byte_count == 0) {
        out = yk_string_new(space, "", 0u);
    } else {
        if (a.ptr == 0) {
            yk_panic(space, "null pointer in readCString");
        }
        out = yk_string_new(space, (const char*)(intptr_t)a.ptr, (uint32_t)a.byte_count);
    }
    if (ret != NULL) {
        memcpy(ret, &out, sizeof(out));
    }
}

static void std_native_ffi_read_wstr(YkSpace* space, void* args, void* ret) {
    typedef struct {
        int64_t ptr;
    } FfiReadWStrArgs;
    ffi_require_external(space);
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.ffi.read_wstr");
    }
    FfiReadWStrArgs a;
    memcpy(&a, args, sizeof(a));
    YkString* out = NULL;
    if (a.ptr != 0) {
        const uint8_t* raw = (const uint8_t*)(intptr_t)a.ptr;
        size_t units = 0u;
        size_t max_units = ((size_t)UINT32_MAX - 1u) / 3u;
        for (;;) {
            uint16_t u = 0u;
            memcpy(&u, raw + (units * sizeof(uint16_t)), sizeof(u));
            if (u == 0u) {
                break;
            }
            if (units >= max_units) {
                yk_panic(space, "wide string length exceeds limit");
            }
            ++units;
        }
        out = ffi_utf16_decode_to_string(space, raw, units);
    }
    if (ret != NULL) {
        memcpy(ret, &out, sizeof(out));
    }
}

static void std_native_ffi_read_wstr_n(YkSpace* space, void* args, void* ret) {
    typedef struct {
        int64_t ptr;
        int32_t unit_count;
    } FfiReadWStrNArgs;
    ffi_require_external(space);
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.ffi.read_wstr_n");
    }
    FfiReadWStrNArgs a;
    memcpy(&a, args, sizeof(a));
    if (a.unit_count < 0) {
        yk_panic(space, "readWideString unitCount must be non-negative");
    }
    YkString* out = NULL;
    if (a.unit_count == 0) {
        out = yk_string_new(space, "", 0u);
    } else {
        if (a.ptr == 0) {
            yk_panic(space, "null pointer in readWideString");
        }
        out = ffi_utf16_decode_to_string(space, (const uint8_t*)(intptr_t)a.ptr, (size_t)(uint32_t)a.unit_count);
    }
    if (ret != NULL) {
        memcpy(ret, &out, sizeof(out));
    }
}

static void std_native_ffi_read_bytes(YkSpace* space, void* args, void* ret) {
    (void)ret;
    typedef struct {
        int64_t src;
        YkRawArray* dst;
        int32_t dst_offset;
        int32_t byte_count;
    } FfiReadBytesArgs;
    ffi_require_external(space);
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.ffi.read_bytes");
    }
    FfiReadBytesArgs a;
    memcpy(&a, args, sizeof(a));
    if (a.dst == NULL) {
        yk_panic(space, "null destination buffer in readBytes");
    }
    const YkTypeDesc* td = ykrt_obj_type_desc(&a.dst->header);
    if (td == NULL || td->kind != YK_TYPE_RAW_ARRAY || td->elem_stride != 1u) {
        yk_panic(space, "invalid byte buffer in readBytes");
    }
    if (a.byte_count < 0) {
        yk_panic(space, "readBytes byteCount must be non-negative");
    }
    if (a.dst_offset < 0 || (uint32_t)a.dst_offset > a.dst->length || (uint32_t)a.byte_count > a.dst->length - (uint32_t)a.dst_offset) {
        yk_panic(space, "readBytes destination range out of bounds");
    }
    if (a.byte_count == 0) {
        return;
    }
    if (a.src == 0) {
        yk_panic(space, "null pointer in readBytes");
    }
    uint8_t* dst_ptr = (uint8_t*)a.dst + a.dst->data_offset + (size_t)(uint32_t)a.dst_offset;
    memmove(dst_ptr, (const void*)(intptr_t)a.src, (size_t)(uint32_t)a.byte_count);
}

static void std_native_ffi_write_bytes(YkSpace* space, void* args, void* ret) {
    (void)ret;
    typedef struct {
        int64_t dst;
        YkRawArray* src;
        int32_t src_offset;
        int32_t byte_count;
    } FfiWriteBytesArgs;
    ffi_require_external(space);
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.ffi.write_bytes");
    }
    FfiWriteBytesArgs a;
    memcpy(&a, args, sizeof(a));
    if (a.src == NULL) {
        yk_panic(space, "null source buffer in writeBytes");
    }
    const YkTypeDesc* td = ykrt_obj_type_desc(&a.src->header);
    if (td == NULL || td->kind != YK_TYPE_RAW_ARRAY || td->elem_stride != 1u) {
        yk_panic(space, "invalid byte buffer in writeBytes");
    }
    if (a.byte_count < 0) {
        yk_panic(space, "writeBytes byteCount must be non-negative");
    }
    if (a.src_offset < 0 || (uint32_t)a.src_offset > a.src->length || (uint32_t)a.byte_count > a.src->length - (uint32_t)a.src_offset) {
        yk_panic(space, "writeBytes source range out of bounds");
    }
    if (a.byte_count == 0) {
        return;
    }
    if (a.dst == 0) {
        yk_panic(space, "null pointer in writeBytes");
    }
    const uint8_t* src_ptr = (const uint8_t*)a.src + a.src->data_offset + (size_t)(uint32_t)a.src_offset;
    memmove((void*)(intptr_t)a.dst, src_ptr, (size_t)(uint32_t)a.byte_count);
}

static YkCallbackHandle* ffi_require_callback_handle(YkSpace* space, void* obj) {
    if (obj == NULL) {
        yk_panic(space, "null NativeCallback handle");
    }
    const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
    if (td == NULL || td->kind != YK_TYPE_CALLBACK_HANDLE) {
        yk_panic(space, "invalid NativeCallback handle object");
    }
    return (YkCallbackHandle*)obj;
}

static void std_native_ffi_cb_address(YkSpace* space, void* args, void* ret) {
    typedef struct {
        void* handle;
    } FfiCbHandleArgs;
    ffi_require_external(space);
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.ffi.cb_address");
    }
    FfiCbHandleArgs a;
    memcpy(&a, args, sizeof(a));
    YkCallbackHandle* h = ffi_require_callback_handle(space, a.handle);
    int64_t addr = ykrt_callback_address(space, h);
    if (ret != NULL) {
        memcpy(ret, &addr, sizeof(addr));
    }
}

static void std_native_ffi_cb_is_closed(YkSpace* space, void* args, void* ret) {
    typedef struct {
        void* handle;
    } FfiCbHandleArgs;
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.ffi.cb_is_closed");
    }
    FfiCbHandleArgs a;
    memcpy(&a, args, sizeof(a));
    YkCallbackHandle* h = ffi_require_callback_handle(space, a.handle);
    uint8_t out = ykrt_callback_is_closed(h);
    if (ret != NULL) {
        memcpy(ret, &out, sizeof(out));
    }
}

static void std_native_ffi_cb_close(YkSpace* space, void* args, void* ret) {
    (void)ret;
    typedef struct {
        void* handle;
    } FfiCbHandleArgs;
    if (args == NULL) {
        yk_panic(space, "missing arguments for yk.ffi.cb_close");
    }
    FfiCbHandleArgs a;
    memcpy(&a, args, sizeof(a));
    YkCallbackHandle* h = ffi_require_callback_handle(space, a.handle);
    ykrt_callback_close(space, h);
}

/* 判断给定函数是否为 std 自带叶子级 C11 运行时原语（无宿主帧或回调，允许 panic 正常展开） */
static int is_std_internal_native(YkNativeFn fn) {
    static const YkNativeFn k_std_natives[] = {
        std_native_print,           std_native_println,        std_native_str_byte_at,     std_native_raw_decode_utf8,    std_native_raw_copy_str_bytes, std_native_str_cmp,         std_native_ffi_check_external,
        std_native_ffi_cstr_addr,   std_native_ffi_utf16_len,  std_native_ffi_write_utf16, std_native_ffi_raw_array_addr, std_native_ffi_read_cstr,      std_native_ffi_read_cstr_n, std_native_ffi_read_wstr,
        std_native_ffi_read_wstr_n, std_native_ffi_read_bytes, std_native_ffi_write_bytes, std_native_ffi_cb_address,     std_native_ffi_cb_is_closed,   std_native_ffi_cb_close,
    };
    for (size_t i = 0u; i < (sizeof(k_std_natives) / sizeof(k_std_natives[0])); ++i) {
        if (fn == k_std_natives[i]) {
            return 1;
        }
    }
    return 0;
}

YkStatus yk_space_register_std_natives(YkSpace* space) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    YkStatus st = ykrt_space_register_internal_native(space, "yk.print", std_native_print);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.println", std_native_println);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.str_byte_at", std_native_str_byte_at);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.raw_decode_utf8", std_native_raw_decode_utf8);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.raw_copy_str_bytes", std_native_raw_copy_str_bytes);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.str_cmp", std_native_str_cmp);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.ffi.check_external", std_native_ffi_check_external);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.ffi.cstr_addr", std_native_ffi_cstr_addr);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.ffi.utf16_len", std_native_ffi_utf16_len);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.ffi.write_utf16", std_native_ffi_write_utf16);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.ffi.raw_array_addr", std_native_ffi_raw_array_addr);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.ffi.read_cstr", std_native_ffi_read_cstr);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.ffi.read_cstr_n", std_native_ffi_read_cstr_n);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.ffi.read_wstr", std_native_ffi_read_wstr);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.ffi.read_wstr_n", std_native_ffi_read_wstr_n);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.ffi.read_bytes", std_native_ffi_read_bytes);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.ffi.write_bytes", std_native_ffi_write_bytes);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.ffi.cb_address", std_native_ffi_cb_address);
    if (st != YK_OK) {
        return st;
    }
    st = ykrt_space_register_internal_native(space, "yk.ffi.cb_is_closed", std_native_ffi_cb_is_closed);
    if (st != YK_OK) {
        return st;
    }
    return ykrt_space_register_internal_native(space, "yk.ffi.cb_close", std_native_ffi_cb_close);
}

static void unwind_init_entry(YkSpace* space, YkUnwindEntry* entry) {
    memset(entry, 0, sizeof(*entry));
    entry->prev = space->exec.unwind_top;
    entry->frame_watermark = space->exec.top_frame;
    entry->active_cb_watermark = space->exec.active_callbacks;
    entry->enter_depth = space->exec.enter_depth;
    entry->native_depth_watermark = space->exec.native_depth;
    entry->singleton_init_watermark = space->exec.singleton_init_len;
    entry->ctor_watermark = space->exec.ctor_len;
    entry->cleanup_watermark = space->exec.cleanup_len;
    entry->cleanup_running_watermark = space->exec.cleanup_running;
    entry->vm_frame_watermark = get_vm_watermark(space);
}

static void unwind_restore_entry(YkSpace* space, YkUnwindEntry* entry) {
    if (entry->temp_alloc != NULL) {
        free(entry->temp_alloc);
        entry->temp_alloc = NULL;
    }
    while (space->exec.singleton_init_len > entry->singleton_init_watermark) {
        YkSingletonSlot* s = space->exec.singleton_init_stack[--space->exec.singleton_init_len];
        s->instance = NULL;
        s->state = YK_SINGLETON_FAILED;
    }
    /* D12：回卷越过的未完成构造调用，其对象永久标记为构造失败 */
    ykrt_ctor_unwind_to(space, entry->ctor_watermark);
    /* panic 不执行作用域清理，只丢弃越过的登记 */
    if (space->exec.cleanup_len > entry->cleanup_watermark) {
        space->exec.cleanup_len = entry->cleanup_watermark;
    }
    space->exec.cleanup_running = entry->cleanup_running_watermark;
    space->exec.top_frame = entry->frame_watermark;
    space->exec.active_callbacks = entry->active_cb_watermark;
    restore_vm_watermark(space, entry->vm_frame_watermark);
    while (space->exec.enter_depth > entry->enter_depth) {
        ykrt_space_leave(space);
    }
    space->exec.unwind_top = entry->prev;
}

static const YkExportFuncDesc* find_aot_export_by_key(const YkModuleDesc* desc, const char* symbol_key) {
    if (desc == NULL || desc->funcs == NULL || symbol_key == NULL) {
        return NULL;
    }
    for (uint32_t i = 0u; i < desc->func_count; ++i) {
        const char* key = (desc->funcs[i].symbol_key != NULL && desc->funcs[i].symbol_key[0] != '\0') ? desc->funcs[i].symbol_key : desc->funcs[i].name;
        if (key != NULL && strcmp(key, symbol_key) == 0) {
            return &desc->funcs[i];
        }
    }
    return NULL;
}

const YkModuleDesc* ykrt_find_loaded_aot_module(const YkSpace* space, const char* module_name) {
    if (space == NULL || module_name == NULL) {
        return NULL;
    }
    const YkAotModuleInstance* inst = ykrt_aot_instance_find_active(space, module_name);
    return (inst != NULL) ? inst->desc : NULL;
}

int ykrt_find_loaded_host_export_funcs(const YkSpace* space, const char* module_name, int* out_is_aot, const YkModuleDesc** out_aot_desc, const YkHostExportFuncDesc** out_funcs, uint32_t* out_count) {
    if (space == NULL || module_name == NULL || module_name[0] == '\0') {
        return 0;
    }
    const YkModuleDesc* aot_desc = ykrt_find_loaded_aot_module(space, module_name);
    if (aot_desc != NULL) {
        if (out_is_aot != NULL) {
            *out_is_aot = 1;
        }
        if (out_aot_desc != NULL) {
            *out_aot_desc = aot_desc;
        }
        if (out_funcs != NULL) {
            *out_funcs = aot_desc->host_funcs;
        }
        if (out_count != NULL) {
            *out_count = aot_desc->host_func_count;
        }
        return 1;
    }
    if (g_vm_registered && g_vm_hooks.find_host_export_funcs != NULL && space->vm_state != NULL) {
        const YkHostExportFuncDesc* vm_funcs = NULL;
        uint32_t vm_count = 0u;
        if (g_vm_hooks.find_host_export_funcs(space->vm_state, module_name, &vm_funcs, &vm_count)) {
            if (out_is_aot != NULL) {
                *out_is_aot = 0;
            }
            if (out_aot_desc != NULL) {
                *out_aot_desc = NULL;
            }
            if (out_funcs != NULL) {
                *out_funcs = vm_funcs;
            }
            if (out_count != NULL) {
                *out_count = vm_count;
            }
            return 1;
        }
    }
    return 0;
}

static int find_loaded_type_contract(const YkSpace* space, const char* qualified_name, int* out_is_aot, const YkModuleDesc** out_aot_desc, const char** out_vm_mod_name, const YkTypeContractDesc** out_contract) {
    if (space == NULL || qualified_name == NULL || qualified_name[0] == '\0') {
        return 0;
    }
    {
        for (uint32_t i = 0u; i < space->aot_active_count; ++i) {
            const YkModuleDesc* d = space->aot_active[i]->desc;
            for (uint32_t ti = 0u; ti < d->host_type_count; ++ti) {
                if (d->host_types[ti].qualified_name != NULL && strcmp(d->host_types[ti].qualified_name, qualified_name) == 0) {
                    if (out_is_aot != NULL) {
                        *out_is_aot = 1;
                    }
                    if (out_aot_desc != NULL) {
                        *out_aot_desc = d;
                    }
                    if (out_vm_mod_name != NULL) {
                        *out_vm_mod_name = NULL;
                    }
                    if (out_contract != NULL) {
                        *out_contract = &d->host_types[ti];
                    }
                    return 1;
                }
            }
        }
    }
    if (g_vm_registered && g_vm_hooks.find_any_host_type_contract != NULL && space->vm_state != NULL) {
        const char* vm_mod = NULL;
        const YkTypeContractDesc* vm_c = NULL;
        if (g_vm_hooks.find_any_host_type_contract(space->vm_state, qualified_name, &vm_mod, &vm_c)) {
            if (out_is_aot != NULL) {
                *out_is_aot = 0;
            }
            if (out_aot_desc != NULL) {
                *out_aot_desc = NULL;
            }
            if (out_vm_mod_name != NULL) {
                *out_vm_mod_name = vm_mod;
            }
            if (out_contract != NULL) {
                *out_contract = vm_c;
            }
            return 1;
        }
    }
    return 0;
}

static YkStatus invoke_loaded_export_in_entered_space(YkSpace* space, int is_aot, const YkModuleDesc* aot_desc, const char* vm_mod_name, const char* symbol_key, void* args, void* ret) {
    if (is_aot) {
        const YkExportFuncDesc* fn = find_aot_export_by_key(aot_desc, symbol_key);
        const YkAotModuleInstance* inst = ykrt_aot_instance_find_active_by_desc(space, aot_desc);
        if (fn == NULL || inst == NULL) {
            ykrt_space_format_error(space, "exported entry '%s' not found in module '%s'", symbol_key, aot_desc != NULL && aot_desc->name != NULL ? aot_desc->name : "<module>");
            return YK_ERR_NOT_FOUND;
        }
        fn->entry(space, inst->inst_id, args, ret);
        return YK_OK;
    }
    if (g_vm_registered && g_vm_hooks.call_export_by_key != NULL && space->vm_state != NULL && vm_mod_name != NULL) {
        return g_vm_hooks.call_export_by_key(space, space->vm_state, vm_mod_name, symbol_key, args, ret);
    }
    ykrt_space_set_error(space, "target module for exported entry is not loaded");
    return YK_ERR_NOT_FOUND;
}

YkStatus ykrt_space_materialize_native_val(YkSpace* space, const char* module_name, const char* native_name, const char* type_sig, uint32_t expected_size, uint8_t is_ref, uint8_t allows_null, uint64_t expected_ref_type_id,
                                           void* out_storage) {
    (void)module_name;
    (void)expected_ref_type_id;
    if (space == NULL || native_name == NULL || type_sig == NULL || out_storage == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    const YkNativeValProvider* vp = find_val_provider(space, native_name);
    if (vp == NULL) {
        ykrt_space_format_error(space, "missing @Native val provider '%s'", native_name);
        return YK_ERR_NOT_FOUND;
    }
    if (vp->kind == YK_PROVIDE_VALUE) {
        char err_buf[384];
        err_buf[0] = '\0';
        if (is_ref != 0u) {
            void* obj = NULL;
            memcpy(&obj, vp->val_bytes, sizeof(void*));
            if (ykrt_validate_value_against_sig(space, NULL, 0u, NULL, type_sig, strlen(type_sig), &obj, 0, 1, err_buf, sizeof(err_buf), 0u) != YK_OK) {
                ykrt_space_format_error(space, "provided object for @Native val '%s' failed '%s' validation: %s", native_name, type_sig, err_buf);
                return YK_ERR_BAD_MODULE;
            }
        } else {
            if (ykrt_validate_value_against_sig(space, NULL, 0u, NULL, type_sig, strlen(type_sig), vp->val_bytes, 0, 0, err_buf, sizeof(err_buf), 0u) != YK_OK) {
                ykrt_space_format_error(space, "provided value for @Native val '%s' failed '%s' validation: %s", native_name, type_sig, err_buf);
                return YK_ERR_BAD_MODULE;
            }
        }
        if (expected_size > 0u) {
            memcpy(out_storage, vp->val_bytes, expected_size);
        }
        return YK_OK;
    }
    if (vp->kind == YK_PROVIDE_REF) {
        char err_buf[384];
        err_buf[0] = '\0';
        if (ykrt_validate_value_against_sig(space, NULL, 0u, NULL, type_sig, strlen(type_sig), &vp->ref_obj, 0, 1, err_buf, sizeof(err_buf), 0u) != YK_OK) {
            ykrt_space_format_error(space, "provided object for @Native val '%s' failed '%s' validation: %s", native_name, type_sig, err_buf);
            return YK_ERR_BAD_MODULE;
        }
        memcpy(out_storage, &vp->ref_obj, sizeof(void*));
        return YK_OK;
    }

    int is_aot = 0;
    const YkModuleDesc* aot_desc = NULL;
    const char* vm_mod_name = NULL;
    const YkTypeContractDesc* mt = NULL;
    if (!find_loaded_type_contract(space, vp->ctor_qualified_type, &is_aot, &aot_desc, &vm_mod_name, &mt) || mt == NULL) {
        ykrt_space_format_error(space, "deferred construction target '%s' is not available", vp->ctor_qualified_type);
        return YK_ERR_BAD_MODULE;
    }
    const YkTypeCtorContractDesc* mc = match_deferred_plan_ctor(mt, vp);
    if (mc == NULL || mc->has_hidden_context != 0u || mc->export_symbol_key == NULL) {
        ykrt_space_format_error(space, "deferred construction entry for '%s' is unavailable", vp->ctor_qualified_type);
        return YK_ERR_BAD_MODULE;
    }

    /* 计算参数帧总大小，并通过临时 YkFrame 固定物化出的 YkString* 以抵御 YK_GC_STRESS=1 */
    size_t packed_size = 0u;
    YkSigAbiLayout stack_layouts[16];
    YkSigAbiLayout* layouts = stack_layouts;
    void* stack_roots[16];
    void** roots = stack_roots;
    void* heap_combo = NULL;
    if (mc->param_count > 16u) {
        heap_combo = calloc(mc->param_count, sizeof(YkSigAbiLayout) + sizeof(void*));
        if (heap_combo == NULL) {
            return YK_ERR_OOM;
        }
        layouts = (YkSigAbiLayout*)heap_combo;
        roots = (void**)((uint8_t*)heap_combo + ((size_t)mc->param_count * sizeof(YkSigAbiLayout)));
    } else if (mc->param_count > 0u) {
        memset(stack_roots, 0, sizeof(void*) * (size_t)mc->param_count);
    }

    for (uint32_t ai = 0u; ai < mc->param_count; ++ai) {
        const char* p_sig = mc->param_type_sigs[ai];
        if (!ykrt_resolve_sig_abi_layout(space, NULL, 0u, NULL, p_sig, strlen(p_sig), 0u, &layouts[ai])) {
            free(heap_combo);
            return YK_ERR_BAD_MODULE;
        }
        uint32_t al = layouts[ai].align > 0u ? layouts[ai].align : 1u;
        uint32_t sz = layouts[ai].size > 0u ? layouts[ai].size : 1u;
        packed_size = align_up_abi(packed_size, (size_t)al) + (size_t)sz;
    }

    _Alignas(16) uint8_t stack_packed[512];
    uint8_t* packed = stack_packed;
    size_t total_heap = 0u;
    if (packed_size > sizeof(stack_packed) || heap_combo != NULL) {
        size_t need_packed = packed_size > sizeof(stack_packed) ? align_up_abi(packed_size, 16u) : 0u;
        size_t need_meta = (mc->param_count > 16u) ? ((size_t)mc->param_count * (sizeof(YkSigAbiLayout) + sizeof(void*))) : 0u;
        total_heap = need_packed + need_meta;
        void* unified = calloc(1u, total_heap);
        if (unified == NULL) {
            free(heap_combo);
            return YK_ERR_OOM;
        }
        if (need_packed > 0u) {
            packed = (uint8_t*)unified;
        }
        if (need_meta > 0u) {
            memcpy((uint8_t*)unified + need_packed, heap_combo, (size_t)mc->param_count * sizeof(YkSigAbiLayout));
            free(heap_combo);
            layouts = (YkSigAbiLayout*)((uint8_t*)unified + need_packed);
            roots = (void**)((uint8_t*)layouts + ((size_t)mc->param_count * sizeof(YkSigAbiLayout)));
        }
        if (space->exec.unwind_top != NULL) {
            space->exec.unwind_top->temp_alloc = unified;
        } else {
            heap_combo = unified;
        }
    }
    if (packed == stack_packed && packed_size > 0u) {
        memset(stack_packed, 0, packed_size);
    }

    static const YkFuncInfo s_stage2_fi = {"<native_val_init>", "<host>"};
    YkFrame stage2_frame = {NULL, &s_stage2_fi, 1, mc->param_count, mc->param_count > 0u ? roots : NULL, 0u, 0u, NULL};
    yk_frame_push(space, &stage2_frame);

    size_t off = 0u;
    for (uint32_t ai = 0u; ai < mc->param_count; ++ai) {
        const YkStoredHostArg* arg = &vp->ctor_args[ai];
        uint32_t al = layouts[ai].align > 0u ? layouts[ai].align : 1u;
        uint32_t sz = layouts[ai].size > 0u ? layouts[ai].size : 1u;
        off = align_up_abi(off, (size_t)al);
        if (arg->kind == YK_ARG_UTF8_STR) {
            YkString* s = yk_string_new(space, arg->utf8_str, arg->utf8_len);
            roots[ai] = (void*)s;
            memcpy(packed + off, &s, sizeof(void*));
        } else if (arg->kind == YK_ARG_REF) {
            roots[ai] = arg->ref_obj;
            memcpy(packed + off, &arg->ref_obj, sizeof(void*));
        } else if (arg->val_size > 0u) {
            memcpy(packed + off, arg->val_bytes, arg->val_size);
        }
        off += (size_t)sz;
    }

    /* 若目标槽位为值可空 Struct?，构造结果写入偏移 0 并在末尾置 has = 1 */
    YkStatus call_st;
    if (is_ref == 0u && allows_null != 0u && strcmp(vp->ctor_qualified_type, type_sig) != 0) {
        memset(out_storage, 0, expected_size);
        call_st = invoke_loaded_export_in_entered_space(space, is_aot, aot_desc, vm_mod_name, mc->export_symbol_key, mc->param_count > 0u ? packed : NULL, out_storage);
        uint32_t val_sz = mt->size > 0u ? mt->size : 1u;
        if (call_st == YK_OK && val_sz < expected_size) {
            ((uint8_t*)out_storage)[val_sz] = 1u;
        }
    } else {
        call_st = invoke_loaded_export_in_entered_space(space, is_aot, aot_desc, vm_mod_name, mc->export_symbol_key, mc->param_count > 0u ? packed : NULL, out_storage);
    }

    yk_frame_pop(space, &stage2_frame);
    if (total_heap > 0u) {
        if (space->exec.unwind_top != NULL) {
            free(space->exec.unwind_top->temp_alloc);
            space->exec.unwind_top->temp_alloc = NULL;
        } else {
            free(heap_combo);
        }
    }
    return call_st;
}

int ykrt_space_has_aot_module(const YkSpace* space, const char* module_name) {
    return (ykrt_find_loaded_aot_module(space, module_name) != NULL) ? 1 : 0;
}

static int space_has_any_module(const YkSpace* space, const char* module_name) {
    if (ykrt_find_loaded_aot_module(space, module_name) != NULL) {
        return 1;
    }
    if (g_vm_registered && g_vm_hooks.has_module != NULL && space->vm_state != NULL && g_vm_hooks.has_module(space->vm_state, module_name) != 0) {
        return 1;
    }
    return 0;
}

static void* alloc_instance_globals(const YkModuleDesc* desc, void** out_alloc) {
    *out_alloc = NULL;
    size_t g_align = (desc->globals_align > 16u) ? desc->globals_align : 16u;
    if ((g_align & (g_align - 1u)) != 0u) {
        g_align = 16u;
    }
    if (g_align <= 16u) {
        *out_alloc = calloc(1u, desc->globals_size);
        return *out_alloc;
    }
    if (desc->globals_size > (SIZE_MAX - g_align)) {
        return NULL;
    }
    *out_alloc = calloc(1u, desc->globals_size + g_align - 1u);
    return (*out_alloc != NULL) ? (void*)(((uintptr_t)*out_alloc + g_align - 1u) & ~(uintptr_t)(g_align - 1u)) : NULL;
}

/* 阶段 ①：静态依赖、导入与宿主契约校验并为新实例分配全部表，不执行模块代码 */
static YkStatus bind_instance_tables(YkSpace* space, YkAotModuleInstance* inst) {
    const YkModuleDesc* desc = inst->desc;
    const char* module_name = desc->name;
    if (space_has_any_module(space, module_name)) {
        ykrt_space_format_error(space, "module '%s' is already loaded in space", module_name);
        return YK_ERR_INVALID_ARG;
    }
    if (desc->external_count > 0u && !space->external_enabled) {
        ykrt_space_format_error(space, "module '%s' requires @External which is disabled in this space", module_name);
        return YK_ERR_DENIED;
    }
    for (uint32_t di = 0u; desc->dep_names != NULL && di < desc->dep_count; ++di) {
        const char* dep_name = desc->dep_names[di];
        if (dep_name != NULL && dep_name[0] != '\0' && !ykrt_space_has_module(space, dep_name)) {
            ykrt_space_format_error(space, "missing dependency module '%s' required by '%s'", dep_name, module_name);
            return YK_ERR_NOT_FOUND;
        }
    }
    for (uint32_t ci = 0u; desc->import_type_contracts != NULL && ci < desc->import_type_contract_count; ++ci) {
        const YkContractEntryDesc* c = &desc->import_type_contracts[ci];
        YkStatus cst = ykrt_space_verify_type_contract(space, module_name, c->module_name, c->key, c->hash, 0);
        if (cst != YK_OK) {
            return cst;
        }
    }
    for (uint32_t bi = 0u; desc->import_body_contracts != NULL && bi < desc->import_body_contract_count; ++bi) {
        const YkContractEntryDesc* c = &desc->import_body_contracts[bi];
        YkStatus bst = ykrt_space_verify_body_contract(space, module_name, c->module_name, c->key, c->hash, 0);
        if (bst != YK_OK) {
            return bst;
        }
    }
    if (desc->import_func_count > 0u) {
        if (desc->import_funcs == NULL) {
            ykrt_space_format_error(space, "invalid module descriptor: missing import table for '%s'", module_name);
            return YK_ERR_BAD_MODULE;
        }
        inst->imports = (YkAotImportSlot*)calloc(desc->import_func_count, sizeof(YkAotImportSlot));
        inst->import_vm_targets = (YkVmImportTarget*)calloc(desc->import_func_count, sizeof(YkVmImportTarget));
        if (inst->imports == NULL || inst->import_vm_targets == NULL) {
            ykrt_space_format_error(space, "out of memory allocating import table for '%s'", module_name);
            return YK_ERR_OOM;
        }
        for (uint32_t ii = 0u; ii < desc->import_func_count; ++ii) {
            const YkImportFuncDesc* imp = &desc->import_funcs[ii];
            int is_aot = 0;
            void* aot_native = NULL;
            uint32_t aot_inst_id = 0u;
            void* vm_mod = NULL;
            uint32_t vm_fidx = 0u;
            YkStatus ist = ykrt_space_resolve_import_func(space, module_name, imp->module_name, imp->symbol_key, imp->sig_hash, 0, &is_aot, NULL, &aot_native, &aot_inst_id, &vm_mod, &vm_fidx);
            if (ist != YK_OK) {
                return ist;
            }
            if (is_aot) {
                if (aot_native == NULL) {
                    ykrt_space_format_error(space, "missing native entry for exported function '%s' in module '%s'", imp->symbol_key, imp->module_name);
                    return YK_ERR_BAD_MODULE;
                }
                inst->imports[ii].fn = aot_native;
                inst->imports[ii].call_inst_id = aot_inst_id;
            } else {
                if (imp->vm_thunk == NULL) {
                    ykrt_space_format_error(space, "missing native-to-VM thunk for import '%s' in module '%s'", imp->symbol_key, module_name);
                    return YK_ERR_BAD_MODULE;
                }
                inst->imports[ii].fn = imp->vm_thunk;
                inst->imports[ii].call_inst_id = inst->inst_id;
                inst->import_vm_targets[ii].vm_module = vm_mod;
                inst->import_vm_targets[ii].vm_func_idx = vm_fidx;
            }
        }
    }
    if (desc->native_count > 0u) {
        inst->natives = (YkBoundNative*)calloc(desc->native_count, sizeof(YkBoundNative));
        if (inst->natives == NULL) {
            ykrt_space_format_error(space, "out of memory allocating native table for '%s'", module_name);
            return YK_ERR_OOM;
        }
    }
    YkStatus hst = ykrt_space_validate_and_bind_host_contracts(space, module_name, desc->host_type_count, desc->host_types, desc->native_count, desc->natives, inst->natives);
    if (hst != YK_OK) {
        return hst;
    }
    for (uint32_t gi = 0u; gi < desc->global_slot_count; ++gi) {
        const YkGlobalSlotDesc* gs = &desc->global_slots[gi];
        if (gs->is_native_val != 0u) {
            YkStatus vst = ykrt_space_validate_native_val_slot(space, module_name, gs->native_name, gs->type_sig, gs->size, gs->is_ref, gs->allows_null, gs->ref_type_id, desc->host_type_count, desc->host_types);
            if (vst != YK_OK) {
                return vst;
            }
        }
    }
    if (desc->external_count > 0u) {
        inst->externals = (void**)calloc(desc->external_count, sizeof(void*));
        if (inst->externals == NULL) {
            ykrt_space_format_error(space, "out of memory allocating external table for '%s'", module_name);
            return YK_ERR_OOM;
        }
        for (uint32_t ei = 0u; ei < desc->external_count; ++ei) {
            YkStatus est = ykrt_space_resolve_external(space, desc->externals[ei].dll_name, desc->externals[ei].symbol_name, &inst->externals[ei]);
            if (est != YK_OK) {
                return est;
            }
        }
    }
    if (desc->globals_size > 0u) {
        inst->globals = alloc_instance_globals(desc, &inst->globals_alloc);
        if (inst->globals == NULL) {
            ykrt_space_format_error(space, "out of memory allocating globals for '%s'", module_name);
            return YK_ERR_OOM;
        }
    }
    if (desc->singleton_count > 0u && desc->singletons != NULL) {
        inst->singletons = (YkSingletonSlot*)calloc(desc->singleton_count, sizeof(YkSingletonSlot));
        if (inst->singletons == NULL) {
            ykrt_space_format_error(space, "out of memory allocating singletons for '%s'", module_name);
            return YK_ERR_OOM;
        }
        for (uint32_t si = 0u; si < desc->singleton_count; ++si) {
            inst->singletons[si].name = desc->singletons[si].name;
            inst->singletons[si].state = YK_SINGLETON_UNINIT;
        }
    }
    if (desc->global_slot_count > 0u) {
        inst->global_states = (uint8_t*)calloc(desc->global_slot_count, sizeof(uint8_t));
        if (inst->global_states == NULL) {
            ykrt_space_format_error(space, "out of memory allocating global readiness table for '%s'", module_name);
            return YK_ERR_OOM;
        }
    }
    return YK_OK;
}

static YkStatus space_bind_loaded_image(YkSpace* space, YkLoadedImage* image, char* out_module_name, size_t out_name_cap) {
    const YkModuleDesc* desc = ykrt_image_desc(image);
    if (desc == NULL || desc->name == NULL) {
        ykrt_image_release(image);
        ykrt_space_set_error(space, "invalid loaded module image");
        return YK_ERR_BAD_MODULE;
    }
    YkAotModuleInstance* inst = NULL;
    YkStatus cst = ykrt_aot_instance_create(space, image, &inst);
    if (cst != YK_OK) {
        ykrt_image_release(image);
        return cst;
    }
    YkStatus bst = bind_instance_tables(space, inst);
    if (bst == YK_OK) {
        bst = ykrt_type_rep_stage(space, inst->module_name, desc->type_reps, desc->type_rep_count);
    }
    if (bst != YK_OK) {
        ykrt_type_rep_discard_staged(space);
        ykrt_aot_instance_destroy(space, inst);
        return bst;
    }
    /* D11：预检全部通过、进入初始化前确定本次引入的类型表示，之后的失败不撤销 */
    ykrt_type_rep_commit_staged(space);
    const char* module_name = inst->module_name;
    uint32_t inst_id = inst->inst_id;
    ykrt_aot_instance_activate(space, inst);
    if (out_module_name != NULL && out_name_cap > 0u) {
        snprintf(out_module_name, out_name_cap, "%s", module_name);
    }
    if (strcmp(module_name, "std") == 0) {
        ykrt_space_upgrade_array_descs(space);
    }

    int has_native_vals = 0;
    for (uint32_t gi = 0u; gi < desc->global_slot_count; ++gi) {
        if (desc->global_slots[gi].is_native_val != 0u) {
            has_native_vals = 1;
            break;
        }
    }

    if (has_native_vals || desc->init_fn != NULL) {
        YkUnwindEntry entry;
        unwind_init_entry(space, &entry);
        space->exec.unwind_top = &entry;
        ykrt_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            unwind_restore_entry(space, &entry);
            ykrt_aot_instance_fail(space, inst);
            return YK_ERR_PANIC;
        }

        /* 阶段 ②：按（文件路径字典序、文件内声明序）物化全部 @Native val */
        for (uint32_t gi = 0u; gi < desc->global_slot_count; ++gi) {
            const YkGlobalSlotDesc* gs = &desc->global_slots[gi];
            if (gs->is_native_val == 0u) {
                continue;
            }
            inst->global_states[gi] = (uint8_t)YK_GLOBAL_INITIALIZING;
            YkStatus mst = ykrt_space_materialize_native_val(space, module_name, gs->native_name, gs->type_sig, gs->size, gs->is_ref, gs->allows_null, gs->ref_type_id, (uint8_t*)inst->globals + gs->byte_offset);
            if (mst != YK_OK) {
                ykrt_space_leave(space);
                space->exec.unwind_top = entry.prev;
                ykrt_aot_instance_fail(space, inst);
                return mst;
            }
            inst->global_states[gi] = (uint8_t)YK_GLOBAL_READY;
        }

        /* 阶段 ③：执行普通顶层变量初始化器 */
        if (desc->init_fn != NULL) {
            desc->init_fn(space, inst_id, inst->globals);
        }

        ykrt_space_leave(space);
        space->exec.unwind_top = entry.prev;
    }
    ykrt_space_upgrade_array_descs(space);
    return YK_OK;
}

static int is_ykb_magic(const uint8_t* data, size_t size) {
    return size >= 4u && data[0] == 0x0Du && data[1] == 0x00u && data[2] == 0x07u && data[3] == 0x21u;
}

static int is_pe_magic(const uint8_t* data, size_t size) {
    return size >= 2u && data[0] == 'M' && data[1] == 'Z';
}

static YkStatus space_load_bytecode_internal(YkSpace* space, const uint8_t* data, size_t size, char* out_module_name, size_t out_name_cap) {
    if (!g_vm_registered || g_vm_hooks.load_bytecode == NULL) {
        ykrt_space_set_error(space, "bytecode VM is not installed");
        return YK_ERR_BAD_BYTECODE;
    }

    YkUnwindEntry entry;
    unwind_init_entry(space, &entry);
    space->exec.unwind_top = &entry;
    ykrt_space_enter(space);

    if (setjmp(entry.buf) != 0) {
        unwind_restore_entry(space, &entry);
        return YK_ERR_PANIC;
    }

    YkStatus st = g_vm_hooks.load_bytecode(space, &space->vm_state, data, size, out_module_name, out_name_cap);

    ykrt_space_leave(space);
    space->exec.unwind_top = entry.prev;
    return st;
}

static YkStatus space_load_yklib_internal(YkSpace* space, const uint8_t* data, size_t size, int prefer_aot, int allow_fallback, char* out_module_name, size_t out_name_cap) {
    const uint8_t* payload = NULL;
    size_t payload_size = 0u;
    char err_msg[384] = {0};
    YkStatus st = ykrt_yklib_select_runtime_payload(data, size, prefer_aot, allow_fallback, g_vm_registered, &payload, &payload_size, err_msg, sizeof(err_msg));
    if (st != YK_OK) {
        ykrt_space_set_error(space, err_msg[0] != '\0' ? err_msg : "invalid .yklib archive");
        return st;
    }
    if (is_ykb_magic(payload, payload_size)) {
        return space_load_bytecode_internal(space, payload, payload_size, out_module_name, out_name_cap);
    }
    if (is_pe_magic(payload, payload_size)) {
        YkLoadedImage* image = NULL;
        YkStatus ist = ykrt_image_acquire_from_memory(space, payload, payload_size, &image);
        if (ist != YK_OK) {
            return ist;
        }
        return space_bind_loaded_image(space, image, out_module_name, out_name_cap);
    }
    ykrt_space_set_error(space, "unrecognized embedded payload format in .yklib archive");
    return YK_ERR_BAD_MODULE;
}

YkStatus yk_space_load_yklib(YkSpace* space, const uint8_t* yklib_data, size_t yklib_size, int prefer_aot, char* out_module_name, size_t out_name_cap) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (yklib_data == NULL || yklib_size == 0u) {
        ykrt_space_set_error(space, "invalid arguments for yk_space_load_yklib");
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_space_has_active_frames(space)) {
        ykrt_space_set_error(space, "cannot load module while space has active call frames");
        return YK_ERR_INVALID_ARG;
    }
    return space_load_yklib_internal(space, yklib_data, yklib_size, prefer_aot != 0 ? 1 : 0, 0, out_module_name, out_name_cap);
}

YkStatus yk_space_load_module(YkSpace* space, const uint8_t* data, size_t size, char* out_module_name, size_t out_name_cap) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (data == NULL || size == 0u) {
        ykrt_space_set_error(space, "invalid arguments for yk_space_load_module");
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_space_has_active_frames(space)) {
        ykrt_space_set_error(space, "cannot load module while space has active call frames");
        return YK_ERR_INVALID_ARG;
    }

    if (ykrt_is_yklib_magic(data, size)) {
        return space_load_yklib_internal(space, data, size, 1, 1, out_module_name, out_name_cap);
    }
    if (is_ykb_magic(data, size)) {
        return space_load_bytecode_internal(space, data, size, out_module_name, out_name_cap);
    }
    if (is_pe_magic(data, size)) {
        YkLoadedImage* image = NULL;
        YkStatus st = ykrt_image_acquire_from_memory(space, data, size, &image);
        if (st != YK_OK) {
            return st;
        }
        return space_bind_loaded_image(space, image, out_module_name, out_name_cap);
    }

    ykrt_space_set_error(space, "unrecognized module format");
    return YK_ERR_BAD_MODULE;
}

static YkStatus read_whole_win32_file(YkSpace* space, HANDLE hfile, const char* path_utf8, YkStatus bad_size_err, uint8_t** out_buf, size_t* out_size) {
    LARGE_INTEGER fsz_li;
    if (!GetFileSizeEx(hfile, &fsz_li) || fsz_li.QuadPart <= 0 || fsz_li.QuadPart > (LONGLONG)(256u * 1024u * 1024u)) {
        ykrt_space_set_error(space, "invalid module file size");
        return bad_size_err;
    }
    size_t fsz = (size_t)fsz_li.QuadPart;
    uint8_t* buf = (uint8_t*)malloc(fsz);
    if (buf == NULL) {
        ykrt_space_set_error(space, "out of memory reading module file");
        return YK_ERR_OOM;
    }
    LARGE_INTEGER zero_pos;
    zero_pos.QuadPart = 0;
    DWORD total_read = 0u;
    int ok = SetFilePointerEx(hfile, zero_pos, NULL, FILE_BEGIN) != 0 && ReadFile(hfile, buf, (DWORD)fsz, &total_read, NULL) != 0 && (size_t)total_read == fsz;
    if (!ok) {
        free(buf);
        ykrt_space_format_error(space, "failed reading module file '%s'", path_utf8);
        return bad_size_err;
    }
    *out_buf = buf;
    *out_size = fsz;
    return YK_OK;
}

YkStatus yk_space_load_yklib_file(YkSpace* space, const char* path_utf8, int prefer_aot, char* out_module_name, size_t out_name_cap) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (path_utf8 == NULL || path_utf8[0] == '\0') {
        ykrt_space_set_error(space, "invalid arguments for yk_space_load_yklib_file");
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_space_has_active_frames(space)) {
        ykrt_space_set_error(space, "cannot load module while space has active call frames");
        return YK_ERR_INVALID_ARG;
    }
    wchar_t* wide_path = utf8_to_wide_alloc(path_utf8);
    if (wide_path == NULL) {
        ykrt_space_set_error(space, "invalid UTF-8 module file path");
        return YK_ERR_INVALID_ARG;
    }
    wchar_t* full_path = to_full_path_alloc(wide_path);
    free(wide_path);
    if (full_path == NULL) {
        ykrt_space_set_error(space, "failed resolving module file path");
        return YK_ERR_INVALID_ARG;
    }
    HANDLE hfile = CreateFileW(full_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(full_path);
    if (hfile == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            ykrt_space_format_error(space, "module file '%s' not found", path_utf8);
            return YK_ERR_NOT_FOUND;
        }
        ykrt_space_format_error(space, "cannot open module file '%s'", path_utf8);
        return YK_ERR_BAD_MODULE;
    }
    uint8_t* buf = NULL;
    size_t fsz = 0u;
    YkStatus rst = read_whole_win32_file(space, hfile, path_utf8, YK_ERR_BAD_MODULE, &buf, &fsz);
    CloseHandle(hfile);
    if (rst != YK_OK) {
        return rst;
    }
    YkStatus lst = space_load_yklib_internal(space, buf, fsz, prefer_aot != 0 ? 1 : 0, 0, out_module_name, out_name_cap);
    free(buf);
    return lst;
}

YkStatus yk_space_load_module_file(YkSpace* space, const char* path_utf8, char* out_module_name, size_t out_name_cap) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (path_utf8 == NULL || path_utf8[0] == '\0') {
        ykrt_space_set_error(space, "invalid arguments for yk_space_load_module_file");
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_space_has_active_frames(space)) {
        ykrt_space_set_error(space, "cannot load module while space has active call frames");
        return YK_ERR_INVALID_ARG;
    }

    wchar_t* wide_path = utf8_to_wide_alloc(path_utf8);
    if (wide_path == NULL) {
        ykrt_space_set_error(space, "invalid UTF-8 module file path");
        return YK_ERR_INVALID_ARG;
    }
    wchar_t* full_path = to_full_path_alloc(wide_path);
    free(wide_path);
    if (full_path == NULL) {
        ykrt_space_set_error(space, "failed resolving module file path");
        return YK_ERR_INVALID_ARG;
    }

    HANDLE hfile = CreateFileW(full_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hfile == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        free(full_path);
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            ykrt_space_format_error(space, "module file '%s' not found", path_utf8);
            return YK_ERR_NOT_FOUND;
        }
        ykrt_space_format_error(space, "cannot open module file '%s'", path_utf8);
        return YK_ERR_BAD_MODULE;
    }

    uint8_t header[8] = {0};
    DWORD nread = 0u;
    if (!ReadFile(hfile, header, (DWORD)sizeof(header), &nread, NULL)) {
        CloseHandle(hfile);
        free(full_path);
        ykrt_space_format_error(space, "failed reading module file '%s'", path_utf8);
        return YK_ERR_BAD_MODULE;
    }

    if (ykrt_is_yklib_magic(header, (size_t)nread)) {
        uint8_t* buf = NULL;
        size_t fsz = 0u;
        YkStatus rst = read_whole_win32_file(space, hfile, path_utf8, YK_ERR_BAD_MODULE, &buf, &fsz);
        CloseHandle(hfile);
        free(full_path);
        if (rst != YK_OK) {
            return rst;
        }
        YkStatus st = space_load_yklib_internal(space, buf, fsz, 1, 1, out_module_name, out_name_cap);
        free(buf);
        return st;
    }

    if (is_ykb_magic(header, (size_t)nread)) {
        uint8_t* buf = NULL;
        size_t fsz = 0u;
        YkStatus rst = read_whole_win32_file(space, hfile, path_utf8, YK_ERR_BAD_BYTECODE, &buf, &fsz);
        CloseHandle(hfile);
        free(full_path);
        if (rst != YK_OK) {
            return rst;
        }
        YkStatus st = space_load_bytecode_internal(space, buf, fsz, out_module_name, out_name_cap);
        free(buf);
        return st;
    }

    CloseHandle(hfile);
    if (is_pe_magic(header, (size_t)nread)) {
        YkLoadedImage* image = NULL;
        YkStatus st = ykrt_image_acquire_from_file(space, full_path, &image);
        free(full_path);
        if (st != YK_OK) {
            return st;
        }
        return space_bind_loaded_image(space, image, out_module_name, out_name_cap);
    }

    free(full_path);
    ykrt_space_format_error(space, "unrecognized module file format: '%s'", path_utf8);
    return YK_ERR_BAD_MODULE;
}

YkStatus yk_space_call_main(YkSpace* space, const char* module_name, int32_t* out_exit_code) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (module_name == NULL) {
        ykrt_space_set_error(space, "invalid arguments for yk_space_call_main");
        return YK_ERR_INVALID_ARG;
    }
    int32_t exit_code = 0;
    if (out_exit_code != NULL) {
        *out_exit_code = 0;
    }

    const YkAotModuleInstance* main_inst = ykrt_aot_instance_find_active(space, module_name);
    if (main_inst != NULL) {
        const YkModuleDesc* aot_desc = main_inst->desc;
        uint32_t main_inst_id = main_inst->inst_id;
        if (aot_desc->main_entry == NULL) {
            ykrt_space_format_error(space, "no entry point 'main'");
            return YK_ERR_NOT_FOUND;
        }

        YkUnwindEntry entry;
        unwind_init_entry(space, &entry);
        space->exec.unwind_top = &entry;
        ykrt_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            unwind_restore_entry(space, &entry);
            return YK_ERR_PANIC;
        }

        if (aot_desc->main_ret_kind == YK_VAL_INT) {
            aot_desc->main_entry(space, main_inst_id, NULL, &exit_code);
        } else {
            aot_desc->main_entry(space, main_inst_id, NULL, NULL);
        }

        ykrt_space_leave(space);
        space->exec.unwind_top = entry.prev;

        if (out_exit_code != NULL) {
            *out_exit_code = exit_code;
        }
        return YK_OK;
    }

    if (g_vm_registered && g_vm_hooks.call_main != NULL && space->vm_state != NULL) {
        YkUnwindEntry entry;
        unwind_init_entry(space, &entry);
        space->exec.unwind_top = &entry;
        ykrt_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            unwind_restore_entry(space, &entry);
            return YK_ERR_PANIC;
        }

        YkStatus st = g_vm_hooks.call_main(space, space->vm_state, module_name, &exit_code);

        ykrt_space_leave(space);
        space->exec.unwind_top = entry.prev;

        if (st == YK_OK && out_exit_code != NULL) {
            *out_exit_code = exit_code;
        }
        return st;
    }

    ykrt_space_format_error(space, "module '%s' is not loaded", module_name);
    return YK_ERR_NOT_FOUND;
}

void ykrt_vm_closure_trampoline(YkSpace* space, void* env, void* vm_ctx, const void* args, void* ret) {
    if (space == NULL || vm_ctx == NULL || !g_vm_registered || g_vm_hooks.invoke_trampoline == NULL || space->vm_state == NULL) {
        yk_panic(space, "missing VM closure trampoline target");
    }
    g_vm_hooks.invoke_trampoline(space, space->vm_state, vm_ctx, env, args, ret);
}

void yk_closure_invoke(YkSpace* space, YkClosure* closure, const void* args, void* ret) {
    if (closure == NULL || closure->entry == NULL) {
        yk_panic(space, "null closure invocation");
    }
    ykrt_closure_check_eligible(space, closure);
    closure->entry(space, closure->env, closure->vm_ctx, args, ret);
}

YkStatus ykrt_run_protected_aot_fn(YkSpace* space, YkAotFuncFn fn, uint32_t inst_id, void* args, void* ret) {
    YkUnwindEntry entry;
    unwind_init_entry(space, &entry);
    space->exec.unwind_top = &entry;
    ykrt_space_enter(space);

    if (setjmp(entry.buf) != 0) {
        unwind_restore_entry(space, &entry);
        return YK_ERR_PANIC;
    }

    fn(space, inst_id, args, ret);

    ykrt_space_leave(space);
    space->exec.unwind_top = entry.prev;
    return YK_OK;
}

YkStatus ykrt_run_protected_vm_test_entry(YkSpace* space, const char* module_name, const char* entry_symbol) {
    if (!g_vm_registered || g_vm_hooks.call_test_entry == NULL || space->vm_state == NULL) {
        ykrt_space_format_error(space, "module '%s' is not loaded", module_name);
        return YK_ERR_NOT_FOUND;
    }

    YkUnwindEntry entry;
    unwind_init_entry(space, &entry);
    space->exec.unwind_top = &entry;
    ykrt_space_enter(space);

    if (setjmp(entry.buf) != 0) {
        unwind_restore_entry(space, &entry);
        return YK_ERR_PANIC;
    }

    YkStatus st = g_vm_hooks.call_test_entry(space, space->vm_state, module_name, entry_symbol);

    ykrt_space_leave(space);
    space->exec.unwind_top = entry.prev;
    return st;
}

YkStatus ykrt_run_protected_closure_entry(YkSpace* space, YkClosure* closure, void* args, void* ret) {
    YkUnwindEntry entry;
    unwind_init_entry(space, &entry);
    space->exec.unwind_top = &entry;
    ykrt_space_enter(space);

    if (setjmp(entry.buf) != 0) {
        unwind_restore_entry(space, &entry);
        return YK_ERR_PANIC;
    }

    ykrt_closure_check_eligible(space, closure);
    closure->entry(space, closure->env, closure->vm_ctx, args, ret);

    ykrt_space_leave(space);
    space->exec.unwind_top = entry.prev;
    return YK_OK;
}

/* 宿主成员入口的接收者与参数、字段一样经结构化签名核验：对象须属于本空间且为该类型实例，值类型接收者逐字段核对（含闭包签名） */
static YkStatus validate_host_receiver(YkSpace* space, const YkTypeContractDesc* contract, const void* instance_or_value) {
    if (instance_or_value == NULL) {
        ykrt_space_format_error(space, "receiver for '%s' cannot be null", contract->qualified_name);
        return YK_ERR_INVALID_ARG;
    }
    if (contract->kind == (uint8_t)YK_HOST_TYPE_INTERFACE) {
        ykrt_space_format_error(space, "direct host member access requires a concrete public class or struct type, got interface '%s'", contract->qualified_name);
        return YK_ERR_INVALID_ARG;
    }
    const void* slot = (contract->kind == (uint8_t)YK_HOST_TYPE_CLASS) ? (const void*)&instance_or_value : instance_or_value;
    char label[300];
    snprintf(label, sizeof(label), "receiver of '%s'", contract->qualified_name);
    if (ykrt_admit_value_sig(space, label, contract->qualified_name, strlen(contract->qualified_name), YKRT_FLOW_HOST_TO_SCRIPT) != YK_OK) {
        return YK_ERR_INVALID_ARG;
    }
    return ykrt_validate_host_arg_or_error(space, label, contract->qualified_name, strlen(contract->qualified_name), slot);
}

YkStatus ykrt_run_protected_export_call(YkSpace* space, int is_aot, const YkModuleDesc* aot_desc, const char* vm_mod_name, const char* symbol_key, void* args, void* ret, void* heap_args_to_free) {
    YkUnwindEntry entry;
    unwind_init_entry(space, &entry);
    entry.temp_alloc = heap_args_to_free;
    space->exec.unwind_top = &entry;
    ykrt_space_enter(space);

    if (setjmp(entry.buf) != 0) {
        unwind_restore_entry(space, &entry);
        return YK_ERR_PANIC;
    }

    YkStatus st = invoke_loaded_export_in_entered_space(space, is_aot, aot_desc, vm_mod_name, symbol_key, args, ret);

    ykrt_space_leave(space);
    space->exec.unwind_top = entry.prev;
    if (entry.temp_alloc != NULL) {
        free(entry.temp_alloc);
        entry.temp_alloc = NULL;
    }
    return st;
}

YkStatus yk_space_construct(YkSpace* space, const char* qualified_type_name, uint32_t param_count, const char* const* param_types, void* args, void* out_result) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (qualified_type_name == NULL || qualified_type_name[0] == '\0' || out_result == NULL) {
        ykrt_space_set_error(space, "invalid arguments for yk_space_construct");
        return YK_ERR_INVALID_ARG;
    }
    if (param_count > 0u && (param_types == NULL || args == NULL)) {
        ykrt_space_format_error(space, "missing parameter types or argument buffer for constructing '%s'", qualified_type_name);
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t pi = 0u; pi < param_count; ++pi) {
        if (param_types[pi] == NULL || param_types[pi][0] == '\0') {
            return YK_ERR_INVALID_ARG;
        }
    }

    int is_aot = 0;
    const YkModuleDesc* aot_desc = NULL;
    const char* vm_mod_name = NULL;
    const YkTypeContractDesc* contract = NULL;
    if (!find_loaded_type_contract(space, qualified_type_name, &is_aot, &aot_desc, &vm_mod_name, &contract) || contract == NULL) {
        ykrt_space_format_error(space, "type '%s' is not loaded as a public host-bindable type in space", qualified_type_name);
        return YK_ERR_NOT_FOUND;
    }
    if (contract->kind != (uint8_t)YK_HOST_TYPE_CLASS && contract->kind != (uint8_t)YK_HOST_TYPE_STRUCT) {
        ykrt_space_format_error(space, "cannot construct %s '%s' via yk_space_construct", ykrt_host_type_kind_name(contract->kind), qualified_type_name);
        return YK_ERR_INVALID_ARG;
    }

    const YkTypeCtorContractDesc* matched = NULL;
    for (uint32_t ci = 0u; ci < contract->ctor_count; ++ci) {
        const YkTypeCtorContractDesc* mc = &contract->ctors[ci];
        if (mc->param_count != param_count) {
            continue;
        }
        int eq = 1;
        for (uint32_t pi = 0u; pi < param_count; ++pi) {
            if (mc->param_type_sigs[pi] == NULL || strcmp(param_types[pi], mc->param_type_sigs[pi]) != 0) {
                eq = 0;
                break;
            }
        }
        if (eq) {
            matched = mc;
            break;
        }
    }
    if (matched == NULL) {
        ykrt_space_format_error(space, "no matching public constructor with %u parameter(s) found on '%s'", (unsigned)param_count, qualified_type_name);
        return YK_ERR_INVALID_ARG;
    }
    if (matched->has_hidden_context != 0u || matched->export_symbol_key == NULL) {
        ykrt_space_format_error(space, "cannot invoke constructor of '%s' directly from host because it requires a compiler plugin hidden context parameter", qualified_type_name);
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_admit_func_sig(space, qualified_type_name, param_count, param_types, NULL, 1) != YK_OK) {
        return YK_ERR_INVALID_ARG;
    }

    size_t src_off = 0u;
    for (uint32_t pi = 0u; pi < param_count; ++pi) {
        YkSigAbiLayout layout;
        if (!ykrt_resolve_sig_abi_layout(space, NULL, 0u, NULL, param_types[pi], strlen(param_types[pi]), 0u, &layout)) {
            ykrt_space_format_error(space, "cannot resolve ABI layout for parameter #%u ('%s') of '%s'", (unsigned)pi, param_types[pi], qualified_type_name);
            return YK_ERR_INVALID_ARG;
        }
        uint32_t al = layout.align > 0u ? layout.align : 1u;
        uint32_t sz = layout.size > 0u ? layout.size : 1u;
        src_off = align_up_abi(src_off, (size_t)al);
        YkStatus vst = ykrt_validate_host_arg_or_error(space, qualified_type_name, param_types[pi], strlen(param_types[pi]), (const uint8_t*)args + src_off);
        if (vst != YK_OK) {
            return vst;
        }
        src_off += (size_t)sz;
    }

    return ykrt_run_protected_export_call(space, is_aot, aot_desc, vm_mod_name, matched->export_symbol_key, param_count > 0u ? args : NULL, out_result, NULL);
}

YkStatus yk_space_get_prop(YkSpace* space, const char* qualified_type_name, const void* instance_or_value, const char* prop_name, const char* expected_type_sig, void* out_val) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (qualified_type_name == NULL || qualified_type_name[0] == '\0' || prop_name == NULL || prop_name[0] == '\0' || expected_type_sig == NULL || expected_type_sig[0] == '\0' || out_val == NULL) {
        ykrt_space_set_error(space, "invalid arguments for yk_space_get_prop");
        return YK_ERR_INVALID_ARG;
    }
    int is_aot = 0;
    const YkModuleDesc* aot_desc = NULL;
    const char* vm_mod_name = NULL;
    const YkTypeContractDesc* contract = NULL;
    if (!find_loaded_type_contract(space, qualified_type_name, &is_aot, &aot_desc, &vm_mod_name, &contract) || contract == NULL) {
        ykrt_space_format_error(space, "type '%s' is not loaded as a public host-bindable type in space", qualified_type_name);
        return YK_ERR_NOT_FOUND;
    }
    YkStatus rst = validate_host_receiver(space, contract, instance_or_value);
    if (rst != YK_OK) {
        return rst;
    }

    const YkTypePropContractDesc* prop = NULL;
    for (uint32_t pi = 0u; pi < contract->prop_count; ++pi) {
        if (contract->props[pi].name != NULL && strcmp(contract->props[pi].name, prop_name) == 0) {
            prop = &contract->props[pi];
            break;
        }
    }
    if (prop == NULL) {
        ykrt_space_format_error(space, "public property '%s.%s' not found", qualified_type_name, prop_name);
        return YK_ERR_NOT_FOUND;
    }
    if (strcmp(prop->type_sig, expected_type_sig) != 0) {
        ykrt_space_format_error(space, "property '%s.%s' type mismatch: expected '%s', declared '%s'", qualified_type_name, prop_name, expected_type_sig, prop->type_sig);
        return YK_ERR_INVALID_ARG;
    }
    if (prop->getter_has_hidden_context != 0u || prop->getter_symbol_key == NULL) {
        ykrt_space_format_error(space, "cannot read property '%s.%s' directly from host because its getter requires a compiler plugin hidden context parameter", qualified_type_name, prop_name);
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_admit_value_sig(space, prop_name, prop->type_sig, strlen(prop->type_sig), YKRT_FLOW_SCRIPT_TO_HOST) != YK_OK) {
        return YK_ERR_INVALID_ARG;
    }

    if (contract->kind == (uint8_t)YK_HOST_TYPE_CLASS) {
        void* recv_ptr = (void*)instance_or_value;
        return ykrt_run_protected_export_call(space, is_aot, aot_desc, vm_mod_name, prop->getter_symbol_key, &recv_ptr, out_val, NULL);
    }

    uint32_t rsz = contract->size > 0u ? contract->size : 1u;
    _Alignas(16) uint8_t stack_buf[256];
    uint8_t* recv_buf = stack_buf;
    void* heap_buf = NULL;
    if (rsz > sizeof(stack_buf)) {
        heap_buf = malloc(rsz);
        if (heap_buf == NULL) {
            return YK_ERR_OOM;
        }
        recv_buf = (uint8_t*)heap_buf;
    }
    memcpy(recv_buf, instance_or_value, rsz);
    return ykrt_run_protected_export_call(space, is_aot, aot_desc, vm_mod_name, prop->getter_symbol_key, recv_buf, out_val, heap_buf);
}

YkStatus yk_space_set_prop(YkSpace* space, const char* qualified_type_name, void* instance_or_value, const char* prop_name, const char* expected_type_sig, const void* in_val) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (qualified_type_name == NULL || qualified_type_name[0] == '\0' || prop_name == NULL || prop_name[0] == '\0' || expected_type_sig == NULL || expected_type_sig[0] == '\0' || in_val == NULL) {
        ykrt_space_set_error(space, "invalid arguments for yk_space_set_prop");
        return YK_ERR_INVALID_ARG;
    }
    int is_aot = 0;
    const YkModuleDesc* aot_desc = NULL;
    const char* vm_mod_name = NULL;
    const YkTypeContractDesc* contract = NULL;
    if (!find_loaded_type_contract(space, qualified_type_name, &is_aot, &aot_desc, &vm_mod_name, &contract) || contract == NULL) {
        ykrt_space_format_error(space, "type '%s' is not loaded as a public host-bindable type in space", qualified_type_name);
        return YK_ERR_NOT_FOUND;
    }
    YkStatus rst = validate_host_receiver(space, contract, instance_or_value);
    if (rst != YK_OK) {
        return rst;
    }

    const YkTypePropContractDesc* prop = NULL;
    for (uint32_t pi = 0u; pi < contract->prop_count; ++pi) {
        if (contract->props[pi].name != NULL && strcmp(contract->props[pi].name, prop_name) == 0) {
            prop = &contract->props[pi];
            break;
        }
    }
    if (prop == NULL) {
        ykrt_space_format_error(space, "public property '%s.%s' not found", qualified_type_name, prop_name);
        return YK_ERR_NOT_FOUND;
    }
    if (strcmp(prop->type_sig, expected_type_sig) != 0) {
        ykrt_space_format_error(space, "property '%s.%s' type mismatch: expected '%s', declared '%s'", qualified_type_name, prop_name, expected_type_sig, prop->type_sig);
        return YK_ERR_INVALID_ARG;
    }
    if (prop->has_public_setter == 0u) {
        ykrt_space_format_error(space, "property '%s.%s' is read-only ('val' or non-public setter) and cannot be modified from host", qualified_type_name, prop_name);
        return YK_ERR_DENIED;
    }
    if (prop->setter_has_hidden_context != 0u || prop->setter_symbol_key == NULL) {
        ykrt_space_format_error(space, "cannot write property '%s.%s' directly from host because its setter requires a compiler plugin hidden context parameter", qualified_type_name, prop_name);
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_admit_value_sig(space, prop_name, prop->type_sig, strlen(prop->type_sig), YKRT_FLOW_HOST_TO_SCRIPT) != YK_OK) {
        return YK_ERR_INVALID_ARG;
    }

    YkSigAbiLayout val_layout;
    if (!ykrt_resolve_sig_abi_layout(space, NULL, 0u, NULL, prop->type_sig, strlen(prop->type_sig), 0u, &val_layout)) {
        ykrt_space_format_error(space, "cannot resolve ABI layout for property '%s.%s' ('%s')", qualified_type_name, prop_name, prop->type_sig);
        return YK_ERR_INVALID_ARG;
    }
    YkStatus vst = ykrt_validate_host_arg_or_error(space, qualified_type_name, prop->type_sig, strlen(prop->type_sig), in_val);
    if (vst != YK_OK) {
        return vst;
    }

    /* class setter 与 struct mutating setter 的首参在导出帧中均为 void* 指针（对象指针或 struct 存储地址） */
    uint32_t val_al = val_layout.align > 0u ? val_layout.align : 1u;
    uint32_t val_sz = val_layout.size > 0u ? val_layout.size : 1u;
    size_t val_off = align_up_abi(sizeof(void*), (size_t)val_al);
    size_t total_sz = val_off + (size_t)val_sz;

    _Alignas(16) uint8_t stack_buf[256];
    uint8_t* packed = stack_buf;
    void* heap_buf = NULL;
    if (total_sz > sizeof(stack_buf)) {
        heap_buf = calloc(1u, total_sz);
        if (heap_buf == NULL) {
            return YK_ERR_OOM;
        }
        packed = (uint8_t*)heap_buf;
    } else {
        memset(stack_buf, 0, total_sz);
    }
    memcpy(packed, &instance_or_value, sizeof(void*));
    if (val_layout.size > 0u) {
        memcpy(packed + val_off, in_val, val_layout.size);
    }
    return ykrt_run_protected_export_call(space, is_aot, aot_desc, vm_mod_name, prop->setter_symbol_key, packed, NULL, heap_buf);
}

YkStatus yk_space_call_method(YkSpace* space, const char* qualified_type_name, void* instance_or_value, const char* method_name, uint32_t param_count, const char* const* param_types, const char* expected_ret_type, void* args,
                              void* out_ret) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (qualified_type_name == NULL || qualified_type_name[0] == '\0' || method_name == NULL || method_name[0] == '\0' || expected_ret_type == NULL || expected_ret_type[0] == '\0') {
        ykrt_space_set_error(space, "invalid arguments for yk_space_call_method");
        return YK_ERR_INVALID_ARG;
    }
    if (param_count > 0u && (param_types == NULL || args == NULL)) {
        ykrt_space_format_error(space, "missing parameter types or argument buffer for method '%s.%s'", qualified_type_name, method_name);
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t pi = 0u; pi < param_count; ++pi) {
        if (param_types[pi] == NULL || param_types[pi][0] == '\0') {
            return YK_ERR_INVALID_ARG;
        }
    }

    int is_aot = 0;
    const YkModuleDesc* aot_desc = NULL;
    const char* vm_mod_name = NULL;
    const YkTypeContractDesc* contract = NULL;
    if (!find_loaded_type_contract(space, qualified_type_name, &is_aot, &aot_desc, &vm_mod_name, &contract) || contract == NULL) {
        ykrt_space_format_error(space, "type '%s' is not loaded as a public host-bindable type in space", qualified_type_name);
        return YK_ERR_NOT_FOUND;
    }
    YkStatus rst = validate_host_receiver(space, contract, instance_or_value);
    if (rst != YK_OK) {
        return rst;
    }

    int name_exists = 0;
    const YkTypeMethodContractDesc* matched = NULL;
    for (uint32_t mi = 0u; mi < contract->method_count; ++mi) {
        const YkTypeMethodContractDesc* mm = &contract->methods[mi];
        if (mm->name == NULL || strcmp(mm->name, method_name) != 0) {
            continue;
        }
        name_exists = 1;
        if (mm->param_count != param_count) {
            continue;
        }
        int eq = 1;
        for (uint32_t pi = 0u; pi < param_count; ++pi) {
            if (mm->param_type_sigs[pi] == NULL || strcmp(param_types[pi], mm->param_type_sigs[pi]) != 0) {
                eq = 0;
                break;
            }
        }
        if (eq) {
            matched = mm;
            break;
        }
    }
    if (!name_exists) {
        ykrt_space_format_error(space, "public method '%s.%s' not found", qualified_type_name, method_name);
        return YK_ERR_NOT_FOUND;
    }
    if (matched == NULL) {
        ykrt_space_format_error(space, "method '%s.%s' overload signature mismatch", qualified_type_name, method_name);
        return YK_ERR_INVALID_ARG;
    }
    if (strcmp(matched->ret_type_sig, expected_ret_type) != 0) {
        ykrt_space_format_error(space, "method '%s.%s' return type mismatch: expected '%s', declared '%s'", qualified_type_name, method_name, expected_ret_type, matched->ret_type_sig);
        return YK_ERR_INVALID_ARG;
    }
    if (strcmp(expected_ret_type, "Unit") != 0 && strcmp(expected_ret_type, "Nothing") != 0 && out_ret == NULL) {
        ykrt_space_format_error(space, "out_ret cannot be null for non-Unit method '%s.%s' returning '%s'", qualified_type_name, method_name, expected_ret_type);
        return YK_ERR_INVALID_ARG;
    }
    if (matched->has_hidden_context != 0u || matched->export_symbol_key == NULL) {
        ykrt_space_format_error(space, "cannot invoke method '%s.%s' directly from host because it requires a compiler plugin hidden context parameter", qualified_type_name, method_name);
        return YK_ERR_INVALID_ARG;
    }

    if (ykrt_admit_func_sig(space, method_name, param_count, param_types, expected_ret_type, 1) != YK_OK) {
        return YK_ERR_INVALID_ARG;
    }
    int recv_is_ptr = (contract->kind == (uint8_t)YK_HOST_TYPE_CLASS || matched->is_mutating != 0u);
    size_t recv_sz = recv_is_ptr ? sizeof(void*) : (size_t)(contract->size > 0u ? contract->size : 1u);
    size_t dst_off = recv_sz;
    size_t src_off = 0u;

    YkSigAbiLayout stack_layouts[16];
    YkSigAbiLayout* layouts = stack_layouts;
    if (param_count > 16u) {
        layouts = (YkSigAbiLayout*)calloc(param_count, sizeof(YkSigAbiLayout));
        if (layouts == NULL) {
            return YK_ERR_OOM;
        }
    }
    for (uint32_t pi = 0u; pi < param_count; ++pi) {
        if (!ykrt_resolve_sig_abi_layout(space, NULL, 0u, NULL, param_types[pi], strlen(param_types[pi]), 0u, &layouts[pi])) {
            if (layouts != stack_layouts) {
                free(layouts);
            }
            ykrt_space_format_error(space, "cannot resolve ABI layout for parameter #%u ('%s') of '%s.%s'", (unsigned)pi, param_types[pi], qualified_type_name, method_name);
            return YK_ERR_INVALID_ARG;
        }
        uint32_t al = layouts[pi].align > 0u ? layouts[pi].align : 1u;
        uint32_t sz = layouts[pi].size > 0u ? layouts[pi].size : 1u;
        src_off = align_up_abi(src_off, (size_t)al);
        YkStatus vst = ykrt_validate_host_arg_or_error(space, method_name, param_types[pi], strlen(param_types[pi]), (const uint8_t*)args + src_off);
        if (vst != YK_OK) {
            if (layouts != stack_layouts) {
                free(layouts);
            }
            return vst;
        }
        src_off += (size_t)sz;
        dst_off = align_up_abi(dst_off, (size_t)al) + (size_t)sz;
    }

    _Alignas(16) uint8_t stack_buf[512];
    uint8_t* packed = stack_buf;
    void* heap_buf = NULL;
    if (dst_off > sizeof(stack_buf)) {
        heap_buf = calloc(1u, dst_off);
        if (heap_buf == NULL) {
            if (layouts != stack_layouts) {
                free(layouts);
            }
            return YK_ERR_OOM;
        }
        packed = (uint8_t*)heap_buf;
    } else {
        memset(stack_buf, 0, dst_off);
    }

    if (recv_is_ptr) {
        memcpy(packed, &instance_or_value, sizeof(void*));
    } else {
        memcpy(packed, instance_or_value, recv_sz);
    }
    src_off = 0u;
    size_t write_off = recv_sz;
    for (uint32_t pi = 0u; pi < param_count; ++pi) {
        uint32_t al = layouts[pi].align > 0u ? layouts[pi].align : 1u;
        uint32_t sz = layouts[pi].size > 0u ? layouts[pi].size : 1u;
        src_off = align_up_abi(src_off, (size_t)al);
        write_off = align_up_abi(write_off, (size_t)al);
        if (layouts[pi].size > 0u) {
            memcpy(packed + write_off, (const uint8_t*)args + src_off, layouts[pi].size);
        }
        src_off += (size_t)sz;
        write_off += (size_t)sz;
    }
    if (layouts != stack_layouts) {
        free(layouts);
    }
    return ykrt_run_protected_export_call(space, is_aot, aot_desc, vm_mod_name, matched->export_symbol_key, packed, out_ret, heap_buf);
}

/* 实例状态访问：实例号来自生成代码、对象头描述符或闭包，失败实例的全局区与单例一律确定性 panic */
static YkAotModuleInstance* require_live_instance(YkSpace* space, uint32_t inst_id, const char* what) {
    YkAotModuleInstance* inst = ykrt_aot_instance_at(space, inst_id);
    if (inst == NULL) {
        yk_panic(space, what);
    }
    return inst;
}

void* yk_space_module_globals(YkSpace* space, uint32_t inst_id) {
    YkAotModuleInstance* inst = require_live_instance(space, inst_id, "invalid module instance");
    if (inst->failed != 0u) {
        ykrt_aot_instance_panic_failed(space, inst, NULL);
    }
    return inst->globals;
}

static YkAotModuleInstance* require_global_slot(YkSpace* space, uint32_t inst_id, uint32_t global_idx) {
    YkAotModuleInstance* inst = require_live_instance(space, inst_id, "invalid global slot access");
    if (inst->failed != 0u) {
        ykrt_aot_instance_panic_failed(space, inst, NULL);
    }
    if (inst->global_states == NULL || global_idx >= inst->desc->global_slot_count) {
        yk_panic(space, "invalid global readiness index");
    }
    return inst;
}

void yk_space_global_begin_init(YkSpace* space, uint32_t inst_id, uint32_t global_idx) {
    require_global_slot(space, inst_id, global_idx)->global_states[global_idx] = (uint8_t)YK_GLOBAL_INITIALIZING;
}

void yk_space_global_finish_init(YkSpace* space, uint32_t inst_id, uint32_t global_idx) {
    require_global_slot(space, inst_id, global_idx)->global_states[global_idx] = (uint8_t)YK_GLOBAL_READY;
}

void yk_space_global_check_ready(YkSpace* space, uint32_t inst_id, uint32_t global_idx) {
    const YkAotModuleInstance* inst = require_global_slot(space, inst_id, global_idx);
    uint8_t state = inst->global_states[global_idx];
    if (state == (uint8_t)YK_GLOBAL_READY) {
        return;
    }
    const char* gname = (inst->desc->global_slots != NULL && inst->desc->global_slots[global_idx].name != NULL) ? inst->desc->global_slots[global_idx].name : "<global>";
    char msg[256];
    if (state == (uint8_t)YK_GLOBAL_INITIALIZING) {
        snprintf(msg, sizeof(msg), "top-level variable '%s' referenced during its own initialization", gname);
    } else {
        snprintf(msg, sizeof(msg), "top-level variable '%s' referenced before initialization", gname);
    }
    yk_panic(space, msg);
}

void ykrt_singleton_push_init(YkSpace* space, YkSingletonSlot* slot) {
    if (space == NULL || slot == NULL) {
        return;
    }
    if (space->exec.singleton_init_len >= space->exec.singleton_init_cap) {
        uint32_t new_cap = (space->exec.singleton_init_cap == 0u) ? 16u : (space->exec.singleton_init_cap * 2u);
        YkSingletonSlot** grown = (YkSingletonSlot**)realloc(space->exec.singleton_init_stack, sizeof(YkSingletonSlot*) * new_cap);
        if (grown == NULL) {
            yk_panic(space, "out of memory tracking singleton initialization");
        }
        space->exec.singleton_init_stack = grown;
        space->exec.singleton_init_cap = new_cap;
    }
    slot->state = YK_SINGLETON_INITIALIZING;
    space->exec.singleton_init_stack[space->exec.singleton_init_len++] = slot;
}

void ykrt_singleton_finish_init(YkSpace* space, YkSingletonSlot* slot, void* instance) {
    if (space == NULL || slot == NULL) {
        return;
    }
    slot->instance = instance;
    slot->state = YK_SINGLETON_READY;
    if (space->exec.singleton_init_len > 0u && space->exec.singleton_init_stack[space->exec.singleton_init_len - 1u] == slot) {
        --space->exec.singleton_init_len;
    } else {
        for (uint32_t i = space->exec.singleton_init_len; i > 0u; --i) {
            if (space->exec.singleton_init_stack[i - 1u] == slot) {
                for (uint32_t j = i - 1u; j + 1u < space->exec.singleton_init_len; ++j) {
                    space->exec.singleton_init_stack[j] = space->exec.singleton_init_stack[j + 1u];
                }
                --space->exec.singleton_init_len;
                break;
            }
        }
    }
}

_Noreturn void ykrt_singleton_panic_state(YkSpace* space, const YkSingletonSlot* slot) {
    const char* name = (slot != NULL && slot->name != NULL) ? slot->name : "<object>";
    char msg[256];
    if (slot != NULL && slot->state == YK_SINGLETON_INITIALIZING) {
        snprintf(msg, sizeof(msg), "cyclic initialization of object '%s'", name);
    } else {
        snprintf(msg, sizeof(msg), "initialization of object '%s' failed", name);
    }
    yk_panic(space, msg);
}

void* yk_space_singleton_get(YkSpace* space, uint32_t inst_id, uint32_t singleton_idx) {
    YkAotModuleInstance* inst = require_live_instance(space, inst_id, "invalid singleton dispatch");
    const YkModuleDesc* desc = inst->desc;
    if (inst->failed != 0u) {
        ykrt_aot_instance_panic_failed(space, inst, (singleton_idx < desc->singleton_count && desc->singletons != NULL) ? desc->singletons[singleton_idx].name : "<object>");
    }
    if (singleton_idx >= desc->singleton_count || inst->singletons == NULL) {
        yk_panic(space, "invalid singleton dispatch");
    }
    YkSingletonSlot* slot = &inst->singletons[singleton_idx];
    if (slot->state == YK_SINGLETON_READY) {
        return slot->instance;
    }
    if (slot->state == YK_SINGLETON_FAILED || slot->state == YK_SINGLETON_INITIALIZING) {
        ykrt_singleton_panic_state(space, slot);
    }
    const YkSingletonDesc* sdesc = &desc->singletons[singleton_idx];
    if (sdesc->init_fn == NULL) {
        yk_panic(space, "missing singleton initializer");
    }
    ykrt_singleton_push_init(space, slot);
    void* obj = NULL;
    sdesc->init_fn(space, inst_id, NULL, &obj);
    ykrt_singleton_finish_init(space, slot, obj);
    return obj;
}

void yk_call_native(YkSpace* space, YkNativeFn fn, void* args, void* ret) {
    if (space == NULL || fn == NULL) {
        yk_panic(space, "null native function");
    }
    int is_std_leaf = is_std_internal_native(fn);
    if (!is_std_leaf) {
        ++space->exec.native_depth;
    }
    fn(space, args, ret);
    if (!is_std_leaf && space->exec.native_depth > 0u) {
        --space->exec.native_depth;
    }
}

void yk_space_call_native(YkSpace* space, uint32_t inst_id, uint32_t native_idx, void* args, void* ret) {
    const YkAotModuleInstance* inst = require_live_instance(space, inst_id, "invalid native function dispatch");
    const YkModuleDesc* desc = inst->desc;
    if (inst->natives == NULL || native_idx >= desc->native_count) {
        yk_panic(space, "invalid native function dispatch");
    }
    const YkBoundNative* bn = &inst->natives[native_idx];
    ykrt_call_bound_native(space, bn, args, ret);
    if ((bn->binding != NULL || !is_std_internal_native(bn->fn)) && desc->natives != NULL) {
        const YkNativeReqDesc* req = &desc->natives[native_idx];
        if (req->ret_type_sig != NULL) {
            char err_buf[512];
            if (ykrt_check_native_return(space, desc->name, req->name, req->ret_type_sig, strlen(req->ret_type_sig), ret, err_buf, sizeof(err_buf)) != YK_OK) {
                yk_panic(space, err_buf);
            }
        }
    }
}

void* yk_space_external_get(YkSpace* space, uint32_t inst_id, uint32_t external_idx) {
    const YkAotModuleInstance* inst = require_live_instance(space, inst_id, "invalid external function dispatch");
    if (inst->externals == NULL || external_idx >= inst->desc->external_count) {
        yk_panic(space, "invalid external function dispatch");
    }
    void* fn = inst->externals[external_idx];
    if (fn == NULL) {
        yk_panic(space, "null external function pointer");
    }
    return fn;
}

const YkAotImportSlot* yk_space_import_get(YkSpace* space, uint32_t inst_id, uint32_t import_idx) {
    const YkAotModuleInstance* inst = require_live_instance(space, inst_id, "invalid cross-module import dispatch");
    if (inst->imports == NULL || import_idx >= inst->desc->import_func_count || inst->imports[import_idx].fn == NULL) {
        yk_panic(space, "invalid cross-module import dispatch");
    }
    return &inst->imports[import_idx];
}

void yk_space_call_import_vm(YkSpace* space, uint32_t inst_id, uint32_t import_idx, void* args, void* ret) {
    const YkAotModuleInstance* inst = require_live_instance(space, inst_id, "invalid cross-module VM import dispatch");
    if (inst->import_vm_targets == NULL || import_idx >= inst->desc->import_func_count) {
        yk_panic(space, "invalid cross-module VM import dispatch");
    }
    const YkVmImportTarget* tgt = &inst->import_vm_targets[import_idx];
    if (tgt->vm_module == NULL) {
        yk_panic(space, "null cross-module VM import target");
    }
    ykrt_call_vm_vmethod(space, tgt->vm_module, tgt->vm_func_idx, args, ret);
}

int ykrt_space_has_module(const YkSpace* space, const char* module_name) {
    if (space == NULL || module_name == NULL || module_name[0] == '\0') {
        return 0;
    }
    if (ykrt_space_has_aot_module(space, module_name)) {
        return 1;
    }
    if (g_vm_registered && g_vm_hooks.has_module != NULL && space->vm_state != NULL && g_vm_hooks.has_module(space->vm_state, module_name)) {
        return 1;
    }
    return 0;
}

YkStatus ykrt_space_resolve_import_func(YkSpace* space, const char* importer_name, const char* target_module, const char* symbol_key, uint64_t expected_sig_hash, int for_bytecode, int* out_is_aot, YkAotFuncFn* out_aot_frame_entry,
                                        void** out_aot_native_entry, uint32_t* out_aot_inst_id, void** out_vm_module, uint32_t* out_vm_func_idx) {
    YkStatus bad_st = for_bytecode ? YK_ERR_BAD_BYTECODE : YK_ERR_BAD_MODULE;
    if (space == NULL || target_module == NULL || symbol_key == NULL) {
        return bad_st;
    }
    const YkAotModuleInstance* target_inst = ykrt_aot_instance_find_active(space, target_module);
    if (target_inst != NULL) {
        const YkModuleDesc* aot_desc = target_inst->desc;
        for (uint32_t i = 0u; i < aot_desc->func_count; ++i) {
            const YkExportFuncDesc* f = &aot_desc->funcs[i];
            const char* key = (f->symbol_key != NULL && f->symbol_key[0] != '\0') ? f->symbol_key : f->name;
            if (key != NULL && strcmp(key, symbol_key) == 0) {
                if (expected_sig_hash != 0u && f->sig_hash != expected_sig_hash) {
                    ykrt_space_format_error(space, "contract fingerprint mismatch for function '%s' in module '%s' required by '%s'", symbol_key, target_module, importer_name != NULL ? importer_name : "<module>");
                    return bad_st;
                }
                if (out_is_aot != NULL) {
                    *out_is_aot = 1;
                }
                if (out_aot_frame_entry != NULL) {
                    *out_aot_frame_entry = f->entry;
                }
                if (out_aot_native_entry != NULL) {
                    *out_aot_native_entry = f->native_entry;
                }
                if (out_aot_inst_id != NULL) {
                    *out_aot_inst_id = target_inst->inst_id;
                }
                return YK_OK;
            }
        }
        ykrt_space_format_error(space, "exported function '%s' not found in module '%s' required by '%s'", symbol_key, target_module, importer_name != NULL ? importer_name : "<module>");
        return bad_st;
    }

    if (g_vm_registered && g_vm_hooks.find_export_func != NULL && space->vm_state != NULL && g_vm_hooks.has_module != NULL && g_vm_hooks.has_module(space->vm_state, target_module)) {
        uint64_t actual_hash = 0u;
        void* vm_mod = NULL;
        uint32_t vm_fidx = 0u;
        if (!g_vm_hooks.find_export_func(space->vm_state, target_module, symbol_key, &actual_hash, &vm_mod, &vm_fidx)) {
            ykrt_space_format_error(space, "exported function '%s' not found in module '%s' required by '%s'", symbol_key, target_module, importer_name != NULL ? importer_name : "<module>");
            return bad_st;
        }
        if (expected_sig_hash != 0u && actual_hash != expected_sig_hash) {
            ykrt_space_format_error(space, "contract fingerprint mismatch for function '%s' in module '%s' required by '%s'", symbol_key, target_module, importer_name != NULL ? importer_name : "<module>");
            return bad_st;
        }
        if (out_is_aot != NULL) {
            *out_is_aot = 0;
        }
        if (out_vm_module != NULL) {
            *out_vm_module = vm_mod;
        }
        if (out_vm_func_idx != NULL) {
            *out_vm_func_idx = vm_fidx;
        }
        return YK_OK;
    }

    ykrt_space_format_error(space, "missing dependency module '%s' required by '%s'", target_module, importer_name != NULL ? importer_name : "<module>");
    return YK_ERR_NOT_FOUND;
}

YkStatus ykrt_space_verify_type_contract(YkSpace* space, const char* importer_name, const char* target_module, const char* type_key, uint64_t expected_hash, int for_bytecode) {
    YkStatus bad_st = for_bytecode ? YK_ERR_BAD_BYTECODE : YK_ERR_BAD_MODULE;
    if (space == NULL || target_module == NULL || type_key == NULL) {
        return bad_st;
    }
    const YkModuleDesc* aot_desc = ykrt_find_loaded_aot_module(space, target_module);
    if (aot_desc != NULL) {
        for (uint32_t i = 0u; i < aot_desc->export_type_contract_count; ++i) {
            const YkContractEntryDesc* e = &aot_desc->export_type_contracts[i];
            if (e->key != NULL && strcmp(e->key, type_key) == 0) {
                if (e->hash != expected_hash) {
                    ykrt_space_format_error(space, "type layout fingerprint mismatch for '%s' in module '%s' required by '%s'", type_key, target_module, importer_name != NULL ? importer_name : "<module>");
                    return bad_st;
                }
                return YK_OK;
            }
        }
        ykrt_space_format_error(space, "exported type contract '%s' not found in module '%s' required by '%s'", type_key, target_module, importer_name != NULL ? importer_name : "<module>");
        return bad_st;
    }

    if (g_vm_registered && g_vm_hooks.find_type_contract != NULL && space->vm_state != NULL && g_vm_hooks.has_module != NULL && g_vm_hooks.has_module(space->vm_state, target_module)) {
        uint64_t actual_hash = 0u;
        if (!g_vm_hooks.find_type_contract(space->vm_state, target_module, type_key, &actual_hash)) {
            ykrt_space_format_error(space, "exported type contract '%s' not found in module '%s' required by '%s'", type_key, target_module, importer_name != NULL ? importer_name : "<module>");
            return bad_st;
        }
        if (actual_hash != expected_hash) {
            ykrt_space_format_error(space, "type layout fingerprint mismatch for '%s' in module '%s' required by '%s'", type_key, target_module, importer_name != NULL ? importer_name : "<module>");
            return bad_st;
        }
        return YK_OK;
    }

    ykrt_space_format_error(space, "missing dependency module '%s' required by '%s'", target_module, importer_name != NULL ? importer_name : "<module>");
    return YK_ERR_NOT_FOUND;
}

YkStatus ykrt_space_verify_body_contract(YkSpace* space, const char* importer_name, const char* target_module, const char* body_key, uint64_t expected_hash, int for_bytecode) {
    YkStatus bad_st = for_bytecode ? YK_ERR_BAD_BYTECODE : YK_ERR_BAD_MODULE;
    if (space == NULL || target_module == NULL || body_key == NULL) {
        return bad_st;
    }
    const YkModuleDesc* aot_desc = ykrt_find_loaded_aot_module(space, target_module);
    if (aot_desc != NULL) {
        for (uint32_t i = 0u; i < aot_desc->export_body_contract_count; ++i) {
            const YkContractEntryDesc* e = &aot_desc->export_body_contracts[i];
            if (e->key != NULL && strcmp(e->key, body_key) == 0) {
                if (e->hash != expected_hash) {
                    ykrt_space_format_error(space, "inlined/specialized body fingerprint mismatch for '%s' in module '%s' required by '%s'", body_key, target_module, importer_name != NULL ? importer_name : "<module>");
                    return bad_st;
                }
                return YK_OK;
            }
        }
        ykrt_space_format_error(space, "exported body contract '%s' not found in module '%s' required by '%s'", body_key, target_module, importer_name != NULL ? importer_name : "<module>");
        return bad_st;
    }

    if (g_vm_registered && g_vm_hooks.find_body_contract != NULL && space->vm_state != NULL && g_vm_hooks.has_module != NULL && g_vm_hooks.has_module(space->vm_state, target_module)) {
        uint64_t actual_hash = 0u;
        if (!g_vm_hooks.find_body_contract(space->vm_state, target_module, body_key, &actual_hash)) {
            ykrt_space_format_error(space, "exported body contract '%s' not found in module '%s' required by '%s'", body_key, target_module, importer_name != NULL ? importer_name : "<module>");
            return bad_st;
        }
        if (actual_hash != expected_hash) {
            ykrt_space_format_error(space, "inlined/specialized body fingerprint mismatch for '%s' in module '%s' required by '%s'", body_key, target_module, importer_name != NULL ? importer_name : "<module>");
            return bad_st;
        }
        return YK_OK;
    }

    ykrt_space_format_error(space, "missing dependency module '%s' required by '%s'", target_module, importer_name != NULL ? importer_name : "<module>");
    return YK_ERR_NOT_FOUND;
}

void yk_external_enter(YkSpace* space) {
    if (space != NULL) {
        ++space->exec.native_depth;
    }
}

void yk_external_leave(YkSpace* space) {
    if (space != NULL && space->exec.native_depth > 0u) {
        --space->exec.native_depth;
    }
}

const uint16_t* yk_external_wstr_begin(YkSpace* space, const YkString* str, uint16_t* stack_buf, uint32_t stack_cap, uint16_t** out_heap_buf) {
    if (out_heap_buf != NULL) {
        *out_heap_buf = NULL;
    }
    if (str == NULL) {
        return NULL;
    }
    if (str->byte_len == 0u) {
        if (stack_buf != NULL && stack_cap >= 1u) {
            stack_buf[0] = 0u;
            return stack_buf;
        }
        uint16_t* heap = (uint16_t*)malloc(sizeof(uint16_t));
        if (heap == NULL) {
            yk_panic(space, "out of memory converting @WideString");
        }
        heap[0] = 0u;
        if (out_heap_buf != NULL) {
            *out_heap_buf = heap;
        }
        return heap;
    }
    if (str->byte_len > (uint32_t)INT_MAX) {
        yk_panic(space, "string too long for @WideString conversion");
    }
    int needed = MultiByteToWideChar(CP_UTF8, 0u, str->data, (int)str->byte_len, NULL, 0);
    if (needed <= 0) {
        yk_panic(space, "failed converting string to UTF-16LE");
    }
    size_t total = (size_t)needed + 1u;
    if (stack_buf != NULL && total <= (size_t)stack_cap) {
        int written = MultiByteToWideChar(CP_UTF8, 0u, str->data, (int)str->byte_len, (LPWSTR)stack_buf, needed);
        if (written <= 0) {
            yk_panic(space, "failed converting string to UTF-16LE");
        }
        stack_buf[written] = 0u;
        return stack_buf;
    }
    uint16_t* heap = (uint16_t*)malloc(total * sizeof(uint16_t));
    if (heap == NULL) {
        yk_panic(space, "out of memory converting @WideString");
    }
    int written = MultiByteToWideChar(CP_UTF8, 0u, str->data, (int)str->byte_len, (LPWSTR)heap, needed);
    if (written <= 0) {
        free(heap);
        yk_panic(space, "failed converting string to UTF-16LE");
    }
    heap[written] = 0u;
    if (out_heap_buf != NULL) {
        *out_heap_buf = heap;
    }
    return heap;
}

void yk_external_wstr_end(uint16_t* heap_buf) {
    if (heap_buf == NULL) {
        return;
    }
    DWORD saved_err = GetLastError();
    free(heap_buf);
    SetLastError(saved_err);
}

void yk_frame_push(YkSpace* space, YkFrame* frame) {
    if (space == NULL || frame == NULL) {
        return;
    }
    volatile uint8_t stack_probe = 0;
    uintptr_t sp = (uintptr_t)(&stack_probe);
    (void)stack_probe;
    if (space->exec.stack_low_limit != 0u && space->exec.stack_high_limit > space->exec.stack_low_limit) {
        uintptr_t avail = space->exec.stack_high_limit - space->exec.stack_low_limit;
        uintptr_t margin = (avail > (YKRT_STACK_SAFETY_MARGIN * 2u)) ? YKRT_STACK_SAFETY_MARGIN : (avail / 4u);
        uintptr_t safe_floor = space->exec.stack_low_limit + margin;
        if (sp <= safe_floor) {
            yk_panic(space, "stack overflow");
        }
    }
    frame->prev = space->exec.top_frame;
    space->exec.top_frame = frame;
}

void yk_frame_pop(YkSpace* space, YkFrame* frame) {
    if (space == NULL || frame == NULL) {
        return;
    }
    space->exec.top_frame = frame->prev;
}

void yk_check_stack_margin(YkSpace* space, size_t needed_bytes) {
    if (space == NULL) {
        return;
    }
    volatile uint8_t stack_probe = 0;
    uintptr_t sp = (uintptr_t)(&stack_probe);
    (void)stack_probe;
    if (space->exec.stack_low_limit != 0u && space->exec.stack_high_limit > space->exec.stack_low_limit) {
        uintptr_t avail = space->exec.stack_high_limit - space->exec.stack_low_limit;
        uintptr_t margin = (avail > (YKRT_STACK_SAFETY_MARGIN * 2u)) ? YKRT_STACK_SAFETY_MARGIN : (avail / 4u);
        uintptr_t safe_floor = space->exec.stack_low_limit + margin;
        if (sp <= safe_floor || (sp - safe_floor) <= needed_bytes) {
            yk_panic(space, "stack overflow");
        }
    }
}

_Noreturn void yk_panic_str(YkSpace* space, const YkString* message) {
    yk_panic(space, (message != NULL) ? yk_string_data(message) : "panic");
}

_Noreturn void yk_panic_null_assertion(YkSpace* space) {
    yk_panic(space, "null assertion failed");
}

_Noreturn void yk_panic_cast(YkSpace* space, const char* actual_type_name, const char* target_type_name) {
    const char* actual = (actual_type_name != NULL) ? actual_type_name : "null";
    const char* target = (target_type_name != NULL) ? target_type_name : "<type>";
    char buf[512];
    snprintf(buf, sizeof(buf), "cannot cast '%s' to '%s'", actual, target);
    yk_panic(space, buf);
}

_Noreturn void yk_panic_lateinit(YkSpace* space, const char* prop_name) {
    const char* name = (prop_name != NULL) ? prop_name : "<unknown>";
    char buf[512];
    snprintf(buf, sizeof(buf), "lateinit property '%s' has not been initialized", name);
    yk_panic(space, buf);
}

_Noreturn void yk_panic(YkSpace* space, const char* message) {
    const char* msg = (message != NULL) ? message : "unknown panic";
    fprintf(stderr, "panic: %s\n", msg);
    if (space != NULL) {
        ykrt_space_set_error(space, msg);
        YkStackFrameInfo stack_buf[64];
        YkStackFrameInfo* frames = stack_buf;
        uint32_t frame_count = 0;
        const YkFrame* cur = space->exec.top_frame;
        while (cur != NULL) {
            ++frame_count;
            cur = cur->prev;
        }
        uint32_t hook_cap = (frame_count > 1024u) ? 1024u : frame_count;
        if (hook_cap > 64u) {
            frames = (YkStackFrameInfo*)malloc(sizeof(YkStackFrameInfo) * hook_cap);
            if (frames == NULL) {
                frames = stack_buf;
                hook_cap = 64u;
            }
        }
        cur = space->exec.top_frame;
        uint32_t idx = 0;
        uint32_t printed = 0;
        uint32_t bottom_start = (frame_count > 72u) ? (frame_count - 8u) : frame_count;
        while (cur != NULL) {
            const char* fn_name = (cur->fn != NULL && cur->fn->name != NULL) ? cur->fn->name : "<unknown>";
            const char* file_name = (cur->fn != NULL && cur->fn->file != NULL) ? cur->fn->file : "<unknown>";
            if (frame_count <= 72u || printed < 64u || printed >= bottom_start) {
                if (frame_count > 72u && printed == bottom_start) {
                    fprintf(stderr, "  ... (%u more frames)\n", frame_count - 72u);
                }
                fprintf(stderr, "  at %s (%s:%d)\n", fn_name, file_name, cur->line);
            }
            if (idx < hook_cap) {
                frames[idx].func_name = fn_name;
                frames[idx].file = file_name;
                frames[idx].line = cur->line;
                ++idx;
            }
            ++printed;
            cur = cur->prev;
        }
        fflush(stderr);
        if (space->panic_hook != NULL) {
            space->panic_hook(space, msg, frames, idx, space->panic_hook_user_data);
        }
        if (frames != stack_buf) {
            free(frames);
        }
        if (space->exec.unwind_top != NULL && space->exec.native_depth == space->exec.unwind_top->native_depth_watermark) {
            longjmp(space->exec.unwind_top->buf, 1);
        }
    } else {
        fflush(stderr);
    }
#ifdef _MSC_VER
    _set_abort_behavior(0u, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    abort();
}

/* ---- M6.2c：纯值 Array<T> 零拷贝访问、复合值托管根槽、跨空间值深拷贝与宿主闭包 ---- */

static const YkTypeDesc* find_loaded_value_array_desc_n(const YkSpace* space, const char* elem_sig, size_t elem_len) {
    if (space == NULL || elem_sig == NULL || elem_len == 0u || elem_len >= 512u) {
        return NULL;
    }
    char sig_buf[512];
    memcpy(sig_buf, elem_sig, elem_len);
    sig_buf[elem_len] = '\0';

    const YkTypeDesc* fallback = NULL;
    for (uint32_t mi = 0u; mi < space->aot_active_count; ++mi) {
        const YkAotModuleInstance* inst = space->aot_active[mi];
        const YkModuleDesc* d = inst->desc;
        for (uint32_t vi = 0u; vi < d->value_array_desc_count; ++vi) {
            const YkValueArrayDesc* vad = &d->value_array_descs[vi];
            if (vad->elem_type_sig != NULL && vad->array_type_desc != NULL && strcmp(vad->elem_type_sig, sig_buf) == 0) {
                const YkTypeDesc* td = ykrt_aot_instance_map_desc(inst, vad->array_type_desc);
                if (td->base_vtable != NULL || td->itable_count > 0u) {
                    return td;
                }
                if (fallback == NULL) {
                    fallback = td;
                }
            }
        }
        for (uint32_t ti = 0u; ti < d->host_type_count; ++ti) {
            const YkTypeContractDesc* ht = &d->host_types[ti];
            if (ht->qualified_name != NULL && ht->array_type_desc != NULL && strcmp(ht->qualified_name, sig_buf) == 0) {
                const YkTypeDesc* td = ykrt_aot_instance_map_desc(inst, ht->array_type_desc);
                if (td->base_vtable != NULL || td->itable_count > 0u) {
                    return td;
                }
                if (fallback == NULL) {
                    fallback = td;
                }
            }
        }
    }
    if (g_vm_registered && g_vm_hooks.find_value_array_desc != NULL && space->vm_state != NULL) {
        const YkTypeDesc* vm_td = NULL;
        if (g_vm_hooks.find_value_array_desc(space->vm_state, sig_buf, &vm_td) && vm_td != NULL) {
            if (vm_td->base_vtable != NULL || vm_td->itable_count > 0u) {
                return vm_td;
            }
            if (fallback == NULL) {
                fallback = vm_td;
            }
        }
    }
    return fallback;
}

static const YkTypeDesc* get_or_create_pure_value_array_desc(YkSpace* space, const char* elem_sig, size_t elem_len, uint32_t elem_size, uint32_t elem_align) {
    const YkTypeDesc* loaded = find_loaded_value_array_desc_n(space, elem_sig, elem_len);
    if (loaded != NULL) {
        return loaded;
    }
    for (uint32_t i = 0u; i < space->synth_array_desc_count; ++i) {
        const YkSynthArrayDescEntry* cur = space->synth_array_descs[i];
        if (cur != NULL && strlen(cur->elem_type_sig) == elem_len && memcmp(cur->elem_type_sig, elem_sig, elem_len) == 0) {
            return &cur->desc;
        }
    }
    if (space->synth_array_desc_count >= space->synth_array_desc_cap) {
        uint32_t new_cap = (space->synth_array_desc_cap == 0u) ? 8u : (space->synth_array_desc_cap * 2u);
        YkSynthArrayDescEntry** grown = (YkSynthArrayDescEntry**)realloc(space->synth_array_descs, sizeof(YkSynthArrayDescEntry*) * (size_t)new_cap);
        if (grown == NULL) {
            ykrt_space_set_error(space, "out of memory allocating array type descriptor table");
            return NULL;
        }
        space->synth_array_descs = grown;
        space->synth_array_desc_cap = new_cap;
    }
    YkSynthArrayDescEntry* entry = (YkSynthArrayDescEntry*)calloc(1u, sizeof(YkSynthArrayDescEntry));
    if (entry == NULL) {
        ykrt_space_set_error(space, "out of memory allocating array type descriptor");
        return NULL;
    }
    entry->elem_type_sig = (char*)malloc(elem_len + 1u);
    const char* short_name = elem_sig;
    for (size_t i = 0u; i < elem_len; ++i) {
        if (elem_sig[i] == '.') {
            short_name = elem_sig + i + 1u;
        }
    }
    size_t short_len = (size_t)((elem_sig + elem_len) - short_name);
    size_t rt_name_len = 7u + short_len; /* "Array<" + short_name + ">" */
    entry->runtime_name = (char*)malloc(rt_name_len + 1u);
    if (entry->elem_type_sig == NULL || entry->runtime_name == NULL) {
        free(entry->elem_type_sig);
        free(entry->runtime_name);
        free(entry);
        ykrt_space_set_error(space, "out of memory allocating array type descriptor name");
        return NULL;
    }
    memcpy(entry->elem_type_sig, elem_sig, elem_len);
    entry->elem_type_sig[elem_len] = '\0';
    memcpy(entry->runtime_name, "Array<", 6u);
    memcpy(entry->runtime_name + 6u, short_name, short_len);
    entry->runtime_name[6u + short_len] = '>';
    entry->runtime_name[rt_name_len] = '\0';

    uint32_t eal = elem_align > 0u ? elem_align : 1u;
    uint32_t esz = elem_size;
    uint32_t stride = (uint32_t)align_up_abi((size_t)esz, (size_t)eal);
    uint32_t heap_al = eal > 8u ? eal : 8u;

    entry->desc.type_id = ykrt_compute_array_class_type_id(elem_sig, elem_len);
    entry->desc.name = entry->runtime_name;
    entry->desc.kind = YK_TYPE_RAW_ARRAY;
    entry->desc.size = (uint32_t)sizeof(void*);
    entry->desc.align = (uint32_t)_Alignof(void*);
    entry->desc.heap_size = (uint32_t)sizeof(YkRawArray);
    entry->desc.heap_align = heap_al;
    entry->desc.base_vtable = g_yk_default_base_vtable;
    entry->desc.elem_stride = stride;
    space->synth_array_descs[space->synth_array_desc_count++] = entry;
    return &entry->desc;
}

void ykrt_space_upgrade_array_descs(YkSpace* space) {
    if (space == NULL || space->synth_array_desc_count == 0u || space->gc_objects == NULL) {
        return;
    }
    for (uint32_t si = 0u; si < space->synth_array_desc_count; ++si) {
        const YkSynthArrayDescEntry* entry = space->synth_array_descs[si];
        if (entry == NULL || entry->elem_type_sig == NULL) {
            continue;
        }
        const YkTypeDesc* full_td = find_loaded_value_array_desc_n(space, entry->elem_type_sig, strlen(entry->elem_type_sig));
        if (full_td == NULL) {
            continue;
        }
        YkObjHeader* cur = space->gc_objects;
        while (cur != NULL) {
            const YkTypeDesc* cur_td = ykrt_obj_type_desc(cur);
            if (cur_td == &entry->desc) {
                ykrt_obj_set_desc(cur, full_td);
            }
            cur = cur->gc_next;
        }
    }
}

static YkStatus validate_pure_value_array_elem(YkSpace* space, const char* elem_sig, size_t elem_len, int require_host_bound, uint32_t* out_size, uint32_t* out_align, const YkTypeContractDesc** out_contract) {
    if (out_contract != NULL) {
        *out_contract = NULL;
    }
    if (elem_sig == NULL || elem_len == 0u || elem_len >= 512u) {
        ykrt_space_set_error(space, "invalid empty or oversized element type signature");
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_is_builtin_pure_value_prim_sig(elem_sig, elem_len, out_size, out_align)) {
        return YK_OK;
    }
    char qbuf[512];
    memcpy(qbuf, elem_sig, elem_len);
    qbuf[elem_len] = '\0';

    if (strcmp(qbuf, "String") == 0 || strcmp(qbuf, "AnyRef") == 0 || strcmp(qbuf, "NativeHandle") == 0 || strcmp(qbuf, "Unit") == 0 || strcmp(qbuf, "Nothing") == 0 || qbuf[elem_len - 1u] == '?' || strncmp(qbuf, "Fn(", 3u) == 0 ||
        strncmp(qbuf, "Array<", 6u) == 0 || strncmp(qbuf, "RawArray<", 9u) == 0 || strncmp(qbuf, "InlineArray<", 12u) == 0 || strncmp(qbuf, "Range<", 6u) == 0 || strchr(qbuf, '<') != NULL || strchr(qbuf, '.') == NULL) {
        ykrt_space_format_error(space, "element type '%s' is not a direct-memory-compatible pure value type for host Array<T> access", qbuf);
        return YK_ERR_DENIED;
    }

    const YkTypeContractDesc* contract = NULL;
    if (!find_loaded_type_contract(space, qbuf, NULL, NULL, NULL, &contract) || contract == NULL) {
        ykrt_space_format_error(space, "array element type '%s' is not loaded as a public type in space", qbuf);
        return YK_ERR_NOT_FOUND;
    }
    if ((contract->kind != (uint8_t)YK_HOST_TYPE_STRUCT && contract->kind != (uint8_t)YK_HOST_TYPE_ENUM) || (contract->flags & YK_HOST_TYPE_POD_VALUE) == 0u || (contract->flags & YK_HOST_TYPE_HAS_GC_REFS) != 0u) {
        ykrt_space_format_error(space, "element type '%s' contains GC references or non-POD constraints and cannot be accessed as a raw value Array<T>", qbuf);
        return YK_ERR_DENIED;
    }
    if (require_host_bound) {
        const YkHostTypeSpec* spec = ykrt_find_registered_host_type_spec(space, qbuf, elem_len);
        if (spec == NULL || (spec->flags & YK_HOST_BIND_CONTRACT_ONLY) != 0u) {
            ykrt_space_format_error(space, "pure-value Array<%s> requires a raw-layout YkHostTypeSpec bound via yk_space_bind_type", qbuf);
            return YK_ERR_DENIED;
        }
    }
    if (out_size != NULL) {
        *out_size = contract->size > 0u ? contract->size : 1u;
    }
    if (out_align != NULL) {
        *out_align = contract->align > 0u ? contract->align : 1u;
    }
    if (out_contract != NULL) {
        *out_contract = contract;
    }
    return YK_OK;
}

YkArray* yk_byte_array_new(YkSpace* space, const uint8_t* initial_data, int32_t length) {
    if (space == NULL) {
        return NULL;
    }
    if (ykrt_space_check_thread_access(space) != YK_OK) {
        return NULL;
    }
    if (length < 0) {
        ykrt_space_set_error(space, "negative byte array length");
        return NULL;
    }
    const YkTypeDesc* td = get_or_create_pure_value_array_desc(space, "UByte", 5u, 1u, 1u);
    if (td == NULL) {
        return NULL;
    }
    YkRawArray* raw = yk_raw_array_new(space, td, length);
    if (length > 0 && initial_data != NULL) {
        memcpy((uint8_t*)raw + raw->data_offset, initial_data, (size_t)(uint32_t)length);
    }
    return (YkArray*)raw;
}

YkStatus yk_array_new_values(YkSpace* space, const char* elem_type_sig, int32_t length, const void* initial_data, YkArray** out_array) {
    if (out_array != NULL) {
        *out_array = NULL;
    }
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (elem_type_sig == NULL || elem_type_sig[0] == '\0' || out_array == NULL) {
        ykrt_space_set_error(space, "invalid arguments for yk_array_new_values");
        return YK_ERR_INVALID_ARG;
    }
    if (length < 0) {
        ykrt_space_set_error(space, "negative array length");
        return YK_ERR_INVALID_ARG;
    }
    size_t sig_len = strlen(elem_type_sig);
    uint32_t elem_size = 0u;
    uint32_t elem_align = 0u;
    YkStatus vst = validate_pure_value_array_elem(space, elem_type_sig, sig_len, 1, &elem_size, &elem_align, NULL);
    if (vst != YK_OK) {
        return vst;
    }
    const YkTypeDesc* td = get_or_create_pure_value_array_desc(space, elem_type_sig, sig_len, elem_size, elem_align);
    if (td == NULL) {
        return YK_ERR_OOM;
    }
    YkRawArray* raw = yk_raw_array_new(space, td, length);
    if (length > 0 && initial_data != NULL && td->elem_stride > 0u) {
        memcpy((uint8_t*)raw + raw->data_offset, initial_data, (size_t)(uint32_t)length * (size_t)td->elem_stride);
    }
    *out_array = (YkArray*)raw;
    return YK_OK;
}

static int type_desc_has_gc_refs(const YkTypeDesc* td, uint32_t depth) {
    if (td == NULL || depth > 64u) {
        return 0;
    }
    switch (td->kind) {
    case YK_TYPE_STRING:
    case YK_TYPE_NATIVE_WRAPPER:
    case YK_TYPE_ANYREF:
    case YK_TYPE_INTERFACE:
    case YK_TYPE_CLASS:
    case YK_TYPE_CLOSURE:
    case YK_TYPE_RAW_ARRAY:
    case YK_TYPE_HOST_CLOSURE_ENV:
    case YK_TYPE_CALLBACK_HANDLE:
        return 1;
    case YK_TYPE_STRUCT:
        if (td->ref_offset_count > 0u) {
            return 1;
        }
        for (uint32_t i = 0u; i < td->sub_field_count; ++i) {
            if (td->sub_fields != NULL && type_desc_has_gc_refs(td->sub_fields[i].desc, depth + 1u)) {
                return 1;
            }
        }
        return 0;
    case YK_TYPE_ENUM:
        for (uint32_t vi = 0u; vi < td->enum_variant_count; ++vi) {
            if (td->enum_variants == NULL) {
                break;
            }
            if (td->enum_variants[vi].ref_offset_count > 0u) {
                return 1;
            }
            for (uint32_t si = 0u; si < td->enum_variants[vi].sub_field_count; ++si) {
                if (td->enum_variants[vi].sub_fields != NULL && type_desc_has_gc_refs(td->enum_variants[vi].sub_fields[si].desc, depth + 1u)) {
                    return 1;
                }
            }
        }
        return 0;
    case YK_TYPE_ARRAY:
        return (td->array_len > 0u && td->elem_desc != NULL) ? type_desc_has_gc_refs(td->elem_desc, depth + 1u) : 0;
    case YK_TYPE_NULLABLE_VALUE:
        return (td->elem_desc != NULL) ? type_desc_has_gc_refs(td->elem_desc, depth + 1u) : 0;
    default:
        return 0;
    }
}

static void* access_pure_value_array_data(YkSpace* space, YkArray* arr, const char* expected_elem_type_sig, size_t* out_byte_len) {
    if (out_byte_len != NULL) {
        *out_byte_len = 0u;
    }
    if (space == NULL || ykrt_space_check_thread_access(space) != YK_OK) {
        return NULL;
    }
    if (arr == NULL || expected_elem_type_sig == NULL || expected_elem_type_sig[0] == '\0') {
        ykrt_space_set_error(space, "invalid arguments for array data access");
        return NULL;
    }
    if (!ykrt_gc_owns_object(space, arr)) {
        ykrt_space_set_error(space, "array object does not belong to this space");
        return NULL;
    }
    size_t sig_len = strlen(expected_elem_type_sig);
    uint32_t elem_size = 0u;
    uint32_t elem_align = 0u;
    if (validate_pure_value_array_elem(space, expected_elem_type_sig, sig_len, 1, &elem_size, &elem_align, NULL) != YK_OK) {
        return NULL;
    }
    const YkTypeDesc* td = ykrt_obj_type_desc(&arr->header);
    uint64_t expected_tid = ykrt_compute_array_class_type_id(expected_elem_type_sig, sig_len);
    uint32_t expected_stride = (uint32_t)align_up_abi((size_t)elem_size, (size_t)(elem_align > 0u ? elem_align : 1u));
    if (td == NULL || td->kind != YK_TYPE_RAW_ARRAY || type_desc_has_gc_refs(td->elem_desc, 0u) || td->type_id != expected_tid || td->elem_stride != expected_stride) {
        ykrt_space_format_error(space, "array element type mismatch: object is '%s', expected 'Array<%s>'", (td != NULL && td->name != NULL) ? td->name : "Object", expected_elem_type_sig);
        return NULL;
    }
    if (out_byte_len != NULL) {
        *out_byte_len = (size_t)arr->length * (size_t)td->elem_stride;
    }
    return (uint8_t*)arr + arr->data_offset;
}

const void* yk_array_data_ro(YkSpace* space, const YkArray* arr, const char* expected_elem_type_sig, size_t* out_byte_len) {
    return access_pure_value_array_data(space, (YkArray*)arr, expected_elem_type_sig, out_byte_len);
}

void* yk_array_data_mut(YkSpace* space, YkArray* arr, const char* expected_elem_type_sig, size_t* out_byte_len) {
    return access_pure_value_array_data(space, arr, expected_elem_type_sig, out_byte_len);
}

/* 复合值根的 GC 描述符：可空值与内联数组包装按结构化签名逐层合成，名义值类型取契约描述符 */
static int count_value_gc_wrapper_descs(const YkSpace* space, const YkTypeSig* ts, const YkSigNode* node, uint32_t depth, uint32_t* io_count, int* out_has_refs) {
    *out_has_refs = 0;
    YkSigAbiLayout layout;
    if (depth > 32u || !ykrt_type_sig_node_layout(space, NULL, ts, node, 0u, &layout)) {
        return 0;
    }
    if (layout.is_ref != 0u) {
        *out_has_refs = 1;
        return 1;
    }
    switch ((YkSigKind)node->kind) {
    case YK_SIGK_NULLABLE:
    case YK_SIGK_INLINE_ARRAY: {
        int inner_refs = 0;
        if (!count_value_gc_wrapper_descs(space, ts, ykrt_type_sig_child(ts, node, 0u), depth + 1u, io_count, &inner_refs)) {
            return 0;
        }
        if (inner_refs && (node->kind == YK_SIGK_NULLABLE || node->array_len > 0u)) {
            ++(*io_count);
            *out_has_refs = 1;
        }
        return 1;
    }
    case YK_SIGK_PRIM:
    case YK_SIGK_RANGE:
        return 1;
    case YK_SIGK_NOMINAL: {
        char qbuf[512];
        if (node->text_len >= sizeof(qbuf)) {
            return 0;
        }
        memcpy(qbuf, ts->text + node->text_off, node->text_len);
        qbuf[node->text_len] = '\0';
        const YkTypeContractDesc* mt = NULL;
        if (!find_loaded_type_contract(space, qbuf, NULL, NULL, NULL, &mt) || mt == NULL) {
            return 0;
        }
        if ((mt->flags & YK_HOST_TYPE_HAS_GC_REFS) != 0u) {
            if (mt->value_gc_desc == NULL) {
                return 0;
            }
            *out_has_refs = 1;
        }
        return 1;
    }
    default:
        return 0;
    }
}

static const YkTypeDesc* build_value_gc_desc_rec(const YkSpace* space, const YkTypeSig* ts, const YkSigNode* node, YkTypeDesc* pool, uint32_t* io_used) {
    YkSigAbiLayout layout;
    if (!ykrt_type_sig_node_layout(space, NULL, ts, node, 0u, &layout)) {
        return NULL;
    }
    if (layout.is_ref != 0u) {
        return &g_yk_anyref_slot_type_desc;
    }
    switch ((YkSigKind)node->kind) {
    case YK_SIGK_NULLABLE: {
        const YkSigNode* inner = ykrt_type_sig_child(ts, node, 0u);
        const YkTypeDesc* inner_td = build_value_gc_desc_rec(space, ts, inner, pool, io_used);
        YkSigAbiLayout inner_layout;
        if (inner_td == NULL || !ykrt_type_sig_node_layout(space, NULL, ts, inner, 0u, &inner_layout)) {
            return NULL;
        }
        YkTypeDesc* wrap = &pool[(*io_used)++];
        memset(wrap, 0, sizeof(*wrap));
        wrap->name = "ValueNullable";
        wrap->kind = YK_TYPE_NULLABLE_VALUE;
        wrap->size = layout.size;
        wrap->align = layout.align;
        wrap->nullable_has_offset = inner_layout.size > 0u ? inner_layout.size : 1u;
        wrap->elem_desc = inner_td;
        return wrap;
    }
    case YK_SIGK_INLINE_ARRAY: {
        const YkSigNode* elem = ykrt_type_sig_child(ts, node, 0u);
        if (node->array_len == 0u) {
            return NULL;
        }
        const YkTypeDesc* elem_td = build_value_gc_desc_rec(space, ts, elem, pool, io_used);
        YkSigAbiLayout elem_layout;
        if (elem_td == NULL || !ykrt_type_sig_node_layout(space, NULL, ts, elem, 0u, &elem_layout)) {
            return NULL;
        }
        YkTypeDesc* wrap = &pool[(*io_used)++];
        memset(wrap, 0, sizeof(*wrap));
        wrap->name = "InlineArray";
        wrap->kind = YK_TYPE_ARRAY;
        wrap->size = layout.size;
        wrap->align = layout.align;
        wrap->elem_stride = (uint32_t)align_up_abi((size_t)(elem_layout.size > 0u ? elem_layout.size : 1u), (size_t)(elem_layout.align > 0u ? elem_layout.align : 1u));
        wrap->array_len = node->array_len;
        wrap->elem_desc = elem_td;
        return wrap;
    }
    case YK_SIGK_NOMINAL: {
        char qbuf[512];
        if (node->text_len >= sizeof(qbuf)) {
            return NULL;
        }
        memcpy(qbuf, ts->text + node->text_off, node->text_len);
        qbuf[node->text_len] = '\0';
        const YkTypeContractDesc* mt = NULL;
        const YkModuleDesc* owner_aot = NULL;
        int owner_is_aot = 0;
        if (!find_loaded_type_contract(space, qbuf, &owner_is_aot, &owner_aot, NULL, &mt) || mt == NULL || (mt->flags & YK_HOST_TYPE_HAS_GC_REFS) == 0u) {
            return NULL;
        }
        /* AOT 契约描述符映射到当前实例副本，使复合值根能按描述符保活所属执行版本 */
        return owner_is_aot ? ykrt_aot_instance_map_desc(ykrt_aot_instance_find_active_by_desc(space, owner_aot), mt->value_gc_desc) : mt->value_gc_desc;
    }
    default:
        return NULL;
    }
}

typedef struct YkValueRefCheckCtx {
    const YkSpace* space;
    int ok;
} YkValueRefCheckCtx;

static void check_owned_ref_visitor(void* ctx_ptr, void* obj) {
    YkValueRefCheckCtx* ctx = (YkValueRefCheckCtx*)ctx_ptr;
    if (!ctx->ok || obj == NULL) {
        return;
    }
    if (!ykrt_gc_owns_object(ctx->space, obj)) {
        ctx->ok = 0;
    }
}

static int validate_value_enum_tags_rec(const void* base, const YkTypeDesc* td) {
    if (base == NULL || td == NULL) {
        return 1;
    }
    if (td->kind == YK_TYPE_NULLABLE_VALUE) {
        uint8_t has = *((const uint8_t*)base + td->nullable_has_offset);
        return (has == 0u || td->elem_desc == NULL) ? 1 : validate_value_enum_tags_rec(base, td->elem_desc);
    }
    if (td->kind == YK_TYPE_ENUM) {
        uint32_t tag = 0u;
        memcpy(&tag, base, sizeof(uint32_t));
        if (tag >= td->enum_variant_count || td->enum_variants == NULL) {
            return 0;
        }
        const YkEnumVariantGcDesc* ev = &td->enum_variants[tag];
        for (uint32_t si = 0u; si < ev->sub_field_count; ++si) {
            const YkGcSubField* sf = &ev->sub_fields[si];
            uint32_t count = sf->count > 0u ? sf->count : 1u;
            for (uint32_t idx = 0u; idx < count; ++idx) {
                if (!validate_value_enum_tags_rec((const uint8_t*)base + sf->offset + ((size_t)idx * (size_t)sf->stride), sf->desc)) {
                    return 0;
                }
            }
        }
        return 1;
    }
    if (td->kind == YK_TYPE_ARRAY) {
        if (td->elem_desc != NULL && td->array_len > 0u && td->elem_stride > 0u) {
            for (uint32_t idx = 0u; idx < td->array_len; ++idx) {
                if (!validate_value_enum_tags_rec((const uint8_t*)base + ((size_t)idx * (size_t)td->elem_stride), td->elem_desc)) {
                    return 0;
                }
            }
        }
        return 1;
    }
    if (td->kind == YK_TYPE_STRUCT) {
        for (uint32_t si = 0u; si < td->sub_field_count; ++si) {
            const YkGcSubField* sf = &td->sub_fields[si];
            uint32_t count = sf->count > 0u ? sf->count : 1u;
            for (uint32_t idx = 0u; idx < count; ++idx) {
                if (!validate_value_enum_tags_rec((const uint8_t*)base + sf->offset + ((size_t)idx * (size_t)sf->stride), sf->desc)) {
                    return 0;
                }
            }
        }
    }
    return 1;
}

static int validate_value_root_payload(YkSpace* space, const void* val, const YkTypeDesc* gc_desc) {
    if (gc_desc == NULL) {
        return 1;
    }
    if (!validate_value_enum_tags_rec(val, gc_desc)) {
        ykrt_space_set_error(space, "composite value contains an out-of-range enum variant ordinal");
        return 0;
    }
    YkValueRefCheckCtx chk = {space, 1};
    ykrt_gc_scan_value(val, gc_desc, check_owned_ref_visitor, &chk);
    if (!chk.ok) {
        ykrt_space_set_error(space, "composite value contains a GC reference that does not belong to this space");
        return 0;
    }
    return 1;
}

void ykrt_value_root_free_node(YkValueRoot* root) {
    if (root == NULL) {
        return;
    }
    free(root->type_sig);
    free(root->data_alloc);
    free(root->owned_descs);
    free(root);
}

YkStatus yk_value_root_create(YkSpace* space, const char* type_sig, const void* initial_value, YkValueRoot** out_root) {
    if (out_root != NULL) {
        *out_root = NULL;
    }
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (type_sig == NULL || type_sig[0] == '\0' || initial_value == NULL || out_root == NULL) {
        ykrt_space_set_error(space, "invalid arguments for yk_value_root_create");
        return YK_ERR_INVALID_ARG;
    }
    size_t sig_len = strlen(type_sig);
    YkSigAbiLayout layout;
    if (!ykrt_resolve_sig_abi_layout(space, NULL, 0u, NULL, type_sig, sig_len, 0u, &layout)) {
        ykrt_space_format_error(space, "value root type '%s' is not loaded or recognized in space", type_sig);
        return YK_ERR_NOT_FOUND;
    }
    if (layout.is_ref != 0u || layout.size == 0u) {
        ykrt_space_format_error(space, "yk_value_root_create requires a non-Unit value type, got '%s' (use yk_root_add for reference types)", type_sig);
        return YK_ERR_INVALID_ARG;
    }

    uint32_t wrapper_count = 0u;
    int has_refs = 0;
    YkTypeSig ts;
    if (!ykrt_type_sig_parse(type_sig, sig_len, &ts) || !count_value_gc_wrapper_descs(space, &ts, &ts.nodes[0], 0u, &wrapper_count, &has_refs)) {
        ykrt_space_format_error(space, "failed resolving GC metadata for value type '%s'", type_sig);
        return YK_ERR_INVALID_ARG;
    }

    YkTypeDesc* pool = NULL;
    uint32_t used_wrappers = 0u;
    if (wrapper_count > 0u) {
        pool = (YkTypeDesc*)calloc(wrapper_count, sizeof(YkTypeDesc));
        if (pool == NULL) {
            ykrt_space_set_error(space, "out of memory allocating value root descriptor");
            return YK_ERR_OOM;
        }
    }
    const YkTypeDesc* gc_desc = has_refs ? build_value_gc_desc_rec(space, &ts, &ts.nodes[0], pool, &used_wrappers) : NULL;
    if (has_refs && gc_desc == NULL) {
        free(pool);
        ykrt_space_format_error(space, "missing value GC descriptor for '%s'", type_sig);
        return YK_ERR_INVALID_ARG;
    }
    if (!validate_value_root_payload(space, initial_value, gc_desc)) {
        free(pool);
        return YK_ERR_INVALID_ARG;
    }
    if (has_refs) {
        YkStatus deep_st = ykrt_validate_host_arg_or_error(space, "yk_value_root_create", type_sig, sig_len, initial_value);
        if (deep_st != YK_OK) {
            free(pool);
            return deep_st;
        }
    }

    YkValueRoot* root = (YkValueRoot*)calloc(1u, sizeof(YkValueRoot));
    if (root == NULL) {
        free(pool);
        return YK_ERR_OOM;
    }
    root->type_sig = dup_cstr(type_sig);
    size_t val_al = layout.align > 16u ? (size_t)layout.align : 16u;
    size_t val_sz = (size_t)layout.size;
    size_t slack = (val_al > 16u) ? (val_al - 1u) : 0u;
    root->data_alloc = calloc(1u, val_sz + slack);
    if (root->type_sig == NULL || root->data_alloc == NULL) {
        free(pool);
        ykrt_value_root_free_node(root);
        ykrt_space_set_error(space, "out of memory allocating YkValueRoot");
        return YK_ERR_OOM;
    }
    uintptr_t addr = (uintptr_t)root->data_alloc;
    if (val_al > 16u) {
        addr = (addr + (uintptr_t)(val_al - 1u)) & ~(uintptr_t)(val_al - 1u);
    }
    root->space = space;
    root->value_size = val_sz;
    root->value_align = (size_t)(layout.align > 0u ? layout.align : 1u);
    root->data = (uint8_t*)addr;
    root->gc_desc = gc_desc;
    root->owned_descs = pool;
    root->owned_desc_count = used_wrappers;
    memcpy(root->data, initial_value, val_sz);

    root->next = space->value_roots;
    if (space->value_roots != NULL) {
        space->value_roots->prev = root;
    }
    space->value_roots = root;
    *out_root = root;
    return YK_OK;
}

const void* yk_value_root_get(const YkValueRoot* root) {
    if (root == NULL || root->space == NULL || ykrt_space_check_thread_access(root->space) != YK_OK) {
        return NULL;
    }
    return root->data;
}

YkStatus yk_value_root_set(YkValueRoot* root, const void* new_value) {
    if (root == NULL || root->space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YkSpace* space = root->space;
    YKRT_GATE_OR_RETURN(space);
    if (new_value == NULL) {
        ykrt_space_set_error(space, "invalid arguments for yk_value_root_set");
        return YK_ERR_INVALID_ARG;
    }
    if (!validate_value_root_payload(space, new_value, root->gc_desc)) {
        return YK_ERR_INVALID_ARG;
    }
    if (root->gc_desc != NULL && root->type_sig != NULL) {
        YkStatus deep_st = ykrt_validate_host_arg_or_error(space, "yk_value_root_set", root->type_sig, strlen(root->type_sig), new_value);
        if (deep_st != YK_OK) {
            return deep_st;
        }
    }
    memcpy(root->data, new_value, root->value_size);
    return YK_OK;
}

YkStatus yk_value_root_destroy(YkValueRoot* root) {
    if (root == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YkSpace* space = root->space;
    if (space != NULL) {
        YkStatus gst = ykrt_space_check_release_access(space);
        if (gst != YK_OK) {
            return gst;
        }
        if (root->prev != NULL) {
            root->prev->next = root->next;
        } else if (space->value_roots == root) {
            space->value_roots = root->next;
        }
        if (root->next != NULL) {
            root->next->prev = root->prev;
        }
        root->space = NULL;
        root->prev = NULL;
        root->next = NULL;
        /* 热替换候选初始化期间销毁：回滚记录可能仍引用该根及其自有描述符，延后到事务结束释放 */
        if (ykrt_hot_swap_txn_defer_value_root(space, root)) {
            return YK_OK;
        }
    }
    ykrt_value_root_free_node(root);
    return YK_OK;
}

static void set_dual_space_error(YkSpace* src_space, YkSpace* dst_space, const char* msg) {
    ykrt_space_set_error(dst_space, msg);
    if (src_space != dst_space) {
        ykrt_space_set_error(src_space, msg);
    }
}

static YkStatus prevalidate_cross_space_copy(YkSpace* src_space, YkSpace* dst_space, const YkTypeSig* ts, const YkSigNode* node, const void* src_val, uint32_t depth, size_t* io_needed_roots, uint32_t* out_size, uint32_t* out_align);

/* 契约成员签名单独解析后按同一结构化签名递归核对 */
static YkStatus prevalidate_cross_space_copy_text(YkSpace* src_space, YkSpace* dst_space, const char* sig, size_t sig_len, const void* src_val, uint32_t depth, size_t* io_needed_roots, uint32_t* out_size, uint32_t* out_align) {
    YkTypeSig ts;
    if (sig == NULL || sig_len == 0u || sig_len >= 512u || depth > 32u || !ykrt_type_sig_parse(sig, sig_len, &ts)) {
        set_dual_space_error(src_space, dst_space, "invalid or overly nested type signature in yk_space_copy_value");
        return YK_ERR_INVALID_ARG;
    }
    return prevalidate_cross_space_copy(src_space, dst_space, &ts, &ts.nodes[0], src_val, depth, io_needed_roots, out_size, out_align);
}

static void set_copy_layout(uint32_t* out_size, uint32_t* out_align, uint32_t size, uint32_t align) {
    if (out_size != NULL) {
        *out_size = size;
    }
    if (out_align != NULL) {
        *out_align = align;
    }
}

static YkStatus prevalidate_cross_space_copy(YkSpace* src_space, YkSpace* dst_space, const YkTypeSig* ts, const YkSigNode* node, const void* src_val, uint32_t depth, size_t* io_needed_roots, uint32_t* out_size, uint32_t* out_align) {
    const char* sig = ts->text + node->text_off;
    int sl = (int)node->text_len;
    if (depth > 32u) {
        set_dual_space_error(src_space, dst_space, "invalid or overly nested type signature in yk_space_copy_value");
        return YK_ERR_INVALID_ARG;
    }
    switch ((YkSigKind)node->kind) {
    case YK_SIGK_UNIT:
        set_copy_layout(out_size, out_align, 0u, 1u);
        return YK_OK;
    case YK_SIGK_PRIM:
        if (node->name_len == 4u && memcmp(sig, "Char", 4u) == 0 && src_val != NULL) {
            uint32_t ch = 0u;
            memcpy(&ch, src_val, sizeof(uint32_t));
            if (ch > 0x10FFFFu || (ch >= 0xD800u && ch <= 0xDFFFu)) {
                set_dual_space_error(src_space, dst_space, "Char value out of valid Unicode scalar range in yk_space_copy_value");
                return YK_ERR_INVALID_ARG;
            }
        }
        set_copy_layout(out_size, out_align, node->prim_size, node->prim_align);
        return YK_OK;
    case YK_SIGK_STRING:
        if (src_val != NULL) {
            const YkString* s = NULL;
            memcpy(&s, src_val, sizeof(void*));
            if (s == NULL) {
                set_dual_space_error(src_space, dst_space, "null pointer passed for non-nullable 'String' in yk_space_copy_value");
                return YK_ERR_INVALID_ARG;
            }
            if (!ykrt_gc_owns_object(src_space, s) || !yk_is_instance(s, YK_STRING_TYPE_ID)) {
                set_dual_space_error(src_space, dst_space, "source String pointer does not belong to src_space");
                return YK_ERR_INVALID_ARG;
            }
            ++(*io_needed_roots);
        }
        set_copy_layout(out_size, out_align, (uint32_t)sizeof(void*), (uint32_t)_Alignof(void*));
        return YK_OK;
    case YK_SIGK_NULLABLE: {
        const YkSigNode* inner = ykrt_type_sig_child(ts, node, 0u);
        if (inner->kind == YK_SIGK_FN) {
            char msg[512];
            snprintf(msg, sizeof(msg), "cannot copy closure type '%.*s' across spaces", sl, sig);
            set_dual_space_error(src_space, dst_space, msg);
            return YK_ERR_DENIED;
        }
        YkSigAbiLayout src_inner;
        YkSigAbiLayout dst_inner;
        if (!ykrt_type_sig_node_layout(src_space, NULL, ts, inner, 0u, &src_inner) || !ykrt_type_sig_node_layout(dst_space, NULL, ts, inner, 0u, &dst_inner)) {
            char msg[512];
            snprintf(msg, sizeof(msg), "type '%.*s' is not loaded in both spaces", (int)inner->text_len, ts->text + inner->text_off);
            set_dual_space_error(src_space, dst_space, msg);
            return YK_ERR_NOT_FOUND;
        }
        if (src_inner.is_ref != 0u) {
            void* ptr = NULL;
            if (src_val != NULL) {
                memcpy(&ptr, src_val, sizeof(void*));
            }
            YkStatus inner_st = prevalidate_cross_space_copy(src_space, dst_space, ts, inner, (src_val != NULL && ptr != NULL) ? src_val : NULL, depth + 1u, io_needed_roots, NULL, NULL);
            if (inner_st != YK_OK) {
                return inner_st;
            }
            set_copy_layout(out_size, out_align, (uint32_t)sizeof(void*), (uint32_t)_Alignof(void*));
            return YK_OK;
        }
        uint32_t isz = 0u;
        uint32_t ial = 0u;
        uint8_t has = 0u;
        if (src_val != NULL) {
            has = *((const uint8_t*)src_val + (src_inner.size > 0u ? src_inner.size : 1u));
        }
        YkStatus inner_st = prevalidate_cross_space_copy(src_space, dst_space, ts, inner, (src_val != NULL && has != 0u) ? src_val : NULL, depth + 1u, io_needed_roots, &isz, &ial);
        if (inner_st != YK_OK) {
            return inner_st;
        }
        uint32_t eff_sz = isz > 0u ? isz : 1u;
        uint32_t eff_al = ial > 0u ? ial : 1u;
        set_copy_layout(out_size, out_align, (uint32_t)align_up_abi((size_t)eff_sz + 1u, (size_t)eff_al), eff_al);
        return YK_OK;
    }
    case YK_SIGK_ARRAY: {
        const YkSigNode* elem = ykrt_type_sig_child(ts, node, 0u);
        const char* elem_sig = ts->text + elem->text_off;
        size_t elem_len = elem->text_len;
        uint32_t src_esz = 0u;
        uint32_t src_eal = 0u;
        uint32_t dst_esz = 0u;
        uint32_t dst_eal = 0u;
        const YkTypeContractDesc* src_ec = NULL;
        const YkTypeContractDesc* dst_ec = NULL;
        YkStatus sv = validate_pure_value_array_elem(src_space, elem_sig, elem_len, 0, &src_esz, &src_eal, &src_ec);
        if (sv != YK_OK) {
            ykrt_space_set_error(dst_space, src_space->last_error);
            return sv;
        }
        YkStatus dv = validate_pure_value_array_elem(dst_space, elem_sig, elem_len, 0, &dst_esz, &dst_eal, &dst_ec);
        if (dv != YK_OK) {
            ykrt_space_set_error(src_space, dst_space->last_error);
            return dv;
        }
        if (src_esz != dst_esz || src_eal != dst_eal || ((src_ec != NULL) != (dst_ec != NULL)) || (src_ec != NULL && (src_ec->layout_hash != dst_ec->layout_hash || src_ec->type_id != dst_ec->type_id))) {
            set_dual_space_error(src_space, dst_space, "array element type layout contract mismatch between src_space and dst_space");
            return YK_ERR_BAD_MODULE;
        }
        if (src_val != NULL) {
            const YkArray* arr = NULL;
            memcpy(&arr, src_val, sizeof(void*));
            if (arr == NULL) {
                set_dual_space_error(src_space, dst_space, "null pointer passed for non-nullable Array<T> in yk_space_copy_value");
                return YK_ERR_INVALID_ARG;
            }
            const YkTypeDesc* td = ykrt_obj_type_desc(&arr->header);
            uint64_t exp_tid = ykrt_compute_array_class_type_id(elem_sig, elem_len);
            uint32_t exp_stride = (uint32_t)align_up_abi((size_t)src_esz, (size_t)(src_eal > 0u ? src_eal : 1u));
            if (!ykrt_gc_owns_object(src_space, arr) || td == NULL || td->kind != YK_TYPE_RAW_ARRAY || type_desc_has_gc_refs(td->elem_desc, 0u) || td->type_id != exp_tid || td->elem_stride != exp_stride) {
                set_dual_space_error(src_space, dst_space, "source Array<T> object does not belong to src_space or does not match signature");
                return YK_ERR_INVALID_ARG;
            }
            ++(*io_needed_roots);
        }
        set_copy_layout(out_size, out_align, (uint32_t)sizeof(void*), (uint32_t)_Alignof(void*));
        return YK_OK;
    }
    case YK_SIGK_INLINE_ARRAY: {
        const YkSigNode* elem = ykrt_type_sig_child(ts, node, 0u);
        uint32_t esz = 0u;
        uint32_t eal = 0u;
        YkStatus est = prevalidate_cross_space_copy(src_space, dst_space, ts, elem, NULL, depth + 1u, io_needed_roots, &esz, &eal);
        if (est != YK_OK) {
            return est;
        }
        uint32_t eff_al = eal > 0u ? eal : 1u;
        size_t stride = align_up_abi((size_t)(esz > 0u ? esz : 1u), (size_t)eff_al);
        for (uint32_t i = 0u; src_val != NULL && i < node->array_len; ++i) {
            est = prevalidate_cross_space_copy(src_space, dst_space, ts, elem, (const uint8_t*)src_val + ((size_t)i * stride), depth + 1u, io_needed_roots, NULL, NULL);
            if (est != YK_OK) {
                return est;
            }
        }
        set_copy_layout(out_size, out_align, (uint32_t)(node->array_len > 0u ? (stride * (size_t)node->array_len) : 1u), eff_al);
        return YK_OK;
    }
    case YK_SIGK_NOMINAL:
        break;
    default: {
        char msg[512];
        snprintf(msg, sizeof(msg), "type '%.*s' holds space-pinned references or code handles and cannot be copied across spaces", sl, sig);
        set_dual_space_error(src_space, dst_space, msg);
        return YK_ERR_DENIED;
    }
    }

    char qbuf[512];
    memcpy(qbuf, sig, node->text_len);
    qbuf[node->text_len] = '\0';
    const YkTypeContractDesc* src_mt = NULL;
    const YkTypeContractDesc* dst_mt = NULL;
    if (!find_loaded_type_contract(src_space, qbuf, NULL, NULL, NULL, &src_mt) || src_mt == NULL || !find_loaded_type_contract(dst_space, qbuf, NULL, NULL, NULL, &dst_mt) || dst_mt == NULL) {
        char msg[512];
        snprintf(msg, sizeof(msg), "type '%s' must be loaded as a public type in both src_space and dst_space", qbuf);
        set_dual_space_error(src_space, dst_space, msg);
        return YK_ERR_NOT_FOUND;
    }
    if (src_mt->kind != dst_mt->kind) {
        set_dual_space_error(src_space, dst_space, "type kind mismatch between src_space and dst_space");
        return YK_ERR_BAD_MODULE;
    }
    if (src_mt->kind == (uint8_t)YK_HOST_TYPE_CLASS || src_mt->kind == (uint8_t)YK_HOST_TYPE_INTERFACE) {
        char msg[512];
        snprintf(msg, sizeof(msg), "reference %s '%s' cannot be copied across spaces", ykrt_host_type_kind_name(src_mt->kind), qbuf);
        set_dual_space_error(src_space, dst_space, msg);
        return YK_ERR_DENIED;
    }
    if (src_mt->layout_hash != dst_mt->layout_hash || src_mt->size != dst_mt->size || src_mt->align != dst_mt->align || src_mt->flags != dst_mt->flags) {
        char msg[512];
        snprintf(msg, sizeof(msg), "layout contract mismatch for '%s' between src_space and dst_space", qbuf);
        set_dual_space_error(src_space, dst_space, msg);
        return YK_ERR_BAD_MODULE;
    }
    if (src_mt->kind == (uint8_t)YK_HOST_TYPE_STRUCT) {
        if ((src_mt->flags & YK_HOST_TYPE_HAS_NON_PUBLIC_FIELDS) != 0u) {
            if ((src_mt->flags & YK_HOST_TYPE_HAS_GC_REFS) != 0u) {
                char msg[512];
                snprintf(msg, sizeof(msg), "struct '%s' has non-public GC reference fields and cannot be copied across spaces", qbuf);
                set_dual_space_error(src_space, dst_space, msg);
                return YK_ERR_DENIED;
            }
        } else {
            if (src_mt->field_count != dst_mt->field_count) {
                set_dual_space_error(src_space, dst_space, "struct field count mismatch between src_space and dst_space");
                return YK_ERR_BAD_MODULE;
            }
            for (uint32_t fi = 0u; fi < src_mt->field_count; ++fi) {
                const YkTypeFieldContractDesc* sf = &src_mt->fields[fi];
                const YkTypeFieldContractDesc* df = &dst_mt->fields[fi];
                if (strcmp(sf->name, df->name) != 0 || !ykrt_type_sig_same_cstr(sf->type_sig, df->type_sig) || sf->offset != df->offset || sf->size != df->size) {
                    set_dual_space_error(src_space, dst_space, "struct field layout mismatch between src_space and dst_space");
                    return YK_ERR_BAD_MODULE;
                }
                const void* fld_ptr = (src_val != NULL) ? ((const uint8_t*)src_val + sf->offset) : NULL;
                YkStatus fst = prevalidate_cross_space_copy_text(src_space, dst_space, sf->type_sig, strlen(sf->type_sig), fld_ptr, depth + 1u, io_needed_roots, NULL, NULL);
                if (fst != YK_OK) {
                    return fst;
                }
            }
        }
    } else if (src_mt->kind == (uint8_t)YK_HOST_TYPE_ENUM) {
        if (src_mt->variant_count != dst_mt->variant_count) {
            set_dual_space_error(src_space, dst_space, "enum variant count mismatch between src_space and dst_space");
            return YK_ERR_BAD_MODULE;
        }
        uint32_t active_tag = UINT32_MAX;
        if (src_val != NULL) {
            memcpy(&active_tag, src_val, sizeof(uint32_t));
            if (active_tag >= src_mt->variant_count) {
                set_dual_space_error(src_space, dst_space, "source enum value has an out-of-range variant ordinal");
                return YK_ERR_INVALID_ARG;
            }
        }
        for (uint32_t vi = 0u; vi < src_mt->variant_count; ++vi) {
            const YkEnumVariantContractDesc* sv = &src_mt->variants[vi];
            const YkEnumVariantContractDesc* dv = &dst_mt->variants[vi];
            if (strcmp(sv->name, dv->name) != 0 || sv->ordinal != dv->ordinal || sv->payload_field_count != dv->payload_field_count) {
                set_dual_space_error(src_space, dst_space, "enum variant contract mismatch between src_space and dst_space");
                return YK_ERR_BAD_MODULE;
            }
            for (uint32_t pfi = 0u; pfi < sv->payload_field_count; ++pfi) {
                const YkTypeFieldContractDesc* sf = &sv->payload_fields[pfi];
                const YkTypeFieldContractDesc* df = &dv->payload_fields[pfi];
                if (strcmp(sf->name, df->name) != 0 || !ykrt_type_sig_same_cstr(sf->type_sig, df->type_sig) || sf->offset != df->offset || sf->size != df->size) {
                    set_dual_space_error(src_space, dst_space, "enum payload field mismatch between src_space and dst_space");
                    return YK_ERR_BAD_MODULE;
                }
                const void* p_ptr = (src_val != NULL && vi == active_tag) ? ((const uint8_t*)src_val + sf->offset) : NULL;
                YkStatus pst = prevalidate_cross_space_copy_text(src_space, dst_space, sf->type_sig, strlen(sf->type_sig), p_ptr, depth + 1u, io_needed_roots, NULL, NULL);
                if (pst != YK_OK) {
                    return pst;
                }
            }
        }
    }
    set_copy_layout(out_size, out_align, src_mt->size > 0u ? src_mt->size : 1u, src_mt->align > 0u ? src_mt->align : 1u);
    return YK_OK;
}

typedef struct YkCrossCopyExecCtx {
    YkSpace* src_space;
    YkSpace* dst_space;
    void** root_slots;
    size_t root_cap;
    size_t root_used;
} YkCrossCopyExecCtx;

static YkStatus execute_cross_space_copy(YkCrossCopyExecCtx* ctx, const YkTypeSig* ts, const YkSigNode* node, const void* src_val, void* dst_val);

static YkStatus execute_cross_space_copy_text(YkCrossCopyExecCtx* ctx, const char* sig, const void* src_val, void* dst_val) {
    YkTypeSig ts;
    if (sig == NULL || !ykrt_type_sig_parse(sig, strlen(sig), &ts)) {
        return YK_ERR_INVALID_ARG;
    }
    return execute_cross_space_copy(ctx, &ts, &ts.nodes[0], src_val, dst_val);
}

static YkStatus execute_cross_space_copy(YkCrossCopyExecCtx* ctx, const YkTypeSig* ts, const YkSigNode* node, const void* src_val, void* dst_val) {
    switch ((YkSigKind)node->kind) {
    case YK_SIGK_UNIT:
        return YK_OK;
    case YK_SIGK_PRIM:
        memcpy(dst_val, src_val, node->prim_size);
        return YK_OK;
    case YK_SIGK_STRING: {
        const YkString* s = NULL;
        memcpy(&s, src_val, sizeof(void*));
        YkString* copy = yk_string_new(ctx->dst_space, yk_string_data(s), yk_string_len(s));
        if (ctx->root_used < ctx->root_cap) {
            ctx->root_slots[ctx->root_used++] = copy;
        }
        memcpy(dst_val, &copy, sizeof(void*));
        return YK_OK;
    }
    case YK_SIGK_NULLABLE: {
        const YkSigNode* inner = ykrt_type_sig_child(ts, node, 0u);
        YkSigAbiLayout inner_layout;
        if (!ykrt_type_sig_node_layout(ctx->dst_space, NULL, ts, inner, 0u, &inner_layout)) {
            return YK_ERR_NOT_FOUND;
        }
        if (inner_layout.is_ref != 0u) {
            void* ptr = NULL;
            memcpy(&ptr, src_val, sizeof(void*));
            if (ptr == NULL) {
                memcpy(dst_val, &ptr, sizeof(void*));
                return YK_OK;
            }
            return execute_cross_space_copy(ctx, ts, inner, src_val, dst_val);
        }
        uint32_t isz = inner_layout.size > 0u ? inner_layout.size : 1u;
        uint32_t ial = inner_layout.align > 0u ? inner_layout.align : 1u;
        memset(dst_val, 0, align_up_abi((size_t)isz + 1u, (size_t)ial));
        if (*((const uint8_t*)src_val + isz) != 0u) {
            YkStatus st = execute_cross_space_copy(ctx, ts, inner, src_val, dst_val);
            if (st != YK_OK) {
                return st;
            }
            *((uint8_t*)dst_val + isz) = 1u;
        }
        return YK_OK;
    }
    case YK_SIGK_ARRAY: {
        const YkSigNode* elem = ykrt_type_sig_child(ts, node, 0u);
        const char* elem_sig = ts->text + elem->text_off;
        uint32_t esz = 0u;
        uint32_t eal = 0u;
        YkStatus vst = validate_pure_value_array_elem(ctx->dst_space, elem_sig, elem->text_len, 0, &esz, &eal, NULL);
        if (vst != YK_OK) {
            return vst;
        }
        const YkTypeDesc* dst_td = get_or_create_pure_value_array_desc(ctx->dst_space, elem_sig, elem->text_len, esz, eal);
        if (dst_td == NULL) {
            return YK_ERR_OOM;
        }
        const YkArray* src_arr = NULL;
        memcpy(&src_arr, src_val, sizeof(void*));
        YkRawArray* dst_arr = yk_raw_array_new(ctx->dst_space, dst_td, (int32_t)src_arr->length);
        if (ctx->root_used < ctx->root_cap) {
            ctx->root_slots[ctx->root_used++] = dst_arr;
        }
        if (src_arr->length > 0u && dst_td->elem_stride > 0u) {
            memcpy((uint8_t*)dst_arr + dst_arr->data_offset, (const uint8_t*)src_arr + src_arr->data_offset, (size_t)src_arr->length * (size_t)dst_td->elem_stride);
        }
        memcpy(dst_val, &dst_arr, sizeof(void*));
        return YK_OK;
    }
    case YK_SIGK_INLINE_ARRAY: {
        const YkSigNode* elem = ykrt_type_sig_child(ts, node, 0u);
        YkSigAbiLayout elem_layout;
        if (!ykrt_type_sig_node_layout(ctx->dst_space, NULL, ts, elem, 0u, &elem_layout)) {
            return YK_ERR_NOT_FOUND;
        }
        size_t stride = align_up_abi((size_t)(elem_layout.size > 0u ? elem_layout.size : 1u), (size_t)(elem_layout.align > 0u ? elem_layout.align : 1u));
        memset(dst_val, 0, node->array_len > 0u ? (stride * (size_t)node->array_len) : 1u);
        for (uint32_t i = 0u; i < node->array_len; ++i) {
            YkStatus st = execute_cross_space_copy(ctx, ts, elem, (const uint8_t*)src_val + ((size_t)i * stride), (uint8_t*)dst_val + ((size_t)i * stride));
            if (st != YK_OK) {
                return st;
            }
        }
        return YK_OK;
    }
    case YK_SIGK_NOMINAL:
        break;
    default:
        return YK_ERR_DENIED;
    }

    char qbuf[512];
    memcpy(qbuf, ts->text + node->text_off, node->text_len);
    qbuf[node->text_len] = '\0';
    const YkTypeContractDesc* mt = NULL;
    if (!find_loaded_type_contract(ctx->dst_space, qbuf, NULL, NULL, NULL, &mt) || mt == NULL) {
        return YK_ERR_NOT_FOUND;
    }
    uint32_t tsz = mt->size > 0u ? mt->size : 1u;
    if (mt->kind == (uint8_t)YK_HOST_TYPE_STRUCT) {
        if ((mt->flags & YK_HOST_TYPE_HAS_NON_PUBLIC_FIELDS) != 0u && (mt->flags & YK_HOST_TYPE_HAS_GC_REFS) == 0u) {
            memcpy(dst_val, src_val, tsz);
            return YK_OK;
        }
        memset(dst_val, 0, tsz);
        for (uint32_t fi = 0u; fi < mt->field_count; ++fi) {
            const YkTypeFieldContractDesc* mf = &mt->fields[fi];
            YkStatus st = execute_cross_space_copy_text(ctx, mf->type_sig, (const uint8_t*)src_val + mf->offset, (uint8_t*)dst_val + mf->offset);
            if (st != YK_OK) {
                return st;
            }
        }
        return YK_OK;
    }
    if (mt->kind == (uint8_t)YK_HOST_TYPE_ENUM) {
        memset(dst_val, 0, tsz);
        uint32_t tag = 0u;
        memcpy(&tag, src_val, sizeof(uint32_t));
        memcpy(dst_val, &tag, sizeof(uint32_t));
        const YkEnumVariantContractDesc* mv = &mt->variants[tag];
        for (uint32_t pfi = 0u; pfi < mv->payload_field_count; ++pfi) {
            const YkTypeFieldContractDesc* pf = &mv->payload_fields[pfi];
            YkStatus st = execute_cross_space_copy_text(ctx, pf->type_sig, (const uint8_t*)src_val + pf->offset, (uint8_t*)dst_val + pf->offset);
            if (st != YK_OK) {
                return st;
            }
        }
        return YK_OK;
    }
    return YK_ERR_DENIED;
}

static const YkFuncInfo g_yk_copy_value_frame_info = {"<yk_space_copy_value>", "<host>"};

YkStatus yk_space_copy_value(YkSpace* src_space, YkSpace* dst_space, const char* type_sig, const void* src_val, void* dst_val) {
    if (src_space == NULL || dst_space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YkStatus st_src = ykrt_space_check_thread_access(src_space);
    if (st_src != YK_OK) {
        return st_src;
    }
    YkStatus st_dst = ykrt_space_check_thread_access(dst_space);
    if (st_dst != YK_OK) {
        return st_dst;
    }
    if (type_sig == NULL || type_sig[0] == '\0' || src_val == NULL || dst_val == NULL) {
        set_dual_space_error(src_space, dst_space, "invalid arguments for yk_space_copy_value");
        return YK_ERR_INVALID_ARG;
    }

    size_t sig_len = strlen(type_sig);
    size_t dummy_roots = 0u;
    size_t needed_roots = 0u;
    uint32_t top_size = 0u;
    uint32_t top_align = 1u;
    /* 先校验类型与双空间契约静态可拷贝性（不解引用 src_val），再校验 src_val 活动指针归属与所需临时根槽数 */
    YkStatus tst = prevalidate_cross_space_copy_text(src_space, dst_space, type_sig, sig_len, NULL, 0u, &dummy_roots, &top_size, &top_align);
    if (tst != YK_OK) {
        return tst;
    }
    YkStatus vst = prevalidate_cross_space_copy_text(src_space, dst_space, type_sig, sig_len, src_val, 0u, &needed_roots, &top_size, &top_align);
    if (vst != YK_OK) {
        return vst;
    }
    if (top_size == 0u) {
        return YK_OK;
    }

    size_t stage_bytes = (size_t)top_size;
    size_t roots_bytes = needed_roots * sizeof(void*);
    void* heap_combo = NULL;
    _Alignas(16) uint8_t stack_stage[256];
    void* stack_roots[16];
    uint8_t* staging = stack_stage;
    void** root_slots = stack_roots;
    if (stage_bytes > sizeof(stack_stage) || needed_roots > 16u || top_align > 16u) {
        size_t al = top_align > 16u ? (size_t)top_align : 16u;
        size_t stage_padded = align_up_abi(stage_bytes + (al - 1u), sizeof(void*));
        heap_combo = calloc(1u, stage_padded + roots_bytes);
        if (heap_combo == NULL) {
            set_dual_space_error(src_space, dst_space, "out of memory staging cross-space value copy");
            return YK_ERR_OOM;
        }
        uintptr_t addr = ((uintptr_t)heap_combo + (uintptr_t)(al - 1u)) & ~(uintptr_t)(al - 1u);
        staging = (uint8_t*)addr;
        root_slots = (needed_roots > 0u) ? (void**)((uint8_t*)heap_combo + stage_padded) : NULL;
    } else {
        memset(stack_stage, 0, stage_bytes);
        if (needed_roots > 0u) {
            memset(stack_roots, 0, roots_bytes);
        }
    }

    YkUnwindEntry entry;
    unwind_init_entry(dst_space, &entry);
    entry.temp_alloc = heap_combo;
    dst_space->exec.unwind_top = &entry;
    ykrt_space_enter(dst_space);

    if (setjmp(entry.buf) != 0) {
        unwind_restore_entry(dst_space, &entry);
        return YK_ERR_PANIC;
    }

    YkFrame copy_frame;
    memset(&copy_frame, 0, sizeof(copy_frame));
    copy_frame.fn = &g_yk_copy_value_frame_info;
    copy_frame.nroots = (uint32_t)needed_roots;
    copy_frame.roots = (needed_roots > 0u) ? root_slots : NULL;
    copy_frame.prev = dst_space->exec.top_frame;
    dst_space->exec.top_frame = &copy_frame;

    YkCrossCopyExecCtx exec_ctx = {src_space, dst_space, root_slots, needed_roots, 0u};
    YkStatus cst = execute_cross_space_copy_text(&exec_ctx, type_sig, src_val, staging);

    dst_space->exec.top_frame = copy_frame.prev;
    ykrt_space_leave(dst_space);
    dst_space->exec.unwind_top = entry.prev;

    if (cst == YK_OK) {
        memcpy(dst_val, staging, stage_bytes);
    }
    free(heap_combo);
    return cst;
}

static const YkFuncInfo g_yk_host_closure_alloc_frame_info = {"<yk_closure_from_host>", "<host>"};

static void ykrt_host_closure_entry(YkSpace* space, void* env_ptr, void* vm_ctx, const void* args, void* ret) {
    (void)vm_ctx;
    YkHostClosureEnv* env = (YkHostClosureEnv*)env_ptr;
    if (space == NULL || env == NULL || env->fn == NULL) {
        yk_panic(space, "invalid host closure invocation");
    }
    /* 回调可能注销最后一个持有者并触发 GC，返回前不能析构捕获上下文 */
    static const YkFuncInfo info = {"<host_closure>", "<host>"};
    YkFrame frame = {NULL, &info, 1, 1u, &env_ptr, 0u, 0u, NULL};
    yk_frame_push(space, &frame);
    const void* const* caps = (env->captured_ref_count > 0u) ? (const void* const*)env->captured_refs : NULL;
    ++space->exec.native_depth;
    env->fn(space, env->user_data, caps, env->captured_ref_count, (void*)args, ret);
    if (space->exec.native_depth > 0u) {
        --space->exec.native_depth;
    }
    const char* ret_sig = NULL;
    size_t ret_len = 0u;
    if (env->owned_type_sig != NULL && ykrt_is_valid_fn_type_sig(env->owned_type_sig, strlen(env->owned_type_sig), &ret_sig, &ret_len)) {
        char err_buf[512];
        if (ykrt_check_native_return(space, NULL, "<host_closure>", ret_sig, ret_len, ret, err_buf, sizeof(err_buf)) != YK_OK) {
            yk_frame_pop(space, &frame);
            yk_panic(space, err_buf);
        }
    }
    yk_frame_pop(space, &frame);
}

YkStatus yk_closure_from_host(YkSpace* space, const YkHostFuncSig* sig, YkHostClosureFn fn, void* user_data, YkHostCleanupFn cleanup, uint32_t captured_ref_count, void* const* captured_refs, YkClosure** out_closure) {
    if (out_closure != NULL) {
        *out_closure = NULL;
    }
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (sig == NULL || fn == NULL || out_closure == NULL) {
        ykrt_space_set_error(space, "invalid arguments for yk_closure_from_host");
        return YK_ERR_INVALID_ARG;
    }
    if (sig->is_val != 0u || sig->return_type == NULL || sig->return_type[0] == '\0' || sig->param_count > 65535u || (sig->param_count > 0u && sig->param_types == NULL)) {
        ykrt_space_set_error(space, "invalid YkHostFuncSig for yk_closure_from_host");
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t pi = 0u; pi < sig->param_count; ++pi) {
        if (sig->param_types[pi] == NULL || sig->param_types[pi][0] == '\0') {
            ykrt_space_format_error(space, "empty parameter #%u type signature in yk_closure_from_host", (unsigned)pi);
            return YK_ERR_INVALID_ARG;
        }
    }
    /* 宿主闭包由脚本调用：参数脚本流向宿主，返回值宿主流向脚本 */
    if (ykrt_admit_func_sig(space, "yk_closure_from_host", sig->param_count, sig->param_types, sig->return_type, 0) != YK_OK) {
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t pi = 0u; pi < sig->param_count; ++pi) {
        YkSigAbiLayout playout;
        if (!ykrt_resolve_sig_abi_layout(space, NULL, 0u, NULL, sig->param_types[pi], strlen(sig->param_types[pi]), 0u, &playout)) {
            ykrt_space_format_error(space, "cannot resolve parameter #%u type '%s' in yk_closure_from_host", (unsigned)pi, sig->param_types[pi]);
            return YK_ERR_INVALID_ARG;
        }
        YkStatus pvst = ykrt_host_types_check_value_sig(space, NULL, "host closure", "<closure>", sig->param_types[pi], strlen(sig->param_types[pi]));
        if (pvst != YK_OK) {
            return pvst;
        }
    }
    {
        YkSigAbiLayout rlayout;
        if (!ykrt_resolve_sig_abi_layout(space, NULL, 0u, NULL, sig->return_type, strlen(sig->return_type), 0u, &rlayout)) {
            ykrt_space_format_error(space, "cannot resolve return type '%s' in yk_closure_from_host", sig->return_type);
            return YK_ERR_INVALID_ARG;
        }
        YkStatus rvst = ykrt_host_types_check_value_sig(space, NULL, "host closure", "<closure>", sig->return_type, strlen(sig->return_type));
        if (rvst != YK_OK) {
            return rvst;
        }
    }
    if (captured_ref_count > 65535u || (captured_ref_count > 0u && captured_refs == NULL)) {
        ykrt_space_set_error(space, "invalid captured_refs array in yk_closure_from_host");
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t ci = 0u; ci < captured_ref_count; ++ci) {
        if (captured_refs[ci] != NULL && !ykrt_gc_owns_object(space, captured_refs[ci])) {
            ykrt_space_format_error(space, "captured reference #%u in yk_closure_from_host does not belong to this space", (unsigned)ci);
            return YK_ERR_INVALID_ARG;
        }
    }
    if (cleanup != NULL && !ykrt_gc_reserve_host_cleanup(space)) {
        ykrt_space_set_error(space, "out of memory reserving host closure cleanup slot");
        return YK_ERR_OOM;
    }
    char* owned_sig = ykrt_format_canonical_fn_sig(sig);
    if (owned_sig == NULL) {
        ykrt_space_set_error(space, "invalid YkHostFuncSig for yk_closure_from_host");
        return YK_ERR_INVALID_ARG;
    }

    uint32_t root_count = captured_ref_count + 1u;
    void* stack_roots[17];
    void** root_slots = stack_roots;
    void* heap_roots = NULL;
    if (root_count > 17u) {
        heap_roots = calloc(root_count, sizeof(void*));
        if (heap_roots == NULL) {
            free(owned_sig);
            ykrt_space_set_error(space, "out of memory rooting host closure captures");
            return YK_ERR_OOM;
        }
        root_slots = (void**)heap_roots;
    } else {
        memset(stack_roots, 0, sizeof(void*) * (size_t)root_count);
    }
    for (uint32_t ci = 0u; ci < captured_ref_count; ++ci) {
        root_slots[ci] = captured_refs[ci];
    }

    YkFrame tmp_frame;
    memset(&tmp_frame, 0, sizeof(tmp_frame));
    tmp_frame.fn = &g_yk_host_closure_alloc_frame_info;
    tmp_frame.nroots = root_count;
    tmp_frame.roots = root_slots;
    tmp_frame.prev = space->exec.top_frame;
    space->exec.top_frame = &tmp_frame;

    size_t extra_refs = (captured_ref_count > 1u) ? (size_t)(captured_ref_count - 1u) : 0u;
    size_t env_bytes = sizeof(YkHostClosureEnv) + (extra_refs * sizeof(void*));
    YkHostClosureEnv* env = (YkHostClosureEnv*)yk_alloc(space, &g_yk_host_closure_env_type_desc, env_bytes);
    root_slots[captured_ref_count] = env;
    env->fn = fn;
    env->user_data = user_data;
    env->cleanup = cleanup;
    env->owned_type_sig = owned_sig;
    env->captured_ref_count = captured_ref_count;
    for (uint32_t ci = 0u; ci < captured_ref_count; ++ci) {
        env->captured_refs[ci] = root_slots[ci];
    }

    YkClosure* closure = yk_closure_new(space, ykrt_host_closure_entry, env, sig->param_count, env->owned_type_sig);

    space->exec.top_frame = tmp_frame.prev;
    free(heap_roots);
    *out_closure = closure;
    return YK_OK;
}

/* ---- M6.4：安全点字节码热替换跨模块契约叠加校验、AOT 导入重绑与存量对象分派迁移 ---- */

void ykrt_space_set_hot_swap_overlay(YkSpace* space, const YkHotSwapOverlayOps* overlay) {
    if (space != NULL) {
        space->hot_swap_overlay = overlay;
    }
}

static int find_committed_proven_body_override(const YkSpace* space, const char* importer_name, const char* provider_name, const char* body_key, uint64_t* out_hash) {
    if (space == NULL || importer_name == NULL || provider_name == NULL || body_key == NULL || space->proven_body_overrides == NULL) {
        return 0;
    }
    for (uint32_t i = 0u; i < space->proven_body_override_count; ++i) {
        const YkProvenBodyOverride* ov = &space->proven_body_overrides[i];
        if (ov->importer_module != NULL && ov->provider_module != NULL && ov->body_key != NULL && strcmp(ov->importer_module, importer_name) == 0 && strcmp(ov->provider_module, provider_name) == 0 && strcmp(ov->body_key, body_key) == 0) {
            if (out_hash != NULL) {
                *out_hash = ov->effective_hash;
            }
            return 1;
        }
    }
    return 0;
}

YkStatus ykrt_space_verify_type_contract_overlay(YkSpace* space, const char* importer_name, const char* target_module, const char* type_key, uint64_t expected_hash, const YkHotSwapOverlayOps* overlay) {
    if (space == NULL || target_module == NULL || type_key == NULL) {
        return YK_ERR_BAD_MODULE;
    }
    if (overlay != NULL && overlay->has_patched_module != NULL && overlay->has_patched_module(overlay->ctx, target_module)) {
        uint64_t actual_hash = 0u;
        if (overlay->find_type_contract == NULL || !overlay->find_type_contract(overlay->ctx, target_module, type_key, &actual_hash)) {
            ykrt_space_format_error(space, "exported type contract '%s' not found in module '%s' required by '%s'", type_key, target_module, importer_name != NULL ? importer_name : "<module>");
            return YK_ERR_BAD_MODULE;
        }
        if (actual_hash != expected_hash) {
            ykrt_space_format_error(space, "type layout fingerprint mismatch for '%s' in module '%s' required by '%s'", type_key, target_module, importer_name != NULL ? importer_name : "<module>");
            return YK_ERR_BAD_MODULE;
        }
        return YK_OK;
    }
    return ykrt_space_verify_type_contract(space, importer_name, target_module, type_key, expected_hash, 0);
}

YkStatus ykrt_space_verify_body_contract_overlay(YkSpace* space, const char* importer_name, int importer_is_patched, const char* target_module, const char* body_key, uint64_t static_expected_hash, const YkHotSwapOverlayOps* overlay,
                                                 const YkProvenBodyTransition* transitions, size_t transition_count) {
    if (space == NULL || importer_name == NULL || target_module == NULL || body_key == NULL) {
        return YK_ERR_BAD_MODULE;
    }
    uint64_t eff_expected = static_expected_hash;
    if (!importer_is_patched) {
        (void)find_committed_proven_body_override(space, importer_name, target_module, body_key, &eff_expected);
    }

    int has_old = 0;
    uint64_t actual_old_hash = 0u;
    uint64_t actual_new_hash = 0u;
    if (overlay != NULL && overlay->has_patched_module != NULL && overlay->has_patched_module(overlay->ctx, target_module)) {
        if (overlay->find_body_contract == NULL || !overlay->find_body_contract(overlay->ctx, target_module, body_key, &has_old, &actual_old_hash, &actual_new_hash)) {
            ykrt_space_format_error(space, "exported body contract '%s' not found in module '%s' required by '%s'", body_key, target_module, importer_name);
            return YK_ERR_BAD_MODULE;
        }
    } else {
        const YkModuleDesc* aot_desc = ykrt_find_loaded_aot_module(space, target_module);
        if (aot_desc != NULL) {
            int found = 0;
            for (uint32_t i = 0u; i < aot_desc->export_body_contract_count; ++i) {
                const YkContractEntryDesc* e = &aot_desc->export_body_contracts[i];
                if (e->key != NULL && strcmp(e->key, body_key) == 0) {
                    actual_new_hash = e->hash;
                    found = 1;
                    break;
                }
            }
            if (!found) {
                ykrt_space_format_error(space, "exported body contract '%s' not found in module '%s' required by '%s'", body_key, target_module, importer_name);
                return YK_ERR_BAD_MODULE;
            }
            has_old = 1;
            actual_old_hash = actual_new_hash;
        } else if (g_vm_registered && g_vm_hooks.find_body_contract != NULL && space->vm_state != NULL && g_vm_hooks.has_module != NULL && g_vm_hooks.has_module(space->vm_state, target_module)) {
            if (!g_vm_hooks.find_body_contract(space->vm_state, target_module, body_key, &actual_new_hash)) {
                ykrt_space_format_error(space, "exported body contract '%s' not found in module '%s' required by '%s'", body_key, target_module, importer_name);
                return YK_ERR_BAD_MODULE;
            }
            has_old = 1;
            actual_old_hash = actual_new_hash;
        } else {
            ykrt_space_format_error(space, "missing dependency module '%s' required by '%s'", target_module, importer_name);
            return YK_ERR_NOT_FOUND;
        }
    }

    if (actual_new_hash == eff_expected) {
        return YK_OK;
    }
    if (transitions != NULL && transition_count > 0u) {
        for (size_t ti = 0u; ti < transition_count; ++ti) {
            const YkProvenBodyTransition* tr = &transitions[ti];
            if (tr->importer_module != NULL && tr->provider_module != NULL && tr->body_key != NULL && strcmp(tr->importer_module, importer_name) == 0 && strcmp(tr->provider_module, target_module) == 0 &&
                strcmp(tr->body_key, body_key) == 0 && tr->expected_old_hash == eff_expected && (!has_old || actual_old_hash == tr->expected_old_hash) && tr->proven_new_hash == actual_new_hash) {
                return YK_OK;
            }
        }
    }
    ykrt_space_format_error(space, "inlined/specialized body fingerprint mismatch for '%s' in module '%s' required by '%s'", body_key, target_module, importer_name);
    return YK_ERR_BAD_MODULE;
}

YkStatus ykrt_space_resolve_import_func_overlay(YkSpace* space, const char* importer_name, const char* target_module, const char* symbol_key, uint64_t expected_sig_hash, const YkHotSwapOverlayOps* overlay, int* out_is_aot,
                                                YkAotFuncFn* out_aot_frame_entry, void** out_aot_native_entry, uint32_t* out_aot_inst_id, void** out_vm_module, uint32_t* out_vm_func_idx) {
    if (space == NULL || target_module == NULL || symbol_key == NULL) {
        return YK_ERR_BAD_MODULE;
    }
    if (overlay != NULL && overlay->has_patched_module != NULL && overlay->has_patched_module(overlay->ctx, target_module)) {
        uint64_t actual_hash = 0u;
        void* vm_mod = NULL;
        uint32_t vm_fidx = 0u;
        if (overlay->find_export_func == NULL || !overlay->find_export_func(overlay->ctx, target_module, symbol_key, &actual_hash, &vm_mod, &vm_fidx)) {
            ykrt_space_format_error(space, "exported function '%s' not found in module '%s' required by '%s'", symbol_key, target_module, importer_name != NULL ? importer_name : "<module>");
            return YK_ERR_BAD_MODULE;
        }
        if (expected_sig_hash != 0u && actual_hash != expected_sig_hash) {
            ykrt_space_format_error(space, "contract fingerprint mismatch for function '%s' in module '%s' required by '%s'", symbol_key, target_module, importer_name != NULL ? importer_name : "<module>");
            return YK_ERR_BAD_MODULE;
        }
        if (out_is_aot != NULL) {
            *out_is_aot = 0;
        }
        if (out_aot_frame_entry != NULL) {
            *out_aot_frame_entry = NULL;
        }
        if (out_aot_native_entry != NULL) {
            *out_aot_native_entry = NULL;
        }
        if (out_aot_inst_id != NULL) {
            *out_aot_inst_id = 0u;
        }
        if (out_vm_module != NULL) {
            *out_vm_module = vm_mod;
        }
        if (out_vm_func_idx != NULL) {
            *out_vm_func_idx = vm_fidx;
        }
        return YK_OK;
    }
    return ykrt_space_resolve_import_func(space, importer_name, target_module, symbol_key, expected_sig_hash, 0, out_is_aot, out_aot_frame_entry, out_aot_native_entry, out_aot_inst_id, out_vm_module, out_vm_func_idx);
}

YkStatus ykrt_space_verify_aot_importers_for_hot_swap(YkSpace* space, const YkHotSwapOverlayOps* overlay, const YkProvenBodyTransition* transitions, size_t transition_count) {
    if (space == NULL) {
        return YK_OK;
    }
    for (uint32_t si = 0u; si < space->aot_active_count; ++si) {
        const YkModuleDesc* desc = space->aot_active[si]->desc;
        for (uint32_t ci = 0u; ci < desc->import_type_contract_count; ++ci) {
            const YkContractEntryDesc* c = &desc->import_type_contracts[ci];
            YkStatus cst = ykrt_space_verify_type_contract_overlay(space, desc->name, c->module_name, c->key, c->hash, overlay);
            if (cst != YK_OK) {
                return cst;
            }
        }
        for (uint32_t bi = 0u; bi < desc->import_body_contract_count; ++bi) {
            const YkContractEntryDesc* c = &desc->import_body_contracts[bi];
            YkStatus bst = ykrt_space_verify_body_contract_overlay(space, desc->name, 0, c->module_name, c->key, c->hash, overlay, transitions, transition_count);
            if (bst != YK_OK) {
                return bst;
            }
        }
        for (uint32_t ii = 0u; ii < desc->import_func_count; ++ii) {
            const YkImportFuncDesc* imp = &desc->import_funcs[ii];
            int is_aot = 0;
            YkStatus ist = ykrt_space_resolve_import_func_overlay(space, desc->name, imp->module_name, imp->symbol_key, imp->sig_hash, overlay, &is_aot, NULL, NULL, NULL, NULL, NULL);
            if (ist != YK_OK) {
                return ist;
            }
            if (!is_aot && imp->vm_thunk == NULL) {
                ykrt_space_format_error(space, "missing native-to-VM thunk for import '%s' in AOT module '%s'", imp->symbol_key, desc->name);
                return YK_ERR_BAD_MODULE;
            }
        }
    }
    return YK_OK;
}

void ykrt_space_discard_proven_body_overrides(YkSpace* space) {
    if (space == NULL || space->pending_body_overrides == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < space->pending_body_override_count; ++i) {
        free(space->pending_body_overrides[i].importer_module);
        free(space->pending_body_overrides[i].provider_module);
        free(space->pending_body_overrides[i].body_key);
    }
    free(space->pending_body_overrides);
    space->pending_body_overrides = NULL;
    space->pending_body_override_count = 0u;
}

int ykrt_space_prepare_proven_body_overrides(YkSpace* space, const YkProvenBodyTransition* transitions, size_t transition_count) {
    if (space == NULL) {
        return 0;
    }
    ykrt_space_discard_proven_body_overrides(space);
    if (transition_count == 0u || transitions == NULL) {
        return 1;
    }
    if (transition_count > (size_t)UINT32_MAX || (size_t)space->proven_body_override_count > ((size_t)UINT32_MAX - transition_count)) {
        return 0;
    }
    uint32_t need_cap = space->proven_body_override_count + (uint32_t)transition_count;
    if (need_cap > space->proven_body_override_cap) {
        uint32_t new_cap = (space->proven_body_override_cap == 0u) ? 8u : space->proven_body_override_cap;
        while (new_cap < need_cap) {
            if (new_cap > (UINT32_MAX / 2u)) {
                new_cap = need_cap;
                break;
            }
            new_cap *= 2u;
        }
        YkProvenBodyOverride* grown = (YkProvenBodyOverride*)realloc(space->proven_body_overrides, sizeof(YkProvenBodyOverride) * (size_t)new_cap);
        if (grown == NULL) {
            return 0;
        }
        space->proven_body_overrides = grown;
        space->proven_body_override_cap = new_cap;
    }
    YkProvenBodyOverride* pending = (YkProvenBodyOverride*)calloc(transition_count, sizeof(YkProvenBodyOverride));
    if (pending == NULL) {
        return 0;
    }
    space->pending_body_overrides = pending;
    space->pending_body_override_count = (uint32_t)transition_count;
    for (size_t i = 0u; i < transition_count; ++i) {
        pending[i].importer_module = dup_cstr(transitions[i].importer_module);
        pending[i].provider_module = dup_cstr(transitions[i].provider_module);
        pending[i].body_key = dup_cstr(transitions[i].body_key);
        pending[i].effective_hash = transitions[i].proven_new_hash;
        if (pending[i].importer_module == NULL || pending[i].provider_module == NULL || pending[i].body_key == NULL) {
            ykrt_space_discard_proven_body_overrides(space);
            return 0;
        }
    }
    return 1;
}

void ykrt_space_commit_proven_body_overrides(YkSpace* space, const YkHotSwapOverlayOps* overlay) {
    if (space == NULL) {
        return;
    }
    if (space->proven_body_overrides != NULL && overlay != NULL && overlay->has_patched_module != NULL) {
        uint32_t dst = 0u;
        for (uint32_t i = 0u; i < space->proven_body_override_count; ++i) {
            if (space->proven_body_overrides[i].importer_module != NULL && overlay->has_patched_module(overlay->ctx, space->proven_body_overrides[i].importer_module)) {
                free(space->proven_body_overrides[i].importer_module);
                free(space->proven_body_overrides[i].provider_module);
                free(space->proven_body_overrides[i].body_key);
            } else {
                if (dst != i) {
                    space->proven_body_overrides[dst] = space->proven_body_overrides[i];
                }
                ++dst;
            }
        }
        space->proven_body_override_count = dst;
    }
    for (uint32_t pi = 0u; pi < space->pending_body_override_count; ++pi) {
        YkProvenBodyOverride* cand = &space->pending_body_overrides[pi];
        int merged = 0;
        for (uint32_t ei = 0u; ei < space->proven_body_override_count; ++ei) {
            YkProvenBodyOverride* cur = &space->proven_body_overrides[ei];
            if (strcmp(cur->importer_module, cand->importer_module) == 0 && strcmp(cur->provider_module, cand->provider_module) == 0 && strcmp(cur->body_key, cand->body_key) == 0) {
                cur->effective_hash = cand->effective_hash;
                free(cand->importer_module);
                free(cand->provider_module);
                free(cand->body_key);
                memset(cand, 0, sizeof(*cand));
                merged = 1;
                break;
            }
        }
        if (!merged && space->proven_body_override_count < space->proven_body_override_cap) {
            space->proven_body_overrides[space->proven_body_override_count++] = *cand;
            memset(cand, 0, sizeof(*cand));
        }
    }
    ykrt_space_discard_proven_body_overrides(space);
}

void ykrt_space_rebind_aot_vm_imports(YkSpace* space) {
    if (space == NULL || !g_vm_registered || g_vm_hooks.find_export_func == NULL || space->vm_state == NULL) {
        return;
    }
    for (uint32_t si = 0u; si < space->aot_active_count; ++si) {
        YkAotModuleInstance* ms = space->aot_active[si];
        if (ms->import_vm_targets == NULL || ms->desc->import_funcs == NULL) {
            continue;
        }
        for (uint32_t ii = 0u; ii < ms->desc->import_func_count; ++ii) {
            const YkImportFuncDesc* imp = &ms->desc->import_funcs[ii];
            if (imp->module_name == NULL || ykrt_find_loaded_aot_module(space, imp->module_name) != NULL) {
                continue;
            }
            void* vm_mod = NULL;
            uint32_t vm_fidx = 0u;
            if (g_vm_hooks.find_export_func(space->vm_state, imp->module_name, imp->symbol_key, NULL, &vm_mod, &vm_fidx)) {
                ms->import_vm_targets[ii].vm_module = vm_mod;
                ms->import_vm_targets[ii].vm_func_idx = vm_fidx;
            }
        }
    }
}

YkStatus ykrt_space_run_protected(YkSpace* space, YkStatus (*fn)(YkSpace* space, void* ctx), void* ctx) {
    if (space == NULL || fn == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YkUnwindEntry entry;
    unwind_init_entry(space, &entry);
    space->exec.unwind_top = &entry;
    ykrt_space_enter(space);

    if (setjmp(entry.buf) != 0) {
        unwind_restore_entry(space, &entry);
        return YK_ERR_PANIC;
    }

    YkStatus st = fn(space, ctx);

    ykrt_space_leave(space);
    space->exec.unwind_top = entry.prev;
    if (entry.temp_alloc != NULL) {
        free(entry.temp_alloc);
        entry.temp_alloc = NULL;
    }
    return st;
}

YkStatus ykrt_space_hot_replace_modules_proven(YkSpace* space, const YkBytecodePatch* patches, size_t patch_count, const YkProvenBodyTransition* transitions, size_t transition_count) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (patches == NULL || patch_count == 0u) {
        ykrt_space_set_error(space, "hot-replace requires at least one bytecode patch");
        return YK_ERR_INVALID_ARG;
    }
    for (size_t i = 0u; i < patch_count; ++i) {
        if (patches[i].data == NULL || patches[i].size == 0u) {
            ykrt_space_format_error(space, "bytecode patch #%zu is empty", i);
            return YK_ERR_INVALID_ARG;
        }
    }
    if (transition_count > 0u && transitions == NULL) {
        ykrt_space_set_error(space, "invalid null transitions pointer with non-zero transition_count");
        return YK_ERR_INVALID_ARG;
    }
    for (size_t ti = 0u; ti < transition_count; ++ti) {
        if (transitions[ti].importer_module == NULL || transitions[ti].importer_module[0] == '\0' || transitions[ti].provider_module == NULL || transitions[ti].provider_module[0] == '\0' || transitions[ti].body_key == NULL ||
            transitions[ti].body_key[0] == '\0') {
            ykrt_space_format_error(space, "invalid empty module or body key in proven body transition #%zu", ti);
            return YK_ERR_INVALID_ARG;
        }
    }

    if (space->exec.enter_depth != 0u || space->exec.native_depth != 0u || ykrt_space_has_active_frames(space) || space->exec.active_callbacks != NULL || space->exec.unwind_top != NULL) {
        ykrt_space_set_error(space, "hot-replace requires a quiescent safe point with no active frames or callbacks");
        return YK_ERR_DENIED;
    }
    if (!g_vm_registered || g_vm_hooks.hot_replace_modules == NULL) {
        ykrt_space_set_error(space, "bytecode VM is not installed");
        return YK_ERR_BAD_BYTECODE;
    }
    YkStatus st = g_vm_hooks.hot_replace_modules(space, space->vm_state, patches, patch_count, transitions, transition_count);
    if (st == YK_OK) {
        ++space->hot_swap_generation;
    }
    return st;
}

uint64_t ykrt_space_hot_swap_generation(const YkSpace* space) {
    return (space != NULL) ? space->hot_swap_generation : 0u;
}

YkStatus yk_space_hot_replace_modules(YkSpace* space, const YkBytecodePatch* patches, size_t patch_count) {
    return ykrt_space_hot_replace_modules_proven(space, patches, patch_count, NULL, 0u);
}

YkStatus yk_space_hot_replace_module(YkSpace* space, const uint8_t* data, size_t size) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (data == NULL || size == 0u) {
        ykrt_space_set_error(space, "bytecode patch is empty");
        return YK_ERR_INVALID_ARG;
    }
    YkBytecodePatch patch = {data, size};
    return ykrt_space_hot_replace_modules_proven(space, &patch, 1u, NULL, 0u);
}

void ykrt_space_debug_version_stats(const YkSpace* space, uint32_t* out_active_aot, uint32_t* out_retired_aot, uint32_t* out_retired_vm) {
    *out_active_aot = (space != NULL) ? space->aot_active_count : 0u;
    *out_retired_aot = ykrt_aot_instance_retired_count(space);
    *out_retired_vm = (space != NULL && g_vm_registered && g_vm_hooks.retired_version_count != NULL && space->vm_state != NULL) ? g_vm_hooks.retired_version_count(space->vm_state) : 0u;
}
