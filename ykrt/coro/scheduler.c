#include "coro/scheduler.h"

#include "core/space_internal.h"

#include <stdlib.h>
#include <windows.h>

struct YkTask {
    YkScheduler* sched;
    /* 结束后为空，结果转存到 outcome */
    YkCoroutine* co;
    YkCoroState outcome;
    /* 调度器与外部句柄各持一份；调度器释放后只剩句柄 */
    uint32_t refs;
    uint8_t ready;
    YkTask* ready_next;
    YkTask* prev;
    YkTask* next;
};

struct YkScheduler {
    YkSpace* space;
    uint32_t thread_id;
    YkMailbox* mailbox;
    YkTask* ready_head;
    YkTask* ready_tail;
    YkTask* tasks;
    uint32_t task_count;
    uint8_t pumping;
    uint8_t closing;
};

static int sched_on_owner_thread(const YkScheduler* sched) {
    return (uint32_t)GetCurrentThreadId() == sched->thread_id;
}

static void task_make_ready(YkTask* task) {
    YkScheduler* sched = task->sched;
    if (task->ready != 0u || task->co == NULL) {
        return;
    }
    task->ready = 1u;
    task->ready_next = NULL;
    if (sched->ready_tail != NULL) {
        sched->ready_tail->ready_next = task;
    } else {
        sched->ready_head = task;
    }
    sched->ready_tail = task;
}

static void waiter_arrived(void* waiter) {
    task_make_ready((YkTask*)waiter);
}

void ykrt_task_release(YkTask* task) {
    if (task != NULL && --task->refs == 0u) {
        free(task);
    }
}

static void task_retire(YkTask* task) {
    YkScheduler* sched = task->sched;
    task->outcome = ykrt_coro_state(task->co);
    ykrt_coro_destroy(task->co);
    task->co = NULL;
    if (task->prev != NULL) {
        task->prev->next = task->next;
    } else {
        sched->tasks = task->next;
    }
    if (task->next != NULL) {
        task->next->prev = task->prev;
    }
    --sched->task_count;
    task->sched = NULL;
    ykrt_task_release(task);
}

