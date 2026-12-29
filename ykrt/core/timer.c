#include "core/coro_internal.h"

#include <stdlib.h>
#include <windows.h>

/* 时钟只在登记和存在待到期任务的轮询中读取 */
static uint64_t now_ms(YkSpace* space) {
    YkCoroScheduler* scheduler = space->scheduler;
    if (!scheduler->clock)
        return GetTickCount64();
    int previous = space->in_host_cleanup;
    space->in_host_cleanup = 1;
    uint64_t now = scheduler->clock(scheduler->clock_data);
    space->in_host_cleanup = previous;
    return now;
}

YkStatus yk_space_set_clock(YkSpace* space, YkClockFn clock, void* user_data) {
    YkStatus status = ykrt_coro_gate(space, 1);
    if (status != YK_OK)
        return status;
    YkCoroScheduler* scheduler = ykrt_coro_scheduler(space);
    if (!scheduler)
        return YK_ERR_OOM;
    if (scheduler->stats.active)
        return YK_ERR_DENIED;
    scheduler->clock = clock;
    scheduler->clock_data = clock ? user_data : NULL;
    return YK_OK;
}

/* 最小堆按截止时间和登记次序排序。任务保存从 1 开始的下标，取消无需扫描 */
static int earlier(const YkTask* a, const YkTask* b) {
    return a->deadline == b->deadline ? a->timer_order < b->timer_order : a->deadline < b->deadline;
}

static void place(YkCoroScheduler* scheduler, uint32_t index, YkTask* task) {
    scheduler->timers[index - 1] = task;
    task->timer_index = index;
}

static void sift_up(YkCoroScheduler* scheduler, uint32_t index, YkTask* task) {
    while (index > 1 && earlier(task, scheduler->timers[index / 2 - 1])) {
        place(scheduler, index, scheduler->timers[index / 2 - 1]);
        index /= 2;
    }
    place(scheduler, index, task);
}

int ykrt_coro_add_timer(YkSpace* space, YkTask* task, uint64_t delay) {
    YkCoroScheduler* scheduler = task->scheduler;
    if (scheduler->timer_count == scheduler->timer_capacity) {
        if (scheduler->timer_capacity > UINT32_MAX / 2)
            return 0;
        uint32_t capacity = scheduler->timer_capacity ? scheduler->timer_capacity * 2 : 8;
        YkTask** timers = (YkTask**)realloc(scheduler->timers, sizeof(*timers) * capacity);
        if (!timers)
            return 0;
        scheduler->timers = timers;
        scheduler->timer_capacity = capacity;
    }
    uint64_t now = now_ms(space);
    task->deadline = delay > UINT64_MAX - now ? UINT64_MAX : now + delay;
    task->timer_order = ++scheduler->timer_order;
    sift_up(scheduler, ++scheduler->timer_count, task);
    return 1;
}

void ykrt_coro_remove_timer(YkCoroScheduler* scheduler, YkTask* task) {
    uint32_t index = task->timer_index;
    if (!index)
        return;
    task->timer_index = 0;
    YkTask* last = scheduler->timers[--scheduler->timer_count];
    if (last == task)
        return;
    if (index > 1 && earlier(last, scheduler->timers[index / 2 - 1])) {
        sift_up(scheduler, index, last);
        return;
    }
    while (index <= scheduler->timer_count / 2) {
        uint32_t child = index * 2;
        if (child < scheduler->timer_count && earlier(scheduler->timers[child], scheduler->timers[child - 1]))
            ++child;
        if (!earlier(scheduler->timers[child - 1], last))
            break;
        place(scheduler, index, scheduler->timers[child - 1]);
        index = child;
    }
    place(scheduler, index, last);
}

static uint32_t poll_ready(YkSpace* space) {
    YkCoroScheduler* scheduler = space->scheduler;
    if (!scheduler)
        return UINT32_MAX;
    ykrt_coro_accept(scheduler);
    if (scheduler->timer_count) {
        uint64_t now = now_ms(space);
        while (scheduler->timer_count) {
            YkTask* first = scheduler->timers[0];
            if (first->deadline > now) {
                uint64_t delay = first->deadline - now;
                if (scheduler->ready_head)
                    return 0;
                return delay >= UINT32_MAX ? UINT32_MAX - 1 : (uint32_t)delay;
            }
            ykrt_coro_ready(scheduler, first);
        }
    }
    return scheduler->ready_head ? 0 : UINT32_MAX;
}

void ykrt_coro_poll(YkSpace* space) {
    (void)poll_ready(space);
}

YkStatus yk_space_next_timeout(YkSpace* space, uint32_t* out_ms) {
    YkStatus status = ykrt_coro_gate(space, 1);
    if (status != YK_OK)
        return status;
    if (!out_ms)
        return YK_ERR_INVALID_ARG;
    *out_ms = poll_ready(space);
    return YK_OK;
}
