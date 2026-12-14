#include "core/space_internal.h"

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

void ykrt_scan_vm_roots(YkSpace* space, YkRootVisitFn visitor, void* ctx) {
    if (space != NULL && g_vm_registered && g_vm_hooks.scan_vm_roots != NULL && space->vm_state != NULL && visitor != NULL) {
        g_vm_hooks.scan_vm_roots(space->vm_state, visitor, ctx);
    }
}

void ykrt_call_vm_vmethod(YkSpace* space, void* vm_module, uint32_t vm_func_idx, void* args, void* ret) {
    if (space == NULL || vm_module == NULL || !g_vm_registered || g_vm_hooks.call_vm_vmethod == NULL || space->vm_state == NULL) {
        yk_panic(space, "missing virtual dispatch target");
    }
    g_vm_hooks.call_vm_vmethod(space, space->vm_state, vm_module, vm_func_idx, args, ret);
}

int ykrt_space_has_active_frames(const YkSpace* space) {
    return (space != NULL && space->top_frame != NULL) ? 1 : 0;
}

static void* get_vm_watermark(YkSpace* space) {
    if (g_vm_registered && g_vm_hooks.get_frame_watermark != NULL && space->vm_state != NULL) {
        return g_vm_hooks.get_frame_watermark(space->vm_state);
    }
    return NULL;
}

