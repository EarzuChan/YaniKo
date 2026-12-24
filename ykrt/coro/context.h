#ifndef YKRT_CORO_CONTEXT_H
#define YKRT_CORO_CONTEXT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 平台层接口：只管执行栈与机器上下文，不认识空间、协程状态、根与调度；
 * 每个平台实现须保证：
 * - 切换保存并恢复平台 ABI 规定的全部非易失寄存器、栈指针、返回地址与浮点控制状态，浮点异常标志等易失状态不保留；
 * - 目标栈满足平台对齐要求，栈底以下紧邻不可访问的保护页；
 * - 切换同时更新平台与工具对“当前线程栈范围”的认知（ykrt_stack_current，Windows 上为 TEB 栈界）；
 * - 只在同一线程内切换，切换过程不持锁、不分配内存
 */

typedef struct YkStackRegion {
    /* 整段保留区（含保护页）与可用区 [low, high) */
    void* reserve_base;
    size_t reserve_bytes;
    uintptr_t low;
    uintptr_t high;
} YkStackRegion;

/* 可用大小向上取整到页；失败返回 0 且不留下部分资源 */
int ykrt_stack_reserve(YkStackRegion* out, size_t usable_bytes);
/* 调用方必须已离开该栈 */
void ykrt_stack_release(YkStackRegion* stack);

typedef void (*YkContextEntryFn)(void* arg);

typedef struct YkContext {
    void* sp;
    /* 所在的协程栈；为空表示线程原生栈 */
    const YkStackRegion* stack;
    /* 消毒器的纤程记录，未启用消毒器时不使用 */
    void* sanitizer_fiber;
    void* sanitizer_fake_stack;
} YkContext;

/* 让 ctx 首次被切入时在 stack 顶部以 entry(arg) 开始执行；entry 不得返回，须以最后一次切换离开 */
void ykrt_context_prepare(YkContext* ctx, const YkStackRegion* stack, YkContextEntryFn entry, void* arg);
/* 保存当前上下文到 from 并切入 to；is_final 非 0 表示 from 不会再被切回 */
void ykrt_context_switch(YkContext* from, YkContext* to, int is_final);
/* ctx 所在栈已不再使用，释放其工具侧记录；须在另一条栈上调用 */
void ykrt_context_discard(YkContext* ctx);

/* 当前线程正在使用的协程栈，位于线程原生栈时返回空 */
const YkStackRegion* ykrt_stack_current(void);

#ifdef __cplusplus
}
#endif

#endif
