#include "core/coro_internal.h"

#include <stdlib.h>
#include <string.h>
#include <windows.h>

/* 中心和生产端凭据都不包含空间、任务、GC 对象或脚本入口。队列借用登记表持有的引用 */
typedef struct YkCompletionHub {
    SRWLOCK lock;
    volatile LONG refs;
    int closed;
    YkAsyncToken* head;
    YkAsyncToken* tail;
} YkCompletionHub;

typedef enum YkDeliveryState {
    YK_DELIVERY_OPEN,
    YK_DELIVERY_QUEUED,
    YK_DELIVERY_ACCEPTED,
    YK_DELIVERY_CLOSED
} YkDeliveryState;

struct YkAsyncToken {
    YkCompletionHub* hub;
    volatile LONG refs;
    uint64_t id;
    YkDeliveryState state;
    YkAsyncToken* prev;
    YkAsyncToken* next;
    int64_t value;
    YkHostCleanupFn release;
    void* payload;
};

static volatile LONG64 g_next_ticket;

static void release_hub(YkCompletionHub* hub) {
    if (InterlockedDecrement(&hub->refs) == 0)
        free(hub);
}

uint64_t ykrt_coro_token_id(const YkAsyncToken* token) {
    return token ? token->id : 0;
}

void ykrt_coro_token_retain(YkAsyncToken* token) {
    if (token)
        InterlockedIncrement(&token->refs);
}

void ykrt_coro_token_release(YkAsyncToken* token) {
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

static int reserve_ticket(YkCoroScheduler* scheduler) {
    if (!scheduler->hub) {
        YkCompletionHub* hub = (YkCompletionHub*)calloc(1, sizeof(*hub));
        if (!hub)
            return 0;
        InitializeSRWLock(&hub->lock);
        hub->refs = 1;
        scheduler->hub = hub;
    }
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

YkStatus ykrt_coro_token_create(YkSpace* space, YkHostCleanupFn release, void* resource, YkAsyncToken** out_token) {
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

YkStatus ykrt_coro_post(YkAsyncToken* token, int64_t value, YkHostCleanupFn release, void* payload) {
    if (!token)
        return YK_ERR_INVALID_ARG;
    YkCompletionHub* hub = token->hub;
    AcquireSRWLockExclusive(&hub->lock);
    YkStatus status = YK_ERR_DENIED;
    if (!hub->closed && token->state == YK_DELIVERY_OPEN) {
        token->state = YK_DELIVERY_QUEUED;
        token->value = value;
        token->payload = payload;
        token->release = release;
        token->prev = hub->tail;
        if (hub->tail)
            hub->tail->next = token;
        else
            hub->head = token;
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
}

void ykrt_coro_accept(YkCoroScheduler* scheduler) {
    YkCompletionHub* hub = scheduler->hub;
    if (!hub)
        return;
    AcquireSRWLockExclusive(&hub->lock);
    while (hub->head) {
        YkAsyncToken* token = hub->head;
        unlink_locked(hub, token);
        token->state = YK_DELIVERY_ACCEPTED;
        YkCoroTicket* entry = *ticket_slot(scheduler, token->id);
        entry->delivered = 1;
        if (entry->consumer)
            ykrt_coro_ready(scheduler, entry->consumer);
    }
    ReleaseSRWLockExclusive(&hub->lock);
}

YkCoroTicket* ykrt_coro_claim(YkCoroTask* task, uint64_t id) {
    YkCoroScheduler* scheduler = task->scheduler;
    if (!scheduler->capacity)
        return NULL;
    YkCoroTicket* entry = *ticket_slot(scheduler, id);
    if (!entry || entry->consumer)
        return NULL;
    entry->consumer = task;
    return entry;
}

void ykrt_coro_consume(YkSpace* space, YkCoroTicket* ticket, void* result) {
    YkCoroScheduler* scheduler = space->scheduler;
    YkAsyncToken* token = ticket->token;
    YkCompletionHub* hub = token->hub;
    AcquireSRWLockExclusive(&hub->lock);
    if (token->state == YK_DELIVERY_QUEUED)
        unlink_locked(hub, token);
    token->state = YK_DELIVERY_CLOSED;
    ReleaseSRWLockExclusive(&hub->lock);

    *ticket_slot(scheduler, token->id) = ticket->next;
    --scheduler->stats.tickets;
    if (ticket->consumer)
        ticket->consumer->wait = NULL;
    if (result)
        memcpy(result, &token->value, sizeof(token->value));

    /* 撤销、已签收和登记失败共用同一归还点。脱链与关门在任何宿主回调之前完成 */
    ykrt_run_host_cleanup(space, token->release, token->payload);
    ykrt_run_host_cleanup(space, ticket->release, ticket->resource);
    token->payload = NULL;
    token->release = NULL;
    ykrt_coro_token_release(token);
    free(ticket);
}

YkStatus ykrt_coro_token_abandon(YkSpace* space, uint64_t id) {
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
    ykrt_coro_consume(space, entry, NULL);
    return YK_OK;
}

void ykrt_coro_close_hub(YkSpace* space) {
    YkCoroScheduler* scheduler = space->scheduler;
    YkCompletionHub* hub = scheduler->hub;
    if (!hub)
        return;
    AcquireSRWLockExclusive(&hub->lock);
    hub->closed = 1;
    ReleaseSRWLockExclusive(&hub->lock);
    for (size_t i = 0; i < scheduler->capacity; ++i)
        while (scheduler->tickets[i])
            ykrt_coro_consume(space, scheduler->tickets[i], NULL);
    free(scheduler->tickets);
    scheduler->tickets = NULL;
    scheduler->capacity = 0;
    scheduler->hub = NULL;
    release_hub(hub);
}