static void restore_vm_watermark(YkSpace* space, void* wm) {
    if (g_vm_registered && g_vm_hooks.restore_frame_watermark != NULL && space->vm_state != NULL) {
        g_vm_hooks.restore_frame_watermark(space->vm_state, wm);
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

void yk_space_destroy(YkSpace* space) {
    if (space == NULL) {
        return;
    }
    /* 先销毁 GC 堆（此时全部 VM/AOT 类型描述符仍然有效），再释放 VM 模块，最后归还 .ykn 映像引用 */
    ykrt_gc_destroy_space(space);
    if (g_vm_registered && g_vm_hooks.destroy_space != NULL && space->vm_state != NULL) {
        g_vm_hooks.destroy_space(space->vm_state);
        space->vm_state = NULL;
    }
    if (space->modules != NULL) {
        for (uint32_t i = 0; i < space->module_cap; ++i) {
            free(space->modules[i].globals_alloc != NULL ? space->modules[i].globals_alloc : space->modules[i].globals);
            free(space->modules[i].natives);
            free(space->modules[i].externals);
            free(space->modules[i].imports);
            free(space->modules[i].import_vm_targets);
            free(space->modules[i].singletons);
            if (space->modules[i].image != NULL) {
                ykrt_image_release(space->modules[i].image);
            }
        }
        free(space->modules);
    }
    free(space->singleton_init_stack);
    space->singleton_init_stack = NULL;
    space->singleton_init_len = 0u;
    space->singleton_init_cap = 0u;
    if (space->natives != NULL) {
        for (uint32_t i = 0; i < space->native_count; ++i) {
            free(space->natives[i].name);
        }
        free(space->natives);
    }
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
    free(space);
}

void ykrt_space_enter(YkSpace* space) {
    if (space == NULL) {
        yk_panic(NULL, "cannot enter NULL space");
    }
    long tid = (long)GetCurrentThreadId();
    long prev = InterlockedCompareExchange(&space->owner_thread_id, tid, 0L);
    if (prev != 0L && prev != tid) {
        yk_panic(NULL, "space cannot be entered concurrently by multiple threads");
    }
    if (space->enter_depth == 0u) {
        ULONG_PTR low_limit = 0;
        ULONG_PTR high_limit = 0;
        GetCurrentThreadStackLimits(&low_limit, &high_limit);
        space->stack_low_limit = (uintptr_t)low_limit;
        space->stack_high_limit = (uintptr_t)high_limit;
    }
    ++space->enter_depth;
}

void ykrt_space_leave(YkSpace* space) {
    if (space == NULL || space->enter_depth == 0) {
        return;
    }
    --space->enter_depth;
    if (space->enter_depth == 0) {
        space->stack_low_limit = 0u;
        space->stack_high_limit = 0u;
        InterlockedExchange(&space->owner_thread_id, 0L);
    }
}

void yk_space_set_external_enabled(YkSpace* space, int enabled) {
    if (space != NULL) {
        space->external_enabled = (enabled != 0) ? 1 : 0;
    }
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
    if (space == NULL || dir_utf8 == NULL || dir_utf8[0] == '\0') {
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

void yk_space_set_panic_hook(YkSpace* space, YkPanicHookFn hook, void* user_data) {
    if (space == NULL) {
        return;
    }
    space->panic_hook = hook;
    space->panic_hook_user_data = user_data;
}

void yk_space_set_vm_max_frames(YkSpace* space, uint32_t max_frames) {
    if (space == NULL) {
        return;
    }
    space->vm_max_frames = (max_frames == 0u) ? YKRT_DEFAULT_VM_MAX_FRAMES : max_frames;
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

YkStatus yk_space_register_native(YkSpace* space, const char* name, YkNativeFn fn) {
    if (space == NULL || name == NULL || name[0] == '\0' || fn == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0; i < space->native_count; ++i) {
        if (strcmp(space->natives[i].name, name) == 0) {
            space->natives[i].fn = fn;
            return YK_OK;
        }
    }
    if (space->native_count >= space->native_cap) {
        uint32_t new_cap = (space->native_cap == 0) ? 16u : (space->native_cap * 2u);
        YkNativeEntry* grown = (YkNativeEntry*)realloc(space->natives, sizeof(YkNativeEntry) * new_cap);
        if (grown == NULL) {
            ykrt_space_format_error(space, "out of memory registering native '%s'", name);
            return YK_ERR_OOM;
        }
        space->natives = grown;
        space->native_cap = new_cap;
    }
    size_t nlen = strlen(name);
    char* copy = (char*)malloc(nlen + 1u);
    if (copy == NULL) {
        return YK_ERR_OOM;
    }
    memcpy(copy, name, nlen + 1u);
    space->natives[space->native_count].name = copy;
    space->natives[space->native_count].fn = fn;
    ++space->native_count;
    return YK_OK;
}

YkNativeFn yk_space_resolve_native(YkSpace* space, const char* name) {
    if (space == NULL || name == NULL) {
        return NULL;
    }
    for (uint32_t i = 0; i < space->native_count; ++i) {
        if (strcmp(space->natives[i].name, name) == 0) {
            return space->natives[i].fn;
        }
    }
    return NULL;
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

/* 判断给定函数是否为 std 自带叶子级 C11 运行时原语（无宿主帧或回调，允许 panic 正常展开）。 */
static int is_std_internal_native(YkNativeFn fn) {
    static const YkNativeFn k_std_natives[] = {
        std_native_print,           std_native_println,        std_native_str_byte_at,     std_native_raw_decode_utf8,    std_native_raw_copy_str_bytes, std_native_str_cmp,         std_native_ffi_check_external,
        std_native_ffi_cstr_addr,   std_native_ffi_utf16_len,  std_native_ffi_write_utf16, std_native_ffi_raw_array_addr, std_native_ffi_read_cstr,      std_native_ffi_read_cstr_n, std_native_ffi_read_wstr,
        std_native_ffi_read_wstr_n, std_native_ffi_read_bytes, std_native_ffi_write_bytes,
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
    YkStatus st = yk_space_register_native(space, "yk.print", std_native_print);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.println", std_native_println);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.str_byte_at", std_native_str_byte_at);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.raw_decode_utf8", std_native_raw_decode_utf8);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.raw_copy_str_bytes", std_native_raw_copy_str_bytes);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.str_cmp", std_native_str_cmp);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.ffi.check_external", std_native_ffi_check_external);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.ffi.cstr_addr", std_native_ffi_cstr_addr);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.ffi.utf16_len", std_native_ffi_utf16_len);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.ffi.write_utf16", std_native_ffi_write_utf16);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.ffi.raw_array_addr", std_native_ffi_raw_array_addr);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.ffi.read_cstr", std_native_ffi_read_cstr);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.ffi.read_cstr_n", std_native_ffi_read_cstr_n);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.ffi.read_wstr", std_native_ffi_read_wstr);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.ffi.read_wstr_n", std_native_ffi_read_wstr_n);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_register_native(space, "yk.ffi.read_bytes", std_native_ffi_read_bytes);
    if (st != YK_OK) {
        return st;
    }
    return yk_space_register_native(space, "yk.ffi.write_bytes", std_native_ffi_write_bytes);
}

static void unwind_restore_entry(YkSpace* space, const YkUnwindEntry* entry) {
    while (space->singleton_init_len > entry->singleton_init_watermark) {
        YkSingletonSlot* s = space->singleton_init_stack[--space->singleton_init_len];
        s->instance = NULL;
        s->state = YK_SINGLETON_FAILED;
    }
    space->top_frame = entry->frame_watermark;
    restore_vm_watermark(space, entry->vm_frame_watermark);
    while (space->enter_depth > entry->enter_depth) {
        ykrt_space_leave(space);
    }
    space->unwind_top = entry->prev;
}

static const YkExportFuncDesc* find_aot_func(const YkModuleDesc* desc, const char* func_name) {
    if (desc == NULL || desc->funcs == NULL || func_name == NULL) {
        return NULL;
    }
    for (uint32_t i = 0; i < desc->func_count; ++i) {
        if (strcmp(desc->funcs[i].name, func_name) == 0) {
            return &desc->funcs[i];
        }
    }
    return NULL;
}

