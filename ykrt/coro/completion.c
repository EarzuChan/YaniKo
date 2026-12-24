#include "coro/completion.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <windows.h>

#define COMPLETION_PENDING 0L
#define COMPLETION_POSTED 1L
#define COMPLETION_REVOKED 2L

struct YkMailbox {
    volatile long refs;
    /* 未签收通知的后进先出链表头；关闭后固定为哨兵 */
    void* volatile head;
    YkWakeSink sink;
};

struct YkCompletion {
    volatile long refs;
    volatile long state;
    YkMailbox* mailbox;
    /* 由投递方在入箱前写入，入箱后归取件线程 */
    struct YkCompletion* next;
    void* data;
    YkPayloadReleaseFn release_data;
    /* 仅取件线程访问 */
    void* waiter;
    uint8_t arrived;
    uint8_t discarded;
};

static uint8_t g_mailbox_closed_tag;
#define MAILBOX_CLOSED ((void*)&g_mailbox_closed_tag)

static void release_payload(YkCompletion* completion) {
    void* data = completion->data;
    YkPayloadReleaseFn release = completion->release_data;
    completion->data = NULL;
    completion->release_data = NULL;
    if (release != NULL) {
        release(data);
    }
}

YkMailbox* ykrt_mailbox_create(const YkWakeSink* sink) {
    YkMailbox* mailbox = (YkMailbox*)calloc(1u, sizeof(YkMailbox));
    if (mailbox != NULL) {
        mailbox->refs = 1L;
        if (sink != NULL) {
            mailbox->sink = *sink;
        }
    }
    return mailbox;
}

void ykrt_mailbox_release(YkMailbox* mailbox) {
    if (mailbox == NULL || InterlockedDecrement(&mailbox->refs) != 0L) {
        return;
    }
    if (mailbox->sink.release != NULL) {
        mailbox->sink.release(mailbox->sink.ctx);
    }
    free(mailbox);
}

YkCompletion* ykrt_completion_create(YkMailbox* mailbox) {
    YkCompletion* completion = (YkCompletion*)calloc(1u, sizeof(YkCompletion));
    if (completion != NULL) {
        completion->refs = 1L;
        completion->mailbox = mailbox;
        InterlockedIncrement(&mailbox->refs);
    }
    return completion;
}

void ykrt_completion_retain(YkCompletion* completion) {
    InterlockedIncrement(&completion->refs);
}

void ykrt_completion_release(YkCompletion* completion) {
    if (completion == NULL || InterlockedDecrement(&completion->refs) != 0L) {
        return;
    }
    ykrt_mailbox_release(completion->mailbox);
    free(completion);
}

int ykrt_completion_post(YkCompletion* completion, void* data, YkPayloadReleaseFn release) {
    if (InterlockedCompareExchange(&completion->state, COMPLETION_POSTED, COMPLETION_PENDING) != COMPLETION_PENDING) {
        if (release != NULL) {
            release(data);
        }
        return 0;
    }
    completion->data = data;
    completion->release_data = release;
    /* 信箱中的一份引用，签收时归还 */
    ykrt_completion_retain(completion);
    YkMailbox* mailbox = completion->mailbox;
    void* head = InterlockedCompareExchangePointer(&mailbox->head, NULL, NULL);
    for (;;) {
        if (head == MAILBOX_CLOSED) {
            release_payload(completion);
            ykrt_completion_release(completion);
            return 0;
        }
        completion->next = (YkCompletion*)head;
        void* seen = InterlockedCompareExchangePointer(&mailbox->head, completion, head);
        if (seen == head) {
            break;
        }
        head = seen;
    }
    /* 入箱后凭据可能立即被签收；调用方自己的引用保证信箱在唤醒期间存活 */
    if (head == NULL && mailbox->sink.wake != NULL) {
        mailbox->sink.wake(mailbox->sink.ctx);
    }
    return 1;
}

static YkCompletion* take_in_order(YkMailbox* mailbox, void* replacement) {
    YkCompletion* cur = (YkCompletion*)InterlockedExchangePointer(&mailbox->head, replacement);
    YkCompletion* ordered = NULL;
    while (cur != NULL) {
        YkCompletion* next = cur->next;
        cur->next = ordered;
        ordered = cur;
        cur = next;
    }
    return ordered;
}

static void accept_all(YkCompletion* list, YkCompletionArrivedFn arrived) {
    while (list != NULL) {
        YkCompletion* cur = list;
        list = cur->next;
        cur->next = NULL;
        cur->arrived = 1u;
        void* waiter = cur->waiter;
        cur->waiter = NULL;
        if (cur->discarded != 0u) {
            release_payload(cur);
        } else if (waiter != NULL && arrived != NULL) {
            arrived(waiter);
        }
        ykrt_completion_release(cur);
    }
}

void ykrt_mailbox_collect(YkMailbox* mailbox, YkCompletionArrivedFn arrived) {
    /* 先只读探测，空闲轮询不改写共享缓存行 */
    void* head = InterlockedCompareExchangePointer(&mailbox->head, NULL, NULL);
    if (head != NULL && head != MAILBOX_CLOSED) {
        accept_all(take_in_order(mailbox, NULL), arrived);
    }
}

void ykrt_mailbox_close(YkMailbox* mailbox) {
    if (InterlockedCompareExchangePointer(&mailbox->head, NULL, NULL) != MAILBOX_CLOSED) {
        accept_all(take_in_order(mailbox, MAILBOX_CLOSED), NULL);
    }
}

void ykrt_completion_set_waiter(YkCompletion* completion, void* waiter) {
    completion->waiter = waiter;
}

int ykrt_completion_arrived(const YkCompletion* completion) {
    return completion->arrived != 0u;
}

void* ykrt_completion_consume(YkCompletion* completion, YkPayloadReleaseFn* out_release) {
    void* data = completion->data;
    *out_release = completion->release_data;
    completion->data = NULL;
    completion->release_data = NULL;
    ykrt_completion_release(completion);
    return data;
}

void ykrt_completion_discard(YkCompletion* completion) {
    completion->waiter = NULL;
    completion->discarded = 1u;
    if (InterlockedCompareExchange(&completion->state, COMPLETION_REVOKED, COMPLETION_PENDING) == COMPLETION_POSTED && completion->arrived != 0u) {
        release_payload(completion);
    }
    ykrt_completion_release(completion);
}
