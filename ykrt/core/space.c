#include "core/space_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define YKRT_DEFAULT_VM_MAX_FRAMES 16384u
#define YKRT_STACK_SAFETY_MARGIN ((uintptr_t)(64u * 1024u))

static _Thread_local YkSpace* tls_current_space = NULL;

static YkVmHooks g_vm_hooks = {0};
static int g_vm_registered = 0;

static const YkModuleDesc* g_registered_modules[256];
static uint32_t g_registered_module_count = 0;
static SRWLOCK g_module_lock = SRWLOCK_INIT;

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

static void format_space_error(YkSpace* space, const char* fmt, ...) {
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
    /* 先销毁 GC 堆（此时全部 VM/AOT 类型描述符仍然有效），再释放 VM 模块与类型表 */
    ykrt_gc_destroy_space(space);
    if (g_vm_registered && g_vm_hooks.destroy_space != NULL && space->vm_state != NULL) {
        g_vm_hooks.destroy_space(space->vm_state);
        space->vm_state = NULL;
    }
    if (space->modules != NULL) {
        for (uint32_t i = 0; i < space->module_cap; ++i) {
            free(space->modules[i].globals_alloc != NULL ? space->modules[i].globals_alloc : space->modules[i].globals);
            free(space->modules[i].natives);
            free(space->modules[i].singletons);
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
    if (tls_current_space == space) {
        tls_current_space = NULL;
    }
    free(space);
}

YkSpace* yk_current_space(void) {
    return tls_current_space;
}

void yk_space_enter(YkSpace* space) {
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
    tls_current_space = space;
}

void yk_space_leave(YkSpace* space) {
    if (space == NULL || space->enter_depth == 0) {
        return;
    }
    --space->enter_depth;
    if (space->enter_depth == 0) {
        space->stack_low_limit = 0u;
        space->stack_high_limit = 0u;
        if (tls_current_space == space) {
            tls_current_space = NULL;
        }
        InterlockedExchange(&space->owner_thread_id, 0L);
    }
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
            format_space_error(space, "out of memory registering native '%s'", name);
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

YkStatus yk_space_register_std_natives(YkSpace* space) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YkStatus st = yk_space_register_native(space, "yk.print", std_native_print);
    if (st != YK_OK) {
        return st;
    }
    return yk_space_register_native(space, "yk.println", std_native_println);
}

const char* yk_module_name(const YkModuleDesc* desc) {
    return (desc != NULL) ? desc->name : NULL;
}

YkStatus yk_register_module(const YkModuleDesc* desc) {
    if (desc == NULL || desc->name == NULL || desc->abi_version != YK_RUNTIME_ABI_VERSION) {
        return YK_ERR_BAD_MODULE;
    }
    AcquireSRWLockExclusive(&g_module_lock);
    for (uint32_t i = 0; i < g_registered_module_count; ++i) {
        if (strcmp(g_registered_modules[i]->name, desc->name) == 0) {
            if (desc->slot_id_out != NULL) {
                *desc->slot_id_out = i;
            }
            ReleaseSRWLockExclusive(&g_module_lock);
            return YK_OK;
        }
    }
    if (g_registered_module_count >= (uint32_t)(sizeof(g_registered_modules) / sizeof(g_registered_modules[0]))) {
        ReleaseSRWLockExclusive(&g_module_lock);
        return YK_ERR_OOM;
    }
    uint32_t slot = g_registered_module_count++;
    g_registered_modules[slot] = desc;
    if (desc->slot_id_out != NULL) {
        *desc->slot_id_out = slot;
    }
    ReleaseSRWLockExclusive(&g_module_lock);
    return YK_OK;
}

static const YkModuleDesc* find_registered_module(const char* name, uint32_t* out_slot) {
    if (name == NULL) {
        return NULL;
    }
    AcquireSRWLockShared(&g_module_lock);
    for (uint32_t i = 0; i < g_registered_module_count; ++i) {
        if (strcmp(g_registered_modules[i]->name, name) == 0) {
            const YkModuleDesc* desc = g_registered_modules[i];
            if (out_slot != NULL) {
                *out_slot = i;
            }
            ReleaseSRWLockShared(&g_module_lock);
            return desc;
        }
    }
    ReleaseSRWLockShared(&g_module_lock);
    return NULL;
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
        yk_space_leave(space);
    }
    space->unwind_top = entry->prev;
}

YkStatus yk_space_load_module(YkSpace* space, const char* module_name) {
    if (space == NULL || module_name == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    uint32_t slot = 0;
    const YkModuleDesc* desc = find_registered_module(module_name, &slot);
    if (desc == NULL) {
        format_space_error(space, "module '%s' is not registered", module_name);
        return YK_ERR_NOT_FOUND;
    }

    if (slot >= space->module_cap) {
        uint32_t new_cap = space->module_cap == 0 ? 8u : space->module_cap;
        while (new_cap <= slot) {
            new_cap *= 2u;
        }
        YkSpaceModuleSlot* grown = (YkSpaceModuleSlot*)realloc(space->modules, sizeof(YkSpaceModuleSlot) * new_cap);
        if (grown == NULL) {
            format_space_error(space, "out of memory allocating module table");
            return YK_ERR_OOM;
        }
        memset(grown + space->module_cap, 0, sizeof(YkSpaceModuleSlot) * (new_cap - space->module_cap));
        space->modules = grown;
        space->module_cap = new_cap;
    }

    if (space->modules[slot].desc == desc) {
        return YK_OK;
    }

    YkNativeFn* natives = NULL;
    if (desc->native_count > 0) {
        natives = (YkNativeFn*)calloc(desc->native_count, sizeof(YkNativeFn));
        if (natives == NULL) {
            format_space_error(space, "out of memory allocating native table for '%s'", module_name);
            return YK_ERR_OOM;
        }
        for (uint32_t ni = 0; ni < desc->native_count; ++ni) {
            const char* nname = (desc->native_names != NULL) ? desc->native_names[ni] : NULL;
            YkNativeFn fn = yk_space_resolve_native(space, nname);
            if (fn == NULL) {
                format_space_error(space, "missing native function '%s'", nname != NULL ? nname : "<null>");
                free(natives);
                return YK_ERR_NOT_FOUND;
            }
            natives[ni] = fn;
        }
    }

    void* globals = NULL;
    void* globals_alloc = NULL;
    if (desc->globals_size > 0) {
        size_t g_align = (desc->globals_align > 16u) ? desc->globals_align : 16u;
        if ((g_align & (g_align - 1u)) != 0u) {
            g_align = 16u;
        }
        if (g_align <= 16u) {
            globals_alloc = calloc(1, desc->globals_size);
            globals = globals_alloc;
        } else {
            if (desc->globals_size > (SIZE_MAX - g_align)) {
                free(natives);
                format_space_error(space, "globals size overflow for '%s'", module_name);
                return YK_ERR_OOM;
            }
            globals_alloc = calloc(1, desc->globals_size + g_align - 1u);
            if (globals_alloc != NULL) {
                globals = (void*)(((uintptr_t)globals_alloc + g_align - 1u) & ~(uintptr_t)(g_align - 1u));
            }
        }
        if (globals_alloc == NULL) {
            free(natives);
            format_space_error(space, "out of memory allocating globals for '%s'", module_name);
            return YK_ERR_OOM;
        }
    }

    YkSingletonSlot* singletons = NULL;
    if (desc->singleton_count > 0 && desc->singletons != NULL) {
        singletons = (YkSingletonSlot*)calloc(desc->singleton_count, sizeof(YkSingletonSlot));
        if (singletons == NULL) {
            free(globals_alloc);
            free(natives);
            format_space_error(space, "out of memory allocating singletons for '%s'", module_name);
            return YK_ERR_OOM;
        }
        for (uint32_t si = 0; si < desc->singleton_count; ++si) {
            singletons[si].instance = NULL;
            singletons[si].name = desc->singletons[si].name;
            singletons[si].state = YK_SINGLETON_UNINIT;
        }
    }

    space->modules[slot].desc = desc;
    space->modules[slot].globals = globals;
    space->modules[slot].globals_alloc = globals_alloc;
    space->modules[slot].natives = natives;
    space->modules[slot].singletons = singletons;

    if (desc->init_fn != NULL) {
        YkUnwindEntry entry;
        entry.prev = space->unwind_top;
        entry.frame_watermark = space->top_frame;
        entry.enter_depth = space->enter_depth;
        entry.native_depth_watermark = space->native_depth;
        entry.singleton_init_watermark = space->singleton_init_len;
        entry.vm_frame_watermark = get_vm_watermark(space);
        space->unwind_top = &entry;
        yk_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            unwind_restore_entry(space, &entry);
            memset(&space->modules[slot], 0, sizeof(space->modules[slot]));
            free(singletons);
            free(globals_alloc);
            free(natives);
            return YK_ERR_PANIC;
        }

        desc->init_fn(space, globals);

        yk_space_leave(space);
        space->unwind_top = entry.prev;
    }
    return YK_OK;
}

YkStatus yk_space_load_bytecode(YkSpace* space, const uint8_t* data, size_t size, char* out_module_name, size_t out_name_cap) {
    if (space == NULL || data == NULL || size == 0) {
        return YK_ERR_INVALID_ARG;
    }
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
    yk_space_enter(space);

    if (setjmp(entry.buf) != 0) {
        unwind_restore_entry(space, &entry);
        return YK_ERR_PANIC;
    }

    YkStatus st = g_vm_hooks.load_bytecode(space, &space->vm_state, data, size, out_module_name, out_name_cap);

    yk_space_leave(space);
    space->unwind_top = entry.prev;
    return st;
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
    for (uint32_t i = 0; i < space->module_cap; ++i) {
        if (space->modules[i].desc != NULL && strcmp(space->modules[i].desc->name, module_name) == 0) {
            return space->modules[i].desc;
        }
    }
    return NULL;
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
            format_space_error(space, "no entry point 'main'");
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
        yk_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            unwind_restore_entry(space, &entry);
            return YK_ERR_PANIC;
        }

        if (fn->ret_kind == YK_VAL_INT) {
            fn->entry(space, NULL, &exit_code);
        } else {
            fn->entry(space, NULL, NULL);
        }

        yk_space_leave(space);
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
        yk_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            unwind_restore_entry(space, &entry);
            return YK_ERR_PANIC;
        }

        YkStatus st = g_vm_hooks.call_main(space, space->vm_state, module_name, &exit_code);

        yk_space_leave(space);
        space->unwind_top = entry.prev;

        if (st == YK_OK && out_exit_code != NULL) {
            *out_exit_code = exit_code;
        }
        return st;
    }

    format_space_error(space, "module '%s' is not loaded", module_name);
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
            format_space_error(space, "function '%s' not found in module '%s'", func_name, module_name);
            return YK_ERR_NOT_FOUND;
        }
        if (fn->param_count > 0u && args == NULL) {
            format_space_error(space, "missing arguments for function '%s'", func_name);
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
        yk_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            unwind_restore_entry(space, &entry);
            return YK_ERR_PANIC;
        }

        fn->entry(space, args, ret);

        yk_space_leave(space);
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
        yk_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            unwind_restore_entry(space, &entry);
            return YK_ERR_PANIC;
        }

        YkStatus st = g_vm_hooks.call_func(space, space->vm_state, module_name, func_name, args, ret);

        yk_space_leave(space);
        space->unwind_top = entry.prev;
        return st;
    }

    format_space_error(space, "module '%s' is not loaded", module_name);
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
            format_space_error(space, "closure is null");
        }
        return YK_ERR_INVALID_ARG;
    }
    if (closure->entry == NULL) {
        format_space_error(space, "closure has no entry point");
        return YK_ERR_INVALID_ARG;
    }
    if (closure->param_count > 0u && args == NULL) {
        format_space_error(space, "missing arguments for closure call");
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
    yk_space_enter(space);

    if (setjmp(entry.buf) != 0) {
        unwind_restore_entry(space, &entry);
        return YK_ERR_PANIC;
    }

    closure->entry(space, closure->env, closure->vm_ctx, args, ret);

    yk_space_leave(space);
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
    ++space->native_depth;
    fn(space, args, ret);
    if (space->native_depth > 0u) {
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