static const YkModuleDesc* find_loaded_aot_module(const YkSpace* space, const char* module_name) {
    if (space == NULL || module_name == NULL) {
        return NULL;
    }
    for (uint32_t i = 0; i < space->module_cap; ++i) {
        if (space->modules[i].desc != NULL && strcmp(space->modules[i].desc->name, module_name) == 0) {
            return space->modules[i].desc;
        }
    }
    return NULL;
}

int ykrt_space_has_aot_module(const YkSpace* space, const char* module_name) {
    return (find_loaded_aot_module(space, module_name) != NULL) ? 1 : 0;
}

static int space_has_any_module(const YkSpace* space, const char* module_name) {
    if (find_loaded_aot_module(space, module_name) != NULL) {
        return 1;
    }
    if (g_vm_registered && g_vm_hooks.has_module != NULL && space->vm_state != NULL && g_vm_hooks.has_module(space->vm_state, module_name) != 0) {
        return 1;
    }
    return 0;
}

static YkStatus space_bind_loaded_image(YkSpace* space, YkLoadedImage* image, char* out_module_name, size_t out_name_cap) {
    const YkModuleDesc* desc = ykrt_image_desc(image);
    uint32_t slot = ykrt_image_slot_id(image);
    const char* module_name = (desc != NULL) ? desc->name : NULL;
    if (desc == NULL || module_name == NULL || slot == UINT32_MAX) {
        ykrt_image_release(image);
        ykrt_space_set_error(space, "invalid loaded module image");
        return YK_ERR_BAD_MODULE;
    }

    if (space_has_any_module(space, module_name)) {
        ykrt_space_format_error(space, "module '%s' is already loaded in space", module_name);
        ykrt_image_release(image);
        return YK_ERR_INVALID_ARG;
    }

    if (desc->external_count > 0u && !space->external_enabled) {
        ykrt_space_format_error(space, "module '%s' requires @External which is disabled in this space", module_name);
        ykrt_image_release(image);
        return YK_ERR_DENIED;
    }

    if (desc->dep_count > 0u && desc->dep_names != NULL) {
        for (uint32_t di = 0u; di < desc->dep_count; ++di) {
            const char* dep_name = desc->dep_names[di];
            if (dep_name == NULL || dep_name[0] == '\0') {
                continue;
            }
            if (!ykrt_space_has_module(space, dep_name)) {
                ykrt_space_format_error(space, "missing dependency module '%s' required by '%s'", dep_name, module_name);
                ykrt_image_release(image);
                return YK_ERR_NOT_FOUND;
            }
        }
    }

    if (desc->import_type_contract_count > 0u && desc->import_type_contracts != NULL) {
        for (uint32_t ci = 0u; ci < desc->import_type_contract_count; ++ci) {
            const YkContractEntryDesc* c = &desc->import_type_contracts[ci];
            YkStatus cst = ykrt_space_verify_type_contract(space, module_name, c->module_name, c->key, c->hash, 0);
            if (cst != YK_OK) {
                ykrt_image_release(image);
                return cst;
            }
        }
    }

    if (desc->import_body_contract_count > 0u && desc->import_body_contracts != NULL) {
        for (uint32_t bi = 0u; bi < desc->import_body_contract_count; ++bi) {
            const YkContractEntryDesc* c = &desc->import_body_contracts[bi];
            YkStatus bst = ykrt_space_verify_body_contract(space, module_name, c->module_name, c->key, c->hash, 0);
            if (bst != YK_OK) {
                ykrt_image_release(image);
                return bst;
            }
        }
    }

    void** imports = NULL;
    YkVmImportTarget* import_vm_targets = NULL;
    if (desc->import_func_count > 0u) {
        if (desc->import_funcs == NULL) {
            ykrt_space_format_error(space, "invalid module descriptor: missing import table for '%s'", module_name);
            ykrt_image_release(image);
            return YK_ERR_BAD_MODULE;
        }
        imports = (void**)calloc(desc->import_func_count, sizeof(void*));
        import_vm_targets = (YkVmImportTarget*)calloc(desc->import_func_count, sizeof(YkVmImportTarget));
        if (imports == NULL || import_vm_targets == NULL) {
            free(imports);
            free(import_vm_targets);
            ykrt_image_release(image);
            ykrt_space_format_error(space, "out of memory allocating import table for '%s'", module_name);
            return YK_ERR_OOM;
        }
        for (uint32_t ii = 0u; ii < desc->import_func_count; ++ii) {
            const YkImportFuncDesc* imp = &desc->import_funcs[ii];
            int is_aot = 0;
            YkAotFuncFn aot_frame = NULL;
            void* aot_native = NULL;
            void* vm_mod = NULL;
            uint32_t vm_fidx = 0u;
            YkStatus ist = ykrt_space_resolve_import_func(space, module_name, imp->module_name, imp->symbol_key, imp->sig_hash, 0, &is_aot, &aot_frame, &aot_native, &vm_mod, &vm_fidx);
            if (ist != YK_OK) {
                free(imports);
                free(import_vm_targets);
                ykrt_image_release(image);
                return ist;
            }
            if (is_aot) {
                if (aot_native == NULL) {
                    ykrt_space_format_error(space, "missing native entry for exported function '%s' in module '%s'", imp->symbol_key, imp->module_name);
                    free(imports);
                    free(import_vm_targets);
                    ykrt_image_release(image);
                    return YK_ERR_BAD_MODULE;
                }
                imports[ii] = aot_native;
            } else {
                if (imp->vm_thunk == NULL) {
                    ykrt_space_format_error(space, "missing native-to-VM thunk for import '%s' in module '%s'", imp->symbol_key, module_name);
                    free(imports);
                    free(import_vm_targets);
                    ykrt_image_release(image);
                    return YK_ERR_BAD_MODULE;
                }
                imports[ii] = imp->vm_thunk;
                import_vm_targets[ii].vm_module = vm_mod;
                import_vm_targets[ii].vm_func_idx = vm_fidx;
            }
        }
    }

    if (slot >= space->module_cap) {
        uint32_t new_cap = (space->module_cap == 0u) ? 8u : space->module_cap;
        while (new_cap <= slot) {
            new_cap *= 2u;
        }
        YkSpaceModuleSlot* grown = (YkSpaceModuleSlot*)realloc(space->modules, sizeof(YkSpaceModuleSlot) * new_cap);
        if (grown == NULL) {
            free(imports);
            free(import_vm_targets);
            ykrt_image_release(image);
            ykrt_space_set_error(space, "out of memory allocating module table");
            return YK_ERR_OOM;
        }
        memset(grown + space->module_cap, 0, sizeof(YkSpaceModuleSlot) * (new_cap - space->module_cap));
        space->modules = grown;
        space->module_cap = new_cap;
    }

    YkNativeFn* natives = NULL;
    if (desc->native_count > 0u) {
        natives = (YkNativeFn*)calloc(desc->native_count, sizeof(YkNativeFn));
        if (natives == NULL) {
            free(imports);
            free(import_vm_targets);
            ykrt_image_release(image);
            ykrt_space_format_error(space, "out of memory allocating native table for '%s'", module_name);
            return YK_ERR_OOM;
        }
        for (uint32_t ni = 0u; ni < desc->native_count; ++ni) {
            const char* nname = (desc->native_names != NULL) ? desc->native_names[ni] : NULL;
            YkNativeFn fn = yk_space_resolve_native(space, nname);
            if (fn == NULL) {
                ykrt_space_format_error(space, "missing native function '%s'", nname != NULL ? nname : "<null>");
                free(natives);
                free(imports);
                free(import_vm_targets);
                ykrt_image_release(image);
                return YK_ERR_NOT_FOUND;
            }
            natives[ni] = fn;
        }
    }

    void** externals = NULL;
    if (desc->external_count > 0u) {
        externals = (void**)calloc(desc->external_count, sizeof(void*));
        if (externals == NULL) {
            free(natives);
            free(imports);
            free(import_vm_targets);
            ykrt_image_release(image);
            ykrt_space_format_error(space, "out of memory allocating external table for '%s'", module_name);
            return YK_ERR_OOM;
        }
        for (uint32_t ei = 0u; ei < desc->external_count; ++ei) {
            YkStatus est = ykrt_space_resolve_external(space, desc->externals[ei].dll_name, desc->externals[ei].symbol_name, &externals[ei]);
            if (est != YK_OK) {
                free(externals);
                free(natives);
                free(imports);
                free(import_vm_targets);
                ykrt_image_release(image);
                return est;
            }
        }
    }

    void* globals = NULL;
    void* globals_alloc = NULL;
    if (desc->globals_size > 0u) {
        size_t g_align = (desc->globals_align > 16u) ? desc->globals_align : 16u;
        if ((g_align & (g_align - 1u)) != 0u) {
            g_align = 16u;
        }
        if (g_align <= 16u) {
            globals_alloc = calloc(1u, desc->globals_size);
            globals = globals_alloc;
        } else {
            if (desc->globals_size > (SIZE_MAX - g_align)) {
                free(externals);
                free(natives);
                free(imports);
                free(import_vm_targets);
                ykrt_image_release(image);
                ykrt_space_format_error(space, "globals size overflow for '%s'", module_name);
                return YK_ERR_OOM;
            }
            globals_alloc = calloc(1u, desc->globals_size + g_align - 1u);
            if (globals_alloc != NULL) {
                globals = (void*)(((uintptr_t)globals_alloc + g_align - 1u) & ~(uintptr_t)(g_align - 1u));
            }
        }
        if (globals_alloc == NULL) {
            free(externals);
            free(natives);
            free(imports);
            free(import_vm_targets);
            ykrt_image_release(image);
            ykrt_space_format_error(space, "out of memory allocating globals for '%s'", module_name);
            return YK_ERR_OOM;
        }
    }

    YkSingletonSlot* singletons = NULL;
    if (desc->singleton_count > 0u && desc->singletons != NULL) {
        singletons = (YkSingletonSlot*)calloc(desc->singleton_count, sizeof(YkSingletonSlot));
        if (singletons == NULL) {
            free(globals_alloc);
            free(externals);
            free(natives);
            free(imports);
            free(import_vm_targets);
            ykrt_image_release(image);
            ykrt_space_format_error(space, "out of memory allocating singletons for '%s'", module_name);
            return YK_ERR_OOM;
        }
        for (uint32_t si = 0u; si < desc->singleton_count; ++si) {
            singletons[si].instance = NULL;
            singletons[si].name = desc->singletons[si].name;
            singletons[si].state = YK_SINGLETON_UNINIT;
        }
    }

    space->modules[slot].image = image;
    space->modules[slot].desc = desc;
    space->modules[slot].globals = globals;
    space->modules[slot].globals_alloc = globals_alloc;
    space->modules[slot].natives = natives;
    space->modules[slot].externals = externals;
    space->modules[slot].imports = imports;
    space->modules[slot].import_vm_targets = import_vm_targets;
    space->modules[slot].singletons = singletons;

    if (out_module_name != NULL && out_name_cap > 0u) {
        snprintf(out_module_name, out_name_cap, "%s", module_name);
    }

    if (desc->init_fn != NULL) {
        YkUnwindEntry entry;
        entry.prev = space->unwind_top;
        entry.frame_watermark = space->top_frame;
        entry.enter_depth = space->enter_depth;
        entry.native_depth_watermark = space->native_depth;
        entry.singleton_init_watermark = space->singleton_init_len;
        entry.vm_frame_watermark = get_vm_watermark(space);
        space->unwind_top = &entry;
        ykrt_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            unwind_restore_entry(space, &entry);
            memset(&space->modules[slot], 0, sizeof(space->modules[slot]));
            free(singletons);
            free(globals_alloc);
            free(externals);
            free(natives);
            free(imports);
            free(import_vm_targets);
            ykrt_image_release(image);
            return YK_ERR_PANIC;
        }

        desc->init_fn(space, globals);

        ykrt_space_leave(space);
        space->unwind_top = entry.prev;
    }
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
    entry.prev = space->unwind_top;
    entry.frame_watermark = space->top_frame;
    entry.enter_depth = space->enter_depth;
    entry.native_depth_watermark = space->native_depth;
    entry.singleton_init_watermark = space->singleton_init_len;
    entry.vm_frame_watermark = get_vm_watermark(space);
    space->unwind_top = &entry;
    ykrt_space_enter(space);

    if (setjmp(entry.buf) != 0) {
        unwind_restore_entry(space, &entry);
        return YK_ERR_PANIC;
    }

    YkStatus st = g_vm_hooks.load_bytecode(space, &space->vm_state, data, size, out_module_name, out_name_cap);

    ykrt_space_leave(space);
    space->unwind_top = entry.prev;
    return st;
}

