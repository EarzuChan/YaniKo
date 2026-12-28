#ifndef YKRT_CORE_CORO_INTERNAL_H
#define YKRT_CORE_CORO_INTERNAL_H

#include "core/coro.h"
#include "core/space_internal.h"

/* 所有任务、等待和就绪队列都只由空间线程使用，跨线程数据封装在 completion.c */
typedef struct YkCoroFrame {
    YkObjHeader header;
    struct YkCoroFrame* parent;
    const YkCoroFrameDesc* desc;
    YkVmVersionHeader* vm_version;
    uint32_t inst_id;
    uint32_t payload_offset;
} YkCoroFrame;

typedef struct YkCoroTicket {
    struct YkCoroTicket* next;
    YkAsyncToken* token;
    YkCoroTask* consumer;
    void* resource;
    YkHostCleanupFn release;
    int delivered;
} YkCoroTicket;

struct YkCoroTask {
    struct YkCoroScheduler* scheduler;
    YkCoroTask* prev;
    YkCoroTask* next;
    YkCoroTask* ready_prev;
    YkCoroTask* ready_next;
    int queued;
    int cancel_requested;
    YkTaskState state;
    YkCoroSignal signal;
    YkCoroTicket* wait;
    YkCoroFrame* top;
    YkCoroFrame* pending;
    YkCoroFrame* tail;
    /* 结果含引用时，扫描描述符的所属版本与结果同寿命 */
    YkVmVersionHeader* result_version;
    uint32_t result_inst_id;
    YkCoroValue result_layout;
    void* result;
};

typedef struct YkCoroScheduler {
    YkCoroTask* tasks;
    YkCoroTask* ready_head;
    YkCoroTask* ready_tail;
    YkCoroTask* running;
    struct YkCompletionHub* hub;
    YkCoroTicket** tickets;
    size_t capacity;
    size_t frame_limit;
    int closing;
    YkCoroStats stats;
} YkCoroScheduler;

static inline void* ykrt_coro_payload(YkCoroFrame* frame) {
    return (uint8_t*)frame + frame->payload_offset;
}

void ykrt_coro_scan_frame(YkCoroFrame* frame, YkRootVisitFn visit, void* ctx);
YkStatus ykrt_coro_gate(YkSpace* space, int require_idle);
YkCoroScheduler* ykrt_coro_scheduler(YkSpace* space);
void ykrt_coro_ready(YkCoroScheduler* scheduler, YkCoroTask* task);
void ykrt_coro_accept(YkCoroScheduler* scheduler);
YkCoroTicket* ykrt_coro_claim(YkCoroTask* task, uint64_t id);
void ykrt_coro_consume(YkSpace* space, YkCoroTicket* ticket, void* result);
void ykrt_coro_close_hub(YkSpace* space);
#endif
