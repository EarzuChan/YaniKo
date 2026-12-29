#include "core/coro_internal.h"

#include <stdlib.h>
#include <string.h>
#include <windows.h>

/* 中心和生产端凭据都不包含空间、任务、GC 对象或脚本入口。队列借用登记表持有的引用 */
typedef struct YkCompletionHub {
    SRWLOCK lock;
    volatile LONG refs;
    int closed;
    HANDLE event;
    YkAsyncToken* head;
    YkAsyncToken* tail;
} YkCompletionHub;

typedef enum YkDeliveryState {
    YK_DELIVERY_OPEN,
    YK_DELIVERY_QUEUED,
    YK_DELIVERY_CLOSED
} YkDeliveryState;

struct YkAsyncToken {
    YkCompletionHub* hub;
    volatile LONG refs;
    uint64_t id;
    YkDeliveryState state;
    YkAsyncToken* prev;
    YkAsyncToken* next;
    YkHostCleanupFn release;
    void* payload;
};

static volatile LONG64 g_next_ticket;

static void release_hub(YkCompletionHub* hub) {
    if (InterlockedDecrement(&hub->refs) == 0)
        free(hub);
}

uint64_t yk_async_id(const YkAsyncToken* token) {
    return token ? token->id : 0;
}

void yk_async_retain(YkAsyncToken* token) {
    if (token)
        InterlockedIncrement(&token->refs);
}

void yk_async_release(YkAsyncToken* token) {
    if (token && InterlockedDecrement(&token->refs) == 0) {
        release_hub(token->hub);
        free(token);
    }
}

static YkCoroTicket** ticket_slot(YkCoroScheduler* scheduler, uint64_t id) {
    YkCoroTicket** slot = &scheduler->tickets[id & (scheduler->capacity - 1)];
    while (*slot && (*slot)->token->id != id)
        slot = &(*slot)->next;
    return slot;
}

static int ensure_hub(YkCoroScheduler* scheduler) {
    if (!scheduler->hub) {
        YkCompletionHub* hub = (YkCompletionHub*)calloc(1, sizeof(*hub));
        if (!hub)
            return 0;
        InitializeSRWLock(&hub->lock);
        hub->refs = 1;
        scheduler->hub = hub;
    }
    return 1;
}

YkStatus yk_space_completion_event(YkSpace* space, void** out_event) {
    YkStatus status = ykrt_coro_gate(space, 0);
    if (status != YK_OK)
        return status;
    if (!out_event)
        return YK_ERR_INVALID_ARG;
    *out_event = NULL;
    YkCoroScheduler* scheduler = ykrt_coro_scheduler(space);
    if (!scheduler || !ensure_hub(scheduler))
        return YK_ERR_OOM;
    YkCompletionHub* hub = scheduler->hub;
    AcquireSRWLockExclusive(&hub->lock);
    if (!hub->event)
        hub->event = CreateEventW(NULL, TRUE, hub->head != NULL, NULL);
    *out_event = hub->event;
    ReleaseSRWLockExclusive(&hub->lock);
    return *out_event ? YK_OK : YK_ERR_OOM;
}

static int reserve_ticket(YkCoroScheduler* scheduler) {
    if (!ensure_hub(scheduler))
        return 0;
    if (scheduler->stats.tickets < scheduler->capacity)
        return 1;
    size_t capacity = scheduler->capacity ? scheduler->capacity * 2 : 16;
    YkCoroTicket** tickets = (YkCoroTicket**)calloc(capacity, sizeof(*tickets));
    if (!tickets)
        return 0;
    for (size_t i = 0; i < scheduler->capacity; ++i) {
        YkCoroTicket* entry = scheduler->tickets[i];
        while (entry) {
            YkCoroTicket* next = entry->next;
            size_t slot = entry->token->id & (capacity - 1);
            entry->next = tickets[slot];
            tickets[slot] = entry;
            entry = next;
        }
    }
    free(scheduler->tickets);
    scheduler->tickets = tickets;
    scheduler->capacity = capacity;
    return 1;
}

YkStatus yk_async_create(YkSpace* space, void* resource, YkHostCleanupFn release, YkAsyncToken** out_token) {
    YkStatus status = ykrt_coro_gate(space, 0);
    if (status != YK_OK)
        return status;
    if (!out_token)
        return YK_ERR_INVALID_ARG;
    *out_token = NULL;
    YkCoroScheduler* scheduler = ykrt_coro_scheduler(space);
    if (!scheduler || !reserve_ticket(scheduler))
        return YK_ERR_OOM;
    YkAsyncToken* token = (YkAsyncToken*)calloc(1, sizeof(*token));
    YkCoroTicket* entry = (YkCoroTicket*)calloc(1, sizeof(*entry));
    if (!token || !entry) {
        free(token);
        free(entry);
        return YK_ERR_OOM;
    }
    /* 进程内不复用 id，其他空间与旧等待均不能命中本次登记 */
    LONG64 id = InterlockedIncrement64(&g_next_ticket);
    if (id <= 0) {
        free(token);
        free(entry);
        return YK_ERR_DENIED;
    }
    token->id = (uint64_t)id;
    token->hub = scheduler->hub;
    InterlockedIncrement(&token->hub->refs);
    token->refs = 2;
    entry->token = token;
    entry->resource = resource;
    entry->release = release;
    *ticket_slot(scheduler, token->id) = entry;
    ++scheduler->stats.tickets;
    *out_token = token;
    return YK_OK;
}

