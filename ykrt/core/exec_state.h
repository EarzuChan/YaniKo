#ifndef YKRT_CORE_EXEC_STATE_H
#define YKRT_CORE_EXEC_STATE_H

#include "core/vm_bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 执行状态与空间共享状态的分界：
 * - YkExecState 收拢一条执行独有的状态，全部字段随切换整体换入换出，新增同类字段放进来即自动参与切换；
 * - YkSpace 的其余字段（堆、模块、绑定、契约、热替换事务）由空间内全部执行共享；
 * - owner_thread_id / pinned_thread_id 属于线程门禁，由最外层宿主入口持有，不随执行切换
 */

struct YkUnwindEntry;
struct YkActiveCallbackCall;
struct YkCoroutine;

/* 已进入作用域的清理登记：ref 是该清理所需的托管对象，登记期间作为精确根 */
typedef void (*YkScopeCleanupFn)(YkSpace* space, void* data, void* ref);
typedef struct YkScopeCleanup {
    YkScopeCleanupFn run;
    void* data;
    void* ref;
} YkScopeCleanup;

typedef struct YkExecState {
    YkFrame* top_frame;
    struct YkUnwindEntry* unwind_top;
    struct YkActiveCallbackCall* active_callbacks;
    uint32_t enter_depth;
    uint32_t native_depth;
    uintptr_t stack_low_limit;
    uintptr_t stack_high_limit;
    /* 单例初始化状态栈（panic 回卷时标记为永久失败） */
    YkSingletonSlot** singleton_init_stack;
    uint32_t singleton_init_len;
    uint32_t singleton_init_cap;
    /* 未完成的构造调用（D12）：回卷越过登记时对象标记为构造失败；栈中对象同时是 GC 根 */
    YkObjHeader** ctor_stack;
    uint32_t ctor_len;
    uint32_t ctor_cap;
    /* 取消时须逆序执行的作用域清理；panic 回卷只截断，不执行 */
    YkScopeCleanup* cleanups;
    uint32_t cleanup_len;
    uint32_t cleanup_cap;
    uint32_t cleanup_running;
    /* 所属协程及其入口引用；宿主线程自身的执行两者均为空 */
    struct YkCoroutine* coroutine;
    void* entry_ref;
} YkExecState;

/* 未装入空间的一份执行状态：暂停的协程，或正在运行的协程的恢复方 */
typedef struct YkParkedExec {
    YkExecState core;
    YkVmExecSlot vm;
    struct YkParkedExec* prev;
    struct YkParkedExec* next;
} YkParkedExec;

/* 挂入与摘出空间的停放链表；链表上的执行参与精确根扫描、版本保活与热替换依赖核对 */
void ykrt_exec_park(YkSpace* space, YkParkedExec* parked);
void ykrt_exec_unpark(YkSpace* space, YkParkedExec* parked);
/* 将空间当前执行与停放的执行互换，双方保持各自的全部状态 */
void ykrt_exec_swap(YkSpace* space, YkParkedExec* parked);
/* 释放一份已结束执行的存储，不执行其中的清理登记 */
void ykrt_exec_dispose(YkParkedExec* parked);
void ykrt_exec_free_storage(YkExecState* exec);

void ykrt_cleanup_push(YkSpace* space, YkScopeCleanupFn run, void* data, void* ref);
/* 丢弃最近一次登记而不执行，用于作用域自行完成善后的正常退出 */
void ykrt_cleanup_drop(YkSpace* space);
/* 逆序执行登记直到只剩 watermark 项；每项先摘除再执行，因此清理自身失败或重复请求都不会二次执行 */
void ykrt_cleanup_run_to(YkSpace* space, uint32_t watermark);

#ifdef __cplusplus
}
#endif

#endif
