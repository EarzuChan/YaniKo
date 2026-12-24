#ifndef YKRT_CORO_COROUTINE_H
#define YKRT_CORO_COROUTINE_H

#include "yaniko/runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 有栈、非对称、协作式协程（B9-1）。一条原生执行栈同时承载 VM 与 AOT 调用，解释器帧另存于随执行切换的 VM 状态；
 * - 协程绑定创建线程，恢复方可以是宿主，也可以是同一空间的另一条协程，让出总是回到恢复方；
 * - 未结束的协程停放在所属空间，持有自己的根、执行版本与回卷边界；
 * - 本层不含调度策略，内部接口，不属于公开 ABI
 */

typedef struct YkCoroutine YkCoroutine;

typedef enum YkCoroState {
    YKRT_CORO_CREATED = 0,
    YKRT_CORO_RUNNING = 1,
    YKRT_CORO_SUSPENDED = 2,
    YKRT_CORO_FINISHED = 3,
    YKRT_CORO_CANCELLED = 4,
    YKRT_CORO_PANICKED = 5
} YkCoroState;

/* entry_ref 原样来自创建选项。C 入口仅供运行时内部承接脚本闭包，自身不得在挂起时仍处于其他空间的宿主入口中 */
typedef void (*YkCoroEntryFn)(YkSpace* space, void* arg, void* entry_ref);

/*
 * 协程内调用的宿主原生函数与外部 C 函数都运行在协程栈上，默认保留与 Windows 线程主栈一致；
 * 平台按需提交物理页，未触及的部分只占地址空间
 */
#define YKRT_CORO_DEFAULT_STACK_BYTES (1024u * 1024u)
#define YKRT_CORO_MIN_STACK_BYTES (64u * 1024u)

typedef struct YkCoroOptions {
    /* 0 表示默认大小；低于下限返回 YK_ERR_INVALID_ARG */
    size_t stack_bytes;
    /* 可选的托管入口引用（通常为闭包），从创建到结束一直是精确根 */
    void* entry_ref;
} YkCoroOptions;

/* 创建时即分配栈；失败返回 YK_ERR_OOM，不留下部分资源 */
YkStatus ykrt_coro_create(YkSpace* space, YkCoroEntryFn entry, void* arg, const YkCoroOptions* options, YkCoroutine** out);
/*
 * 运行到下一次让出或结束。返回 YK_ERR_PANIC 表示协程因 panic 结束；
 * 错误线程、正在运行、已结束、终结器或宿主清理回调内、热替换事务期间一律返回 YK_ERR_DENIED 且不改变协程状态
 */
YkStatus ykrt_coro_resume(YkCoroutine* co);
/* 仅登记取消请求；清理在协程下一次于原线程恢复时执行。重复请求与对已结束协程的请求均为空操作 */
YkStatus ykrt_coro_request_cancel(YkCoroutine* co);
/* 只接受尚未开始或已经结束的协程，暂停中的协程必须先取消并完成清理 */
YkStatus ykrt_coro_destroy(YkCoroutine* co);

YkCoroState ykrt_coro_state(const YkCoroutine* co);
/* 上层（调度器）的归属对象，本层只原样保存 */
void ykrt_coro_set_owner(YkCoroutine* co, void* owner);
void* ykrt_coro_owner(const YkCoroutine* co);
int ykrt_coro_cancel_requested(const YkCoroutine* co);
/* 空间当前正在运行的协程，不在协程中时返回空 */
YkCoroutine* ykrt_coro_current(const YkSpace* space);

/* 当前位置不能挂起的原因，可以挂起时返回空；canSuspend 查询与实际检查共用此判据 */
const char* ykrt_coro_suspend_blocker(const YkSpace* space);
int ykrt_coro_can_suspend(const YkSpace* space);
/*
 * 取消点：不允许挂起时 panic；观察到取消请求时执行登记的作用域清理并结束协程，不再返回；
 * 否则让出，恢复后再次检查取消请求
 */
void ykrt_coro_suspend(YkSpace* space);
/* 只检查取消请求、不让出的取消点 */
void ykrt_coro_check_cancelled(YkSpace* space);

#ifdef __cplusplus
}
#endif

#endif
