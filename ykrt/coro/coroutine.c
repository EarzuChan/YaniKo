#include "coro/coroutine.h"

#include "core/space_internal.h"
#include "coro/context.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

struct YkCoroutine {
    /* 协程暂停时存放它自己的执行状态，运行时存放恢复方的执行状态；从首次创建到结束一直挂在空间停放链表上 */
    YkParkedExec parked;
    YkSpace* space;
    uint32_t thread_id;
    YkCoroState state;
    uint8_t cancel_requested;
    YkCoroEntryFn entry;
    void* arg;
    void* owner;
    YkStackRegion stack;
    YkContext self;
    YkContext resumer;
    /* 协程栈底的受保护入口；内层再出现受保护入口说明隔着宿主调用 */
    const YkUnwindEntry* base_entry;
};

static int coro_is_terminal(YkCoroState state) {
    return state == YKRT_CORO_FINISHED || state == YKRT_CORO_CANCELLED || state == YKRT_CORO_PANICKED;
}

static int coro_on_owner_thread(const YkCoroutine* co) {
    return (uint32_t)GetCurrentThreadId() == co->thread_id;
}

/* 离开协程栈，回到恢复方；终态切换不再返回 */
static void coro_switch_out(YkCoroutine* co, YkCoroState state) {
    co->state = state;
    ykrt_context_switch(&co->self, &co->resumer, coro_is_terminal(state));
}

static _Noreturn void coro_finish(YkCoroutine* co, YkCoroState state) {
    coro_switch_out(co, state);
    /* 已结束的协程栈不会再被切入 */
    abort();
}

static YkStatus coro_body(YkSpace* space, void* ctx) {
    YkCoroutine* co = (YkCoroutine*)ctx;
    co->base_entry = space->exec.unwind_top;
    co->entry(space, co->arg, space->exec.entry_ref);
    return YK_OK;
}

static void coro_main(void* arg) {
    YkCoroutine* co = (YkCoroutine*)arg;
    YkStatus st = ykrt_space_run_protected(co->space, coro_body, co);
    coro_finish(co, st == YK_OK ? YKRT_CORO_FINISHED : YKRT_CORO_PANICKED);
}

/* 在取消点就地执行清理：被挂起的帧仍然完整，清理可访问其局部状态；随后整体放弃该栈，不逐帧返回 */
static _Noreturn void coro_exit_cancelled(YkSpace* space, YkCoroutine* co) {
    ykrt_cleanup_run_to(space, 0u);
    coro_finish(co, YKRT_CORO_CANCELLED);
}

/* 协程结束后在恢复方栈上归还全部资源 */
static void coro_release_execution(YkCoroutine* co) {
    ykrt_exec_unpark(co->space, &co->parked);
    ykrt_exec_dispose(&co->parked);
    ykrt_context_discard(&co->self);
    ykrt_stack_release(&co->stack);
    co->base_entry = NULL;
}

YkStatus ykrt_coro_create(YkSpace* space, YkCoroEntryFn entry, void* arg, const YkCoroOptions* options, YkCoroutine** out) {
    if (out != NULL) {
        *out = NULL;
    }
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    size_t stack_bytes = (options != NULL && options->stack_bytes != 0u) ? options->stack_bytes : YKRT_CORO_DEFAULT_STACK_BYTES;
    void* entry_ref = (options != NULL) ? options->entry_ref : NULL;
    if (entry == NULL || out == NULL || stack_bytes < YKRT_CORO_MIN_STACK_BYTES) {
        ykrt_space_set_error(space, "invalid arguments for coroutine creation");
        return YK_ERR_INVALID_ARG;
    }
    if (entry_ref != NULL && !ykrt_gc_owns_object(space, entry_ref)) {
        ykrt_space_set_error(space, "coroutine entry object does not belong to this space");
        return YK_ERR_INVALID_ARG;
    }
    YkCoroutine* co = (YkCoroutine*)calloc(1u, sizeof(YkCoroutine));
    if (co == NULL || !ykrt_stack_reserve(&co->stack, stack_bytes)) {
        free(co);
        ykrt_space_set_error(space, "out of memory creating a coroutine");
        return YK_ERR_OOM;
    }
    co->space = space;
    co->thread_id = (uint32_t)GetCurrentThreadId();
    co->entry = entry;
    co->arg = arg;
    /* 协程栈有自己的栈界，线程归属由恢复方的宿主入口持有，因此基底深度恒为 1，不会触发空间释放 */
    co->parked.core.enter_depth = 1u;
    co->parked.core.stack_low_limit = co->stack.low;
    co->parked.core.stack_high_limit = co->stack.high;
    co->parked.core.coroutine = co;
    co->parked.core.entry_ref = entry_ref;
    ykrt_context_prepare(&co->self, &co->stack, coro_main, co);
    ykrt_exec_park(space, &co->parked);
    *out = co;
    return YK_OK;
}

