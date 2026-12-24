#ifndef YKRT_CORO_COMPLETION_H
#define YKRT_CORO_COMPLETION_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 异步完成桥（B9-2）：工作线程只接触完成凭据、信箱与可独立释放的负载，不持有空间、脚本对象或执行栈；
 * 信箱与凭据都按引用计数存活，因此等待撤销、调度器关闭或空间销毁之后投递仍然安全，只会被拒绝
 */

typedef struct YkMailbox YkMailbox;
typedef struct YkCompletion YkCompletion;
typedef void (*YkPayloadReleaseFn)(void* data);

/* 信箱由空转为非空时在投递线程上调用 wake，只应唤起宿主循环；release 在最后一份引用消失时调用一次 */
typedef struct YkWakeSink {
    void* ctx;
    void (*wake)(void* ctx);
    void (*release)(void* ctx);
} YkWakeSink;

YkMailbox* ykrt_mailbox_create(const YkWakeSink* sink);
void ykrt_mailbox_release(YkMailbox* mailbox);

/* 一次性凭据，返回值归取件线程所有；每次等待各用一个，不复用编号，旧通知因此无从命中新的等待 */
YkCompletion* ykrt_completion_create(YkMailbox* mailbox);
void ykrt_completion_retain(YkCompletion* completion);
void ykrt_completion_release(YkCompletion* completion);
/*
 * 任意线程可调用，不进入空间也不恢复协程。负载所有权在调用时即转移：
 * 返回 1 表示已投递；返回 0 表示重复、已撤销或信箱已关闭，负载已在调用线程释放
 */
int ykrt_completion_post(YkCompletion* completion, void* data, YkPayloadReleaseFn release);

/* ---- 以下仅限取件线程 ---- */

typedef void (*YkCompletionArrivedFn)(void* waiter);
/* 按投递顺序签收全部通知；登记了等待者的凭据逐一回调，已放弃的凭据就地释放负载 */
void ykrt_mailbox_collect(YkMailbox* mailbox, YkCompletionArrivedFn arrived);
/* 关闭后一切投递被拒绝；此前已投递的照常签收，由凭据持有者取走或放弃 */
void ykrt_mailbox_close(YkMailbox* mailbox);

void ykrt_completion_set_waiter(YkCompletion* completion, void* waiter);
int ykrt_completion_arrived(const YkCompletion* completion);
/* 取走已签收的负载并交还凭据 */
void* ykrt_completion_consume(YkCompletion* completion, YkPayloadReleaseFn* out_release);
/* 放弃等待并交还凭据：未投递的此后被拒绝，已投递的负载释放一次 */
void ykrt_completion_discard(YkCompletion* completion);

#ifdef __cplusplus
}
#endif

#endif
