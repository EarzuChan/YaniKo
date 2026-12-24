#ifndef YKRT_CORO_SCHEDULER_H
#define YKRT_CORO_SCHEDULER_H

#include "coro/completion.h"
#include "coro/coroutine.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 宿主驱动的单线程调度：只有先进先出就绪队列与异步完成签收，不含优先级、抢占或线程池；
 * 顺序仅是当前实现，不构成语言承诺；全部入口限创建线程调用，唯一例外是 ykrt_completion_post
 */

typedef struct YkScheduler YkScheduler;
typedef struct YkTask YkTask;

YkStatus ykrt_sched_create(YkSpace* space, const YkWakeSink* sink, YkScheduler** out);
/*
 * 取消全部任务并在当前线程跑完清理，随后关闭信箱并释放调度器；不等待任何外部操作；
 * 只能在调度循环之外调用，之后仍持有的任务句柄可继续查询结果，凭据可继续安全投递
 */
YkStatus ykrt_sched_close(YkScheduler* sched);

/* 新任务排到就绪队尾，不立即执行；out 可为空，非空时须以 ykrt_task_release 归还 */
YkStatus ykrt_sched_spawn(YkScheduler* sched, YkCoroEntryFn entry, void* arg, const YkCoroOptions* options, YkTask** out);
/*
 * 签收已到达的通知，并把此刻就绪的任务各恢复一次；本轮中新就绪的留到下一轮；
 * out_resumed 可为空，写入恢复次数。没有就绪任务时立即返回，由宿主决定如何等待唤醒
 */
YkStatus ykrt_sched_pump(YkScheduler* sched, uint32_t* out_resumed);
uint32_t ykrt_sched_unfinished_count(const YkScheduler* sched);
YkMailbox* ykrt_sched_mailbox(const YkScheduler* sched);

/* 等待中的任务立即转为就绪以便清理，无须外部操作完成；重复取消为空操作 */
YkStatus ykrt_task_cancel(YkTask* task);
YkCoroState ykrt_task_state(const YkTask* task);
void ykrt_task_release(YkTask* task);
/* 空间当前正在运行的任务，不在任务中时返回空 */
YkTask* ykrt_task_current(const YkSpace* space);

/* 以下在任务内调用，均为取消点 */
void ykrt_task_yield(YkSpace* space);
/*
 * 等待一份凭据并取走负载；凭据所有权在调用时转移，取消或不允许挂起时由本函数负责放弃；
 * 恢复时同时存在取消请求与已到达的结果，以取消为准
 */
void* ykrt_task_await(YkSpace* space, YkCompletion* completion, YkPayloadReleaseFn* out_release);

#ifdef __cplusplus
}
#endif

#endif