YkStatus yk_space_load_module(YkSpace* space, const uint8_t* data, size_t size, char* out_module_name, size_t out_name_cap) {
    if (space == NULL || data == NULL || size == 0u) {
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_space_has_active_frames(space)) {
        ykrt_space_set_error(space, "cannot load module while space has active call frames");
        return YK_ERR_INVALID_ARG;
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

YkStatus yk_space_load_module_file(YkSpace* space, const char* path_utf8, char* out_module_name, size_t out_name_cap) {
    if (space == NULL || path_utf8 == NULL || path_utf8[0] == '\0') {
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

    uint8_t header[4] = {0};
    DWORD nread = 0u;
    if (!ReadFile(hfile, header, (DWORD)sizeof(header), &nread, NULL)) {
        CloseHandle(hfile);
        free(full_path);
        ykrt_space_format_error(space, "failed reading module file '%s'", path_utf8);
        return YK_ERR_BAD_MODULE;
    }

    if (is_ykb_magic(header, (size_t)nread)) {
        LARGE_INTEGER fsz_li;
        if (!GetFileSizeEx(hfile, &fsz_li) || fsz_li.QuadPart <= 0 || fsz_li.QuadPart > (LONGLONG)(256u * 1024u * 1024u)) {
            CloseHandle(hfile);
            free(full_path);
            ykrt_space_set_error(space, "invalid bytecode file size");
            return YK_ERR_BAD_BYTECODE;
        }
        size_t fsz = (size_t)fsz_li.QuadPart;
        uint8_t* buf = (uint8_t*)malloc(fsz);
        if (buf == NULL) {
            CloseHandle(hfile);
            free(full_path);
            ykrt_space_set_error(space, "out of memory reading bytecode file");
            return YK_ERR_OOM;
        }
        LARGE_INTEGER zero_pos;
        zero_pos.QuadPart = 0;
        DWORD total_read = 0u;
        int ok = SetFilePointerEx(hfile, zero_pos, NULL, FILE_BEGIN) != 0 && ReadFile(hfile, buf, (DWORD)fsz, &total_read, NULL) != 0 && (size_t)total_read == fsz;
        CloseHandle(hfile);
        free(full_path);
        if (!ok) {
            free(buf);
            ykrt_space_format_error(space, "failed reading bytecode file '%s'", path_utf8);
            return YK_ERR_BAD_BYTECODE;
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
    if (space == NULL || module_name == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    int32_t exit_code = 0;
    if (out_exit_code != NULL) {
        *out_exit_code = 0;
    }

    const YkModuleDesc* aot_desc = find_loaded_aot_module(space, module_name);
    if (aot_desc != NULL) {
        const YkExportFuncDesc* fn = find_aot_func(aot_desc, "main");
        if (fn == NULL) {
            ykrt_space_format_error(space, "no entry point 'main'");
            return YK_ERR_NOT_FOUND;
        }

        YkUnwindEntry entry;
        entry.prev = space->unwind_top;
        entry.frame_watermark = space->top_frame;
        entry.enter_depth = space->enter_depth;
        entry.native_depth_watermark = space->native_depth;
        entry.singleton_init_watermark = space->singleton_init_len;
        entry.vm_frame_watermark = get_vm_watermark(space);
        space->unwind_top = &entry;
        ykrt_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            unwind_restore_entry(space, &entry);
            return YK_ERR_PANIC;
        }

        if (fn->ret_kind == YK_VAL_INT) {
            fn->entry(space, NULL, &exit_code);
        } else {
            fn->entry(space, NULL, NULL);
        }

        ykrt_space_leave(space);
        space->unwind_top = entry.prev;

        if (out_exit_code != NULL) {
            *out_exit_code = exit_code;
        }
        return YK_OK;
    }

    if (g_vm_registered && g_vm_hooks.call_main != NULL && space->vm_state != NULL) {
        YkUnwindEntry entry;
        entry.prev = space->unwind_top;
        entry.frame_watermark = space->top_frame;
        entry.enter_depth = space->enter_depth;
        entry.native_depth_watermark = space->native_depth;
        entry.singleton_init_watermark = space->singleton_init_len;
        entry.vm_frame_watermark = get_vm_watermark(space);
        space->unwind_top = &entry;
        ykrt_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            unwind_restore_entry(space, &entry);
            return YK_ERR_PANIC;
        }

        YkStatus st = g_vm_hooks.call_main(space, space->vm_state, module_name, &exit_code);

        ykrt_space_leave(space);
        space->unwind_top = entry.prev;

        if (st == YK_OK && out_exit_code != NULL) {
            *out_exit_code = exit_code;
        }
        return st;
    }

    ykrt_space_format_error(space, "module '%s' is not loaded", module_name);
    return YK_ERR_NOT_FOUND;
}

YkStatus yk_space_call(YkSpace* space, const char* module_name, const char* func_name, void* args, void* ret) {
    if (space == NULL || module_name == NULL || func_name == NULL) {
        return YK_ERR_INVALID_ARG;
    }

    const YkModuleDesc* aot_desc = find_loaded_aot_module(space, module_name);
    if (aot_desc != NULL) {
        const YkExportFuncDesc* fn = find_aot_func(aot_desc, func_name);
        if (fn == NULL) {
            ykrt_space_format_error(space, "function '%s' not found in module '%s'", func_name, module_name);
            return YK_ERR_NOT_FOUND;
        }
        if (fn->param_count > 0u && args == NULL) {
            ykrt_space_format_error(space, "missing arguments for function '%s'", func_name);
            return YK_ERR_INVALID_ARG;
        }

        YkUnwindEntry entry;
        entry.prev = space->unwind_top;
        entry.frame_watermark = space->top_frame;
        entry.enter_depth = space->enter_depth;
        entry.native_depth_watermark = space->native_depth;
        entry.singleton_init_watermark = space->singleton_init_len;
        entry.vm_frame_watermark = get_vm_watermark(space);
        space->unwind_top = &entry;
        ykrt_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            unwind_restore_entry(space, &entry);
            return YK_ERR_PANIC;
        }

        fn->entry(space, args, ret);

        ykrt_space_leave(space);
        space->unwind_top = entry.prev;
        return YK_OK;
    }

    if (g_vm_registered && g_vm_hooks.call_func != NULL && space->vm_state != NULL) {
        YkUnwindEntry entry;
        entry.prev = space->unwind_top;
        entry.frame_watermark = space->top_frame;
        entry.enter_depth = space->enter_depth;
        entry.native_depth_watermark = space->native_depth;
        entry.singleton_init_watermark = space->singleton_init_len;
        entry.vm_frame_watermark = get_vm_watermark(space);
        space->unwind_top = &entry;
        ykrt_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            unwind_restore_entry(space, &entry);
            return YK_ERR_PANIC;
        }

        YkStatus st = g_vm_hooks.call_func(space, space->vm_state, module_name, func_name, args, ret);

        ykrt_space_leave(space);
        space->unwind_top = entry.prev;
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
    closure->entry(space, closure->env, closure->vm_ctx, args, ret);
}

YkStatus yk_closure_call(YkSpace* space, YkClosure* closure, void* args, void* ret) {
    if (space == NULL || closure == NULL) {
        if (space != NULL) {
            ykrt_space_format_error(space, "closure is null");
        }
        return YK_ERR_INVALID_ARG;
    }
    if (closure->entry == NULL) {
        ykrt_space_format_error(space, "closure has no entry point");
        return YK_ERR_INVALID_ARG;
    }
    if (closure->param_count > 0u && args == NULL) {
        ykrt_space_format_error(space, "missing arguments for closure call");
        return YK_ERR_INVALID_ARG;
    }

    YkUnwindEntry entry;
    entry.prev = space->unwind_top;
    entry.frame_watermark = space->top_frame;
    entry.enter_depth = space->enter_depth;
    entry.native_depth_watermark = space->native_depth;
    entry.singleton_init_watermark = space->singleton_init_len;
    entry.vm_frame_watermark = get_vm_watermark(space);
    space->unwind_top = &entry;
    ykrt_space_enter(space);

    if (setjmp(entry.buf) != 0) {
        unwind_restore_entry(space, &entry);
        return YK_ERR_PANIC;
    }

    closure->entry(space, closure->env, closure->vm_ctx, args, ret);

    ykrt_space_leave(space);
    space->unwind_top = entry.prev;
    return YK_OK;
}

void* yk_space_module_globals(YkSpace* space, uint32_t slot_id) {
    if (space == NULL || slot_id >= space->module_cap) {
        return NULL;
    }
    return space->modules[slot_id].globals;
}

void ykrt_singleton_push_init(YkSpace* space, YkSingletonSlot* slot) {
    if (space == NULL || slot == NULL) {
        return;
    }
    if (space->singleton_init_len >= space->singleton_init_cap) {
        uint32_t new_cap = (space->singleton_init_cap == 0u) ? 16u : (space->singleton_init_cap * 2u);
        YkSingletonSlot** grown = (YkSingletonSlot**)realloc(space->singleton_init_stack, sizeof(YkSingletonSlot*) * new_cap);
        if (grown == NULL) {
            yk_panic(space, "out of memory tracking singleton initialization");
        }
        space->singleton_init_stack = grown;
        space->singleton_init_cap = new_cap;
    }
    slot->state = YK_SINGLETON_INITIALIZING;
    space->singleton_init_stack[space->singleton_init_len++] = slot;
}

void ykrt_singleton_finish_init(YkSpace* space, YkSingletonSlot* slot, void* instance) {
    if (space == NULL || slot == NULL) {
        return;
    }
    slot->instance = instance;
    slot->state = YK_SINGLETON_READY;
    if (space->singleton_init_len > 0u && space->singleton_init_stack[space->singleton_init_len - 1u] == slot) {
        --space->singleton_init_len;
    } else {
        for (uint32_t i = space->singleton_init_len; i > 0u; --i) {
            if (space->singleton_init_stack[i - 1u] == slot) {
                for (uint32_t j = i - 1u; j + 1u < space->singleton_init_len; ++j) {
                    space->singleton_init_stack[j] = space->singleton_init_stack[j + 1u];
                }
                --space->singleton_init_len;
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

void* yk_space_singleton_get(YkSpace* space, uint32_t slot_id, uint32_t singleton_idx) {
    if (space == NULL || slot_id >= space->module_cap || space->modules[slot_id].desc == NULL || singleton_idx >= space->modules[slot_id].desc->singleton_count || space->modules[slot_id].singletons == NULL) {
        yk_panic(space, "invalid singleton dispatch");
    }
    YkSingletonSlot* slot = &space->modules[slot_id].singletons[singleton_idx];
    if (slot->state == YK_SINGLETON_READY) {
        return slot->instance;
    }
    if (slot->state == YK_SINGLETON_FAILED || slot->state == YK_SINGLETON_INITIALIZING) {
        ykrt_singleton_panic_state(space, slot);
    }
    const YkSingletonDesc* sdesc = &space->modules[slot_id].desc->singletons[singleton_idx];
    if (sdesc->init_fn == NULL) {
        yk_panic(space, "missing singleton initializer");
    }
    ykrt_singleton_push_init(space, slot);
    void* inst = NULL;
    sdesc->init_fn(space, NULL, &inst);
    ykrt_singleton_finish_init(space, slot, inst);
    return inst;
}

void yk_call_native(YkSpace* space, YkNativeFn fn, void* args, void* ret) {
    if (space == NULL || fn == NULL) {
        yk_panic(space, "null native function");
    }
    int is_std_leaf = is_std_internal_native(fn);
    if (!is_std_leaf) {
        ++space->native_depth;
    }
    fn(space, args, ret);
    if (!is_std_leaf && space->native_depth > 0u) {
        --space->native_depth;
    }
}

void yk_space_call_native(YkSpace* space, uint32_t slot_id, uint32_t native_idx, void* args, void* ret) {
    if (space == NULL || slot_id >= space->module_cap || space->modules[slot_id].desc == NULL || native_idx >= space->modules[slot_id].desc->native_count) {
        yk_panic(space, "invalid native function dispatch");
    }
    YkNativeFn fn = space->modules[slot_id].natives[native_idx];
    yk_call_native(space, fn, args, ret);
}

void* yk_space_external_get(YkSpace* space, uint32_t slot_id, uint32_t external_idx) {
    if (space == NULL || slot_id >= space->module_cap || space->modules[slot_id].desc == NULL || space->modules[slot_id].externals == NULL || external_idx >= space->modules[slot_id].desc->external_count) {
        yk_panic(space, "invalid external function dispatch");
    }
    void* fn = space->modules[slot_id].externals[external_idx];
    if (fn == NULL) {
        yk_panic(space, "null external function pointer");
    }
    return fn;
}

void* yk_space_import_get(YkSpace* space, uint32_t slot_id, uint32_t import_idx) {
    if (space == NULL || slot_id >= space->module_cap || space->modules[slot_id].desc == NULL || space->modules[slot_id].imports == NULL || import_idx >= space->modules[slot_id].desc->import_func_count) {
        yk_panic(space, "invalid cross-module import dispatch");
    }
    void* fn = space->modules[slot_id].imports[import_idx];
    if (fn == NULL) {
        yk_panic(space, "null cross-module import function pointer");
    }
    return fn;
}

void yk_space_call_import_vm(YkSpace* space, uint32_t slot_id, uint32_t import_idx, void* args, void* ret) {
    if (space == NULL || slot_id >= space->module_cap || space->modules[slot_id].desc == NULL || space->modules[slot_id].import_vm_targets == NULL || import_idx >= space->modules[slot_id].desc->import_func_count) {
        yk_panic(space, "invalid cross-module VM import dispatch");
    }
    const YkVmImportTarget* tgt = &space->modules[slot_id].import_vm_targets[import_idx];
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
                                        void** out_aot_native_entry, void** out_vm_module, uint32_t* out_vm_func_idx) {
    YkStatus bad_st = for_bytecode ? YK_ERR_BAD_BYTECODE : YK_ERR_BAD_MODULE;
    if (space == NULL || target_module == NULL || symbol_key == NULL) {
        return bad_st;
    }
    const YkModuleDesc* aot_desc = find_loaded_aot_module(space, target_module);
    if (aot_desc != NULL) {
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
    const YkModuleDesc* aot_desc = find_loaded_aot_module(space, target_module);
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
    const YkModuleDesc* aot_desc = find_loaded_aot_module(space, target_module);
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
        ++space->native_depth;
    }
}

void yk_external_leave(YkSpace* space) {
    if (space != NULL && space->native_depth > 0u) {
        --space->native_depth;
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
    if (space->stack_low_limit != 0u && space->stack_high_limit > space->stack_low_limit) {
        uintptr_t avail = space->stack_high_limit - space->stack_low_limit;
        uintptr_t margin = (avail > (YKRT_STACK_SAFETY_MARGIN * 2u)) ? YKRT_STACK_SAFETY_MARGIN : (avail / 4u);
        uintptr_t safe_floor = space->stack_low_limit + margin;
        if (sp <= safe_floor) {
            yk_panic(space, "stack overflow");
        }
    }
    frame->prev = space->top_frame;
    space->top_frame = frame;
}

void yk_frame_pop(YkSpace* space, YkFrame* frame) {
    if (space == NULL || frame == NULL) {
        return;
    }
    space->top_frame = frame->prev;
}

void yk_check_stack_margin(YkSpace* space, size_t needed_bytes) {
    if (space == NULL) {
        return;
    }
    volatile uint8_t stack_probe = 0;
    uintptr_t sp = (uintptr_t)(&stack_probe);
    (void)stack_probe;
    if (space->stack_low_limit != 0u && space->stack_high_limit > space->stack_low_limit) {
        uintptr_t avail = space->stack_high_limit - space->stack_low_limit;
        uintptr_t margin = (avail > (YKRT_STACK_SAFETY_MARGIN * 2u)) ? YKRT_STACK_SAFETY_MARGIN : (avail / 4u);
        uintptr_t safe_floor = space->stack_low_limit + margin;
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
        const YkFrame* cur = space->top_frame;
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
        cur = space->top_frame;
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
        if (space->unwind_top != NULL && space->native_depth == space->unwind_top->native_depth_watermark) {
            longjmp(space->unwind_top->buf, 1);
        }
    } else {
        fflush(stderr);
    }
#ifdef _MSC_VER
    _set_abort_behavior(0u, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    abort();
}