YkStatus ykrt_sched_create(YkSpace* space, const YkWakeSink* sink, YkScheduler** out) {
    if (space == NULL || out == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    *out = NULL;
    YKRT_GATE_OR_RETURN(space);
    YkScheduler* sched = (YkScheduler*)calloc(1u, sizeof(YkScheduler));
    YkMailbox* mailbox = (sched != NULL) ? ykrt_mailbox_create(sink) : NULL;
    if (mailbox == NULL) {
        free(sched);
        ykrt_space_set_error(space, "out of memory creating a coroutine scheduler");
        return YK_ERR_OOM;
    }
    sched->space = space;
    sched->thread_id = (uint32_t)GetCurrentThreadId();
    sched->mailbox = mailbox;
    *out = sched;
    return YK_OK;
}

YkStatus ykrt_sched_spawn(YkScheduler* sched, YkCoroEntryFn entry, void* arg, const YkCoroOptions* options, YkTask** out) {
    if (out != NULL) {
        *out = NULL;
    }
    if (sched == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    if (!sched_on_owner_thread(sched)) {
        return YK_ERR_DENIED;
    }
    if (sched->closing != 0u) {
        ykrt_space_set_error(sched->space, "cannot start a task while its scheduler is closing");
        return YK_ERR_DENIED;
    }
    YkTask* task = (YkTask*)calloc(1u, sizeof(YkTask));
    if (task == NULL) {
        ykrt_space_set_error(sched->space, "out of memory creating a task");
        return YK_ERR_OOM;
    }
    YkStatus st = ykrt_coro_create(sched->space, entry, arg, options, &task->co);
    if (st != YK_OK) {
        free(task);
        return st;
    }
    ykrt_coro_set_owner(task->co, task);
    task->sched = sched;
    task->refs = (out != NULL) ? 2u : 1u;
    task->next = sched->tasks;
    if (sched->tasks != NULL) {
        sched->tasks->prev = task;
    }
    sched->tasks = task;
    ++sched->task_count;
    task_make_ready(task);
    if (out != NULL) {
        *out = task;
    }
    return YK_OK;
}

YkStatus ykrt_sched_pump(YkScheduler* sched, uint32_t* out_resumed) {
    if (out_resumed != NULL) {
        *out_resumed = 0u;
    }
    if (sched == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    if (!sched_on_owner_thread(sched)) {
        return YK_ERR_DENIED;
    }
    if (sched->pumping != 0u) {
        ykrt_space_set_error(sched->space, "coroutine scheduler is already running");
        return YK_ERR_DENIED;
    }
    sched->pumping = 1u;
    ykrt_mailbox_collect(sched->mailbox, waiter_arrived);
    /* 整批摘下本轮就绪队列，任务让出后进入下一轮，避免单轮无限运行 */
    YkTask* batch = sched->ready_head;
    sched->ready_head = NULL;
    sched->ready_tail = NULL;
    uint32_t resumed = 0u;
    YkStatus result = YK_OK;
    while (batch != NULL) {
        YkTask* task = batch;
        batch = task->ready_next;
        task->ready_next = NULL;
        task->ready = 0u;
        YkStatus st = (result == YK_OK) ? ykrt_coro_resume(task->co) : result;
        if (st != YK_OK && st != YK_ERR_PANIC) {
            /* 空间此刻不允许执行脚本：协程状态未变，连同本批剩余任务按原次序留待下一轮 */
            result = st;
            task_make_ready(task);
            continue;
        }
        ++resumed;
        if (ykrt_coro_state(task->co) != YKRT_CORO_SUSPENDED) {
            task_retire(task);
        }
    }
    sched->pumping = 0u;
    if (out_resumed != NULL) {
        *out_resumed = resumed;
    }
    return result;
}

YkStatus ykrt_task_cancel(YkTask* task) {
    if (task == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    if (task->co == NULL) {
        return YK_OK;
    }
    YkStatus st = ykrt_coro_request_cancel(task->co);
    if (st == YK_OK && ykrt_coro_state(task->co) != YKRT_CORO_RUNNING) {
        task_make_ready(task);
    }
    return st;
}

YkStatus ykrt_sched_close(YkScheduler* sched) {
    if (sched == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    if (!sched_on_owner_thread(sched)) {
        return YK_ERR_DENIED;
    }
    if (sched->pumping != 0u) {
        ykrt_space_set_error(sched->space, "cannot close a coroutine scheduler while it is running");
        return YK_ERR_DENIED;
    }
    sched->closing = 1u;
    while (sched->tasks != NULL) {
        for (YkTask* task = sched->tasks; task != NULL; task = task->next) {
            ykrt_task_cancel(task);
        }
        YkStatus st = ykrt_sched_pump(sched, NULL);
        if (st != YK_OK) {
            sched->closing = 0u;
            return st;
        }
    }
    ykrt_mailbox_close(sched->mailbox);
    ykrt_mailbox_release(sched->mailbox);
    free(sched);
    return YK_OK;
}

uint32_t ykrt_sched_unfinished_count(const YkScheduler* sched) {
    return sched->task_count;
}

YkMailbox* ykrt_sched_mailbox(const YkScheduler* sched) {
    return sched->mailbox;
}

YkCoroState ykrt_task_state(const YkTask* task) {
    return (task->co != NULL) ? ykrt_coro_state(task->co) : task->outcome;
}

YkTask* ykrt_task_current(const YkSpace* space) {
    const YkCoroutine* co = ykrt_coro_current(space);
    return (co != NULL) ? (YkTask*)ykrt_coro_owner(co) : NULL;
}

static YkTask* require_current_task(YkSpace* space) {
    YkTask* task = ykrt_task_current(space);
    if (task == NULL) {
        yk_panic(space, "cannot suspend outside a coroutine");
    }
    return task;
}

void ykrt_task_yield(YkSpace* space) {
    YkTask* task = require_current_task(space);
    ykrt_coro_check_cancelled(space);
    task_make_ready(task);
    ykrt_coro_suspend(space);
}

static void discard_wait(YkSpace* space, void* data, void* ref) {
    (void)space;
    (void)ref;
    ykrt_completion_discard((YkCompletion*)data);
}

void* ykrt_task_await(YkSpace* space, YkCompletion* completion, YkPayloadReleaseFn* out_release) {
    YkTask* task = ykrt_task_current(space);
    if (task == NULL || !ykrt_coro_can_suspend(space)) {
        /* 随后的检查必然 panic，而 panic 不执行清理登记，须先交还凭据 */
        ykrt_completion_discard(completion);
        require_current_task(space);
        ykrt_coro_check_cancelled(space);
    }
    /* 撤销等待是最内层的作用域清理，与脚本的清理登记共用同一逆序 */
    ykrt_cleanup_push(space, discard_wait, completion, NULL);
    ykrt_coro_check_cancelled(space);
    while (!ykrt_completion_arrived(completion)) {
        ykrt_completion_set_waiter(completion, task);
        ykrt_coro_suspend(space);
    }
    ykrt_cleanup_drop(space);
    return ykrt_completion_consume(completion, out_release);
}
