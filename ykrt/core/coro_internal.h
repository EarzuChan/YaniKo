#ifndef YKRT_CORE_CORO_INTERNAL_H
#define YKRT_CORE_CORO_INTERNAL_H

#include "core/coro.h"
#include "core/space_internal.h"

/* 所有任务、等待和就绪队列都只由空间线程使用，跨线程数据封装在 completion.c */
typedef struct YkCoroTicket {
    struct YkCoroTicket* next;
    YkAsyncToken* token;
    YkTask* consumer;
    void* resource;
    YkHostCleanupFn release;
    YkAsyncConvertFn convert;
    YkNativeBinding* binding;
    int delivered;
} YkCoroTicket;

struct YkTask {
    struct YkCoroScheduler* scheduler;
    YkTask* prev;
    YkTask* next;
    YkTask* ready_prev;
    YkTask* ready_next;
    uint64_t deadline;
    uint64_t timer_order;
    uint32_t timer_index;
    int detached;
    int queued;
    int cancel_requested;
    YkTaskState state;
    YkCoroSignal signal;
    YkCoroTicket* wait;
    YkCoroFrame* top;
    YkCoroFrame* pending;
    YkCoroFrame* tail;
    /* 复合结果复用宿主值根，普通引用直接由任务持有 */
    YkValueRoot* value_root;
    uint32_t result_size;
    uint32_t result_align;
    int result_ref;
    void* result;
};

typedef struct YkCoroScheduler {
    YkTask* tasks;
    YkTask* ready_head;
    YkTask* ready_tail;
    YkTask* running;
    int resuming;
    YkTypedRoot native_result;
    YkTask** timers;
    uint32_t timer_count;
    uint32_t timer_capacity;
    uint64_t timer_order;
    YkClockFn clock;
    void* clock_data;
    struct YkCompletionHub* hub;
    YkCoroTicket** tickets;
    size_t capacity;
    size_t frame_limit;
    int closing;
    YkTaskStats stats;
} YkCoroScheduler;

static inline void* ykrt_coro_payload(YkCoroFrame* frame) {
    return (uint8_t*)frame + frame->payload_offset;
}

void ykrt_coro_scan_frame(YkCoroFrame* frame, YkRootVisitFn visit, void* ctx);
YkStatus ykrt_coro_gate(YkSpace* space, int require_idle);
YkCoroScheduler* ykrt_coro_scheduler(YkSpace* space);
void ykrt_coro_ready(YkCoroScheduler* scheduler, YkTask* task);
void ykrt_coro_accept(YkCoroScheduler* scheduler);
YkCoroTicket* ykrt_coro_claim(YkTask* task, uint64_t id);
void ykrt_coro_consume(YkSpace* space, YkCoroTicket* ticket);
void ykrt_coro_convert(YkSpace* space, YkCoroTicket* ticket, void* result);
int ykrt_coro_add_timer(YkSpace* space, YkTask* task, uint64_t delay);
void ykrt_coro_remove_timer(YkCoroScheduler* scheduler, YkTask* task);
void ykrt_coro_poll(YkSpace* space);
void ykrt_coro_close_hub(YkSpace* space);
#endif