YkStatus yk_async_post(YkAsyncToken* token, void* payload, YkHostCleanupFn release) {
    if (!token)
        return YK_ERR_INVALID_ARG;
    YkCompletionHub* hub = token->hub;
    AcquireSRWLockExclusive(&hub->lock);
    YkStatus status = YK_ERR_DENIED;
    if (!hub->closed && token->state == YK_DELIVERY_OPEN) {
        token->state = YK_DELIVERY_QUEUED;
        token->payload = payload;
        token->release = release;
        token->prev = hub->tail;
        if (hub->tail)
            hub->tail->next = token;
        else {
            hub->head = token;
            if (hub->event)
                SetEvent(hub->event);
        }
        hub->tail = token;
        status = YK_OK;
    }
    ReleaseSRWLockExclusive(&hub->lock);
    return status;
}

static void unlink_locked(YkCompletionHub* hub, YkAsyncToken* token) {
    if (token->prev)
        token->prev->next = token->next;
    else
        hub->head = token->next;
    if (token->next)
        token->next->prev = token->prev;
    else
        hub->tail = token->prev;
    token->prev = NULL;
    token->next = NULL;
    if (hub->event && !hub->head)
        ResetEvent(hub->event);
}

void ykrt_coro_accept(YkCoroScheduler* scheduler) {
    YkCompletionHub* hub = scheduler->hub;
    if (!hub)
        return;
    AcquireSRWLockExclusive(&hub->lock);
    while (hub->head) {
        YkAsyncToken* token = hub->head;
        unlink_locked(hub, token);
        /* 在同一把锁内完成摘队和关闭生产端，签收后只剩原线程可操作载荷 */
        token->state = YK_DELIVERY_CLOSED;
        YkCoroTicket* entry = *ticket_slot(scheduler, token->id);
        entry->delivered = 1;
        if (entry->consumer)
            ykrt_coro_ready(scheduler, entry->consumer);
    }
    ReleaseSRWLockExclusive(&hub->lock);
}

YkCoroTicket* ykrt_coro_claim(YkTask* task, uint64_t id) {
    YkCoroScheduler* scheduler = task->scheduler;
    if (!scheduler->capacity)
        return NULL;
    YkCoroTicket* entry = *ticket_slot(scheduler, id);
    if (!entry || entry->consumer)
        return NULL;
    entry->consumer = task;
    return entry;
}

/* 在新的受保护入口中执行。失败仍由同一个退出路径归还登记资源与完成载荷 */
void ykrt_coro_convert(YkSpace* space, YkCoroTicket* ticket, void* result) {
    if (!ticket->delivered)
        yk_panic(space, "completion has not arrived");
    if (ticket->convert) {
        ++space->native_depth;
        YkStatus status = ticket->convert(space, ticket->resource, ticket->token->payload, result);
        --space->native_depth;
        if (status != YK_OK)
            yk_panic(space, "asynchronous result conversion failed");
    }
    const char* sig = ticket->binding->suspend_result;
    char error[512];
    if (ykrt_check_native_return(space, NULL, "<async>", sig, strlen(sig), result, error, sizeof(error)) != YK_OK)
        yk_panic(space, error);
}

void ykrt_coro_consume(YkSpace* space, YkCoroTicket* ticket) {
    YkCoroScheduler* scheduler = space->scheduler;
    YkAsyncToken* token = ticket->token;
    if (!ticket->delivered) {
        YkCompletionHub* hub = token->hub;
        AcquireSRWLockExclusive(&hub->lock);
        if (token->state == YK_DELIVERY_QUEUED)
            unlink_locked(hub, token);
        token->state = YK_DELIVERY_CLOSED;
        ReleaseSRWLockExclusive(&hub->lock);
    }

    *ticket_slot(scheduler, token->id) = ticket->next;
    --scheduler->stats.tickets;
    if (ticket->consumer)
        ticket->consumer->wait = NULL;

    /* 撤销、已签收和登记失败共用同一归还点。脱链与关门在任何宿主回调之前完成 */
    ykrt_run_host_cleanup(space, token->release, token->payload);
    ykrt_run_host_cleanup(space, ticket->release, ticket->resource);
    token->payload = NULL;
    token->release = NULL;
    ykrt_native_binding_release(ticket->binding);
    yk_async_release(token);
    free(ticket);
}

YkStatus yk_async_abandon(YkSpace* space, uint64_t id) {
    YkStatus status = ykrt_coro_gate(space, 0);
    if (status != YK_OK)
        return status;
    YkCoroScheduler* scheduler = space->scheduler;
    if (!scheduler || !scheduler->capacity)
        return YK_ERR_NOT_FOUND;
    YkCoroTicket* entry = *ticket_slot(scheduler, id);
    if (!entry)
        return YK_ERR_NOT_FOUND;
    if (entry->consumer)
        return YK_ERR_DENIED;
    ykrt_coro_consume(space, entry);
    return YK_OK;
}

void ykrt_coro_close_hub(YkSpace* space) {
    YkCoroScheduler* scheduler = space->scheduler;
    YkCompletionHub* hub = scheduler->hub;
    if (!hub)
        return;
    AcquireSRWLockExclusive(&hub->lock);
    hub->closed = 1;
    if (hub->event) {
        CloseHandle(hub->event);
        hub->event = NULL;
    }
    ReleaseSRWLockExclusive(&hub->lock);
    for (size_t i = 0; i < scheduler->capacity; ++i)
        while (scheduler->tickets[i])
            ykrt_coro_consume(space, scheduler->tickets[i]);
    free(scheduler->tickets);
    scheduler->tickets = NULL;
    scheduler->capacity = 0;
    scheduler->hub = NULL;
    release_hub(hub);
}
