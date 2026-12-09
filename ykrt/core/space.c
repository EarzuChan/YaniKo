#include "core/vm_bridge.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

typedef struct YkSpaceModuleSlot {
    const YkModuleDesc* desc;
    void* globals;
} YkSpaceModuleSlot;

typedef struct YkUnwindEntry {
    jmp_buf buf;
    struct YkUnwindEntry* prev;
    YkFrame* frame_watermark;
    size_t enter_depth;
    size_t reserved;
} YkUnwindEntry;

struct YkSpace {
    char last_error[512];
    YkFrame* top_frame;
    uint32_t owner_thread_id;
    uint32_t enter_depth;
    void* vm_state;
    YkSpaceModuleSlot* modules;
    uint32_t module_cap;
    YkUnwindEntry* unwind_top;
};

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

YkSpace* yk_space_create(void) {
    YkSpace* space = (YkSpace*)calloc(1, sizeof(YkSpace));
    return space;
}

void yk_space_destroy(YkSpace* space) {
    if (space == NULL) {
        return;
    }
    if (g_vm_registered && g_vm_hooks.destroy_space != NULL && space->vm_state != NULL) {
        g_vm_hooks.destroy_space(space->vm_state);
        space->vm_state = NULL;
    }
    if (space->modules != NULL) {
        for (uint32_t i = 0; i < space->module_cap; ++i) {
            if (space->modules[i].globals != NULL) {
                free(space->modules[i].globals);
            }
        }
        free(space->modules);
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
        return;
    }
    uint32_t tid = (uint32_t)GetCurrentThreadId();
    if (space->enter_depth > 0 && space->owner_thread_id != tid) {
        yk_panic(NULL, "space cannot be entered concurrently by multiple threads");
        return;
    }
    space->owner_thread_id = tid;
    ++space->enter_depth;
    tls_current_space = space;
}

void yk_space_leave(YkSpace* space) {
    if (space == NULL || space->enter_depth == 0) {
        return;
    }
    --space->enter_depth;
    if (space->enter_depth == 0) {
        space->owner_thread_id = 0;
        if (tls_current_space == space) {
            tls_current_space = NULL;
        }
    }
}

const char* yk_space_last_error(const YkSpace* space) {
    if (space == NULL) {
        return "";
    }
    return space->last_error;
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

    void* globals = NULL;
    if (desc->globals_size > 0) {
        globals = calloc(1, desc->globals_size);
        if (globals == NULL) {
            format_space_error(space, "out of memory allocating globals for '%s'", module_name);
            return YK_ERR_OOM;
        }
    }

    space->modules[slot].desc = desc;
    space->modules[slot].globals = globals;

    if (desc->init_fn != NULL) {
        YkUnwindEntry entry;
        entry.prev = space->unwind_top;
        entry.frame_watermark = space->top_frame;
        entry.enter_depth = space->enter_depth;
        entry.reserved = 0;
        space->unwind_top = &entry;
        yk_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            space->top_frame = entry.frame_watermark;
            while (space->enter_depth > entry.enter_depth) {
                yk_space_leave(space);
            }
            space->unwind_top = entry.prev;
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
    entry.reserved = 0;
    space->unwind_top = &entry;

    if (setjmp(entry.buf) != 0) {
        space->top_frame = entry.frame_watermark;
        while (space->enter_depth > entry.enter_depth) {
            yk_space_leave(space);
        }
        space->unwind_top = entry.prev;
        return YK_ERR_PANIC;
    }

    YkStatus st = g_vm_hooks.load_bytecode(space, &space->vm_state, data, size, out_module_name, out_name_cap);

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

YkStatus yk_space_call_main(YkSpace* space, const char* module_name, int32_t* out_exit_code) {
    if (space == NULL || module_name == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    int32_t exit_code = 0;
    if (out_exit_code != NULL) {
        *out_exit_code = 0;
    }

    // 检查是否在当前空间已加载的 AOT 模块中
    const YkModuleDesc* aot_desc = NULL;
    for (uint32_t i = 0; i < space->module_cap; ++i) {
        if (space->modules[i].desc != NULL && strcmp(space->modules[i].desc->name, module_name) == 0) {
            aot_desc = space->modules[i].desc;
            break;
        }
    }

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
        entry.reserved = 0;
        space->unwind_top = &entry;
        yk_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            space->top_frame = entry.frame_watermark;
            while (space->enter_depth > entry.enter_depth) {
                yk_space_leave(space);
            }
            space->unwind_top = entry.prev;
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
        entry.reserved = 0;
        space->unwind_top = &entry;
        yk_space_enter(space);

        if (setjmp(entry.buf) != 0) {
            space->top_frame = entry.frame_watermark;
            while (space->enter_depth > entry.enter_depth) {
                yk_space_leave(space);
            }
            space->unwind_top = entry.prev;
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

void* yk_space_module_globals(YkSpace* space, uint32_t slot_id) {
    if (space == NULL || slot_id >= space->module_cap) {
        return NULL;
    }
    return space->modules[slot_id].globals;
}

void yk_frame_push(YkSpace* space, YkFrame* frame) {
    if (space == NULL || frame == NULL) {
        return;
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

void yk_panic(YkSpace* space, const char* message) {
    const char* msg = (message != NULL) ? message : "unknown panic";
    fprintf(stderr, "panic: %s\n", msg);
    if (space != NULL) {
        ykrt_space_set_error(space, msg);
        const YkFrame* cur = space->top_frame;
        while (cur != NULL) {
            const char* fn_name = (cur->fn != NULL && cur->fn->name != NULL) ? cur->fn->name : "<unknown>";
            const char* file_name = (cur->fn != NULL && cur->fn->file != NULL) ? cur->fn->file : "<unknown>";
            fprintf(stderr, "  at %s (%s:%d)\n", fn_name, file_name, cur->line);
            cur = cur->prev;
        }
    }
    fflush(stderr);
    if (space != NULL && space->unwind_top != NULL) {
        longjmp(space->unwind_top->buf, 1);
    }
    abort();
}

void yk_println_int(int32_t value) {
    printf("%d\n", value);
    fflush(stdout);
}