static YkStatus coro_reject(YkCoroutine* co, const char* reason) {
    ykrt_space_set_error(co->space, reason);
    return YK_ERR_DENIED;
}

YkStatus ykrt_coro_resume(YkCoroutine* co) {
    if (co == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    /* 线程判定先于一切状态访问；错误线程被拒绝时不得改写空间状态 */
    if (!coro_on_owner_thread(co)) {
        return YK_ERR_DENIED;
    }
    if (coro_is_terminal(co->state)) {
        return YK_ERR_DENIED;
    }
    YkSpace* space = co->space;
    YKRT_GATE_OR_RETURN(space);
    if (co->state == YKRT_CORO_RUNNING) {
        return coro_reject(co, "cannot resume a coroutine that is already running");
    }
    if (space->hot_swap_txn_id != 0u) {
        return coro_reject(co, "cannot resume a coroutine during hot-replace");
    }
    if (co->state == YKRT_CORO_CREATED && co->cancel_requested != 0u) {
        co->state = YKRT_CORO_CANCELLED;
        coro_release_execution(co);
        return YK_OK;
    }

    ykrt_space_enter(space);
    ykrt_exec_swap(space, &co->parked);
    co->state = YKRT_CORO_RUNNING;
    ykrt_context_switch(&co->resumer, &co->self, 0);
    ykrt_exec_swap(space, &co->parked);
    ykrt_space_leave(space);

    if (!coro_is_terminal(co->state)) {
        return YK_OK;
    }
    coro_release_execution(co);
    return (co->state == YKRT_CORO_PANICKED) ? YK_ERR_PANIC : YK_OK;
}

YkStatus ykrt_coro_request_cancel(YkCoroutine* co) {
    if (co == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    if (!coro_on_owner_thread(co)) {
        return YK_ERR_DENIED;
    }
    if (!coro_is_terminal(co->state)) {
        co->cancel_requested = 1u;
    }
    return YK_OK;
}

YkStatus ykrt_coro_destroy(YkCoroutine* co) {
    if (co == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    if (!coro_on_owner_thread(co)) {
        return YK_ERR_DENIED;
    }
    if (!coro_is_terminal(co->state)) {
        if (co->state != YKRT_CORO_CREATED) {
            return coro_reject(co, "cannot destroy an unfinished coroutine; cancel it and let it finish cleanup first");
        }
        coro_release_execution(co);
    }
    free(co);
    return YK_OK;
}

YkCoroState ykrt_coro_state(const YkCoroutine* co) {
    return co->state;
}

void ykrt_coro_set_owner(YkCoroutine* co, void* owner) {
    co->owner = owner;
}

void* ykrt_coro_owner(const YkCoroutine* co) {
    return co->owner;
}

int ykrt_coro_cancel_requested(const YkCoroutine* co) {
    return co->cancel_requested != 0u;
}

YkCoroutine* ykrt_coro_current(const YkSpace* space) {
    return (space != NULL) ? space->exec.coroutine : NULL;
}

const char* ykrt_coro_suspend_blocker(const YkSpace* space) {
    const YkExecState* exec = &space->exec;
    if (exec->coroutine == NULL) {
        return "outside a coroutine";
    }
    if (space->in_finalizer || space->in_host_cleanup) {
        return "inside a finalizer or host cleanup";
    }
    if (exec->cleanup_running != 0u) {
        return "while running scope cleanup";
    }
    if (exec->native_depth != 0u || exec->active_callbacks != NULL || exec->unwind_top != exec->coroutine->base_entry) {
        return "across a host native call or callback";
    }
    if (exec->ctor_len != 0u) {
        return "while constructing an object";
    }
    if (exec->singleton_init_len != 0u) {
        return "while initializing an object singleton";
    }
    return NULL;
}

int ykrt_coro_can_suspend(const YkSpace* space) {
    return space != NULL && ykrt_coro_suspend_blocker(space) == NULL;
}

static YkCoroutine* coro_require_suspendable(YkSpace* space) {
    const char* blocker = ykrt_coro_suspend_blocker(space);
    if (blocker != NULL) {
        char msg[128];
        snprintf(msg, sizeof(msg), "cannot suspend %s", blocker);
        yk_panic(space, msg);
    }
    return space->exec.coroutine;
}

void ykrt_coro_check_cancelled(YkSpace* space) {
    YkCoroutine* co = coro_require_suspendable(space);
    if (co->cancel_requested != 0u) {
        coro_exit_cancelled(space, co);
    }
}

void ykrt_coro_suspend(YkSpace* space) {
    ykrt_coro_check_cancelled(space);
    YkCoroutine* co = space->exec.coroutine;
    coro_switch_out(co, YKRT_CORO_SUSPENDED);
    if (co->cancel_requested != 0u) {
        coro_exit_cancelled(space, co);
    }
}
