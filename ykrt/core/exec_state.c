#include "core/exec_state.h"

#include "core/space_internal.h"

#include <stdlib.h>
#include <string.h>

static const YkFuncInfo g_scope_cleanup_frame_info = {"<scope cleanup>", "<runtime>"};

void ykrt_exec_park(YkSpace* space, YkParkedExec* parked) {
    parked->prev = NULL;
    parked->next = space->parked_execs;
    if (space->parked_execs != NULL) {
        space->parked_execs->prev = parked;
    }
    space->parked_execs = parked;
}

void ykrt_exec_unpark(YkSpace* space, YkParkedExec* parked) {
    if (parked->prev != NULL) {
        parked->prev->next = parked->next;
    } else {
        space->parked_execs = parked->next;
    }
    if (parked->next != NULL) {
        parked->next->prev = parked->prev;
    }
    parked->prev = NULL;
    parked->next = NULL;
}

void ykrt_exec_swap(YkSpace* space, YkParkedExec* parked) {
    YkExecState outgoing = space->exec;
    space->exec = parked->core;
    parked->core = outgoing;
    ykrt_swap_vm_exec(space, &parked->vm);
}

void ykrt_exec_free_storage(YkExecState* exec) {
    free(exec->singleton_init_stack);
    free(exec->ctor_stack);
    free(exec->cleanups);
    memset(exec, 0, sizeof(*exec));
}

void ykrt_exec_dispose(YkParkedExec* parked) {
    ykrt_exec_free_storage(&parked->core);
    ykrt_dispose_vm_exec(&parked->vm);
}

void ykrt_cleanup_push(YkSpace* space, YkScopeCleanupFn run, void* data, void* ref) {
    YkExecState* exec = &space->exec;
    if (exec->cleanup_len >= exec->cleanup_cap) {
        uint32_t new_cap = (exec->cleanup_cap == 0u) ? 8u : exec->cleanup_cap * 2u;
        YkScopeCleanup* grown = (new_cap > exec->cleanup_cap) ? (YkScopeCleanup*)realloc(exec->cleanups, sizeof(YkScopeCleanup) * (size_t)new_cap) : NULL;
        if (grown == NULL) {
            yk_panic(space, "out of memory recording a scope cleanup");
        }
        exec->cleanups = grown;
        exec->cleanup_cap = new_cap;
    }
    YkScopeCleanup* slot = &exec->cleanups[exec->cleanup_len++];
    slot->run = run;
    slot->data = data;
    slot->ref = ref;
}

void ykrt_cleanup_drop(YkSpace* space) {
    if (space->exec.cleanup_len > 0u) {
        --space->exec.cleanup_len;
    }
}

void ykrt_cleanup_run_to(YkSpace* space, uint32_t watermark) {
    YkExecState* exec = &space->exec;
    while (exec->cleanup_len > watermark) {
        YkScopeCleanup cur = exec->cleanups[--exec->cleanup_len];
        void* roots[1] = {cur.ref};
        YkFrame frame = {NULL, &g_scope_cleanup_frame_info, 0, 1u, roots, 0u, 0u, NULL};
        yk_frame_push(space, &frame);
        ++exec->cleanup_running;
        cur.run(space, cur.data, roots[0]);
        --exec->cleanup_running;
        yk_frame_pop(space, &frame);
    }
}

int ykrt_space_visit_parked_execs(const YkSpace* space, YkParkedExecVisitFn visit, void* ctx) {
    for (const YkParkedExec* parked = space->parked_execs; parked != NULL; parked = parked->next) {
        int stop = visit(ctx, &parked->vm, NULL);
        for (uint32_t i = 0u; stop == 0 && i < parked->core.cleanup_len; ++i) {
            const YkObjHeader* ref = (const YkObjHeader*)parked->core.cleanups[i].ref;
            const YkTypeDesc* td = ykrt_obj_type_desc(ref);
            if (td != NULL && td->kind == YK_TYPE_CLOSURE) {
                stop = visit(ctx, &parked->vm, (const YkClosure*)ref);
            }
        }
        if (stop != 0) {
            return stop;
        }
    }
    return 0;
}
