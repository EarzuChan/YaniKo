/* Linux 验证后端：mmap 栈与保护页、消毒器纤程注解，机器相关部分在各架构汇编中 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "coro/context.h"

#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__aarch64__)
void ykrt_context_swap_aarch64(void** from_sp, void* to_sp);
void* ykrt_context_frame_aarch64(void* stack_high, YkContextEntryFn entry, void* arg);
#define context_swap ykrt_context_swap_aarch64
#define context_frame ykrt_context_frame_aarch64
#else
#error "No verified context switch backend for this architecture"
#endif

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define YKRT_CONTEXT_ASAN 1
#endif
#if __has_feature(thread_sanitizer)
#define YKRT_CONTEXT_TSAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(YKRT_CONTEXT_ASAN)
#define YKRT_CONTEXT_ASAN 1
#endif
#if defined(__SANITIZE_THREAD__) && !defined(YKRT_CONTEXT_TSAN)
#define YKRT_CONTEXT_TSAN 1
#endif

#ifdef YKRT_CONTEXT_ASAN
#include <pthread.h>
#include <sanitizer/asan_interface.h>
#include <sanitizer/common_interface_defs.h>
#endif
#ifdef YKRT_CONTEXT_TSAN
#include <sanitizer/tsan_interface.h>
#endif

static _Thread_local const YkStackRegion* t_current_stack;

const YkStackRegion* ykrt_stack_current(void) {
    return t_current_stack;
}

int ykrt_stack_reserve(YkStackRegion* out, size_t usable_bytes) {
    memset(out, 0, sizeof(*out));
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    if (usable_bytes == 0u || usable_bytes > SIZE_MAX - 2u * page) {
        return 0;
    }
    size_t usable = (usable_bytes + page - 1u) & ~(page - 1u);
    size_t total = usable + page;
    /* 整段先以不可访问方式保留，再放开可用区：保护页从未可写，物理页在首次触碰时才提交 */
    void* base = mmap(NULL, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED) {
        return 0;
    }
    if (mprotect((uint8_t*)base + page, usable, PROT_READ | PROT_WRITE) != 0) {
        munmap(base, total);
        return 0;
    }
    out->reserve_base = base;
    out->reserve_bytes = total;
    out->low = (uintptr_t)base + page;
    out->high = out->low + usable;
    return 1;
}

void ykrt_stack_release(YkStackRegion* stack) {
    if (stack->reserve_base == NULL) {
        return;
    }
#ifdef YKRT_CONTEXT_ASAN
    /* 被放弃的帧不会逐个退出，须清除其红区标记，避免地址复用后误报 */
    __asan_unpoison_memory_region((const void*)stack->low, stack->high - stack->low);
#endif
    munmap(stack->reserve_base, stack->reserve_bytes);
    memset(stack, 0, sizeof(*stack));
}

typedef struct StartRecord {
    YkContextEntryFn entry;
    void* arg;
} StartRecord;

/* 新栈上的第一段 C 代码：先完成工具侧的切换登记，再进入上层入口 */
static void context_start(void* arg) {
#ifdef YKRT_CONTEXT_ASAN
    __sanitizer_finish_switch_fiber(NULL, NULL, NULL);
#endif
    StartRecord rec = *(const StartRecord*)arg;
    rec.entry(rec.arg);
}

void ykrt_context_prepare(YkContext* ctx, const YkStackRegion* stack, YkContextEntryFn entry, void* arg) {
    memset(ctx, 0, sizeof(*ctx));
    uintptr_t top = (stack->high - sizeof(StartRecord)) & ~(uintptr_t)15u;
    StartRecord* rec = (StartRecord*)top;
    rec->entry = entry;
    rec->arg = arg;
    ctx->sp = context_frame((void*)top, context_start, rec);
    ctx->stack = stack;
#ifdef YKRT_CONTEXT_TSAN
    ctx->sanitizer_fiber = __tsan_create_fiber(0u);
#endif
}

#ifdef YKRT_CONTEXT_ASAN
static void thread_stack_bounds(const void** out_bottom, size_t* out_size) {
    static _Thread_local void* t_bottom;
    static _Thread_local size_t t_size;
    if (t_size == 0u) {
        pthread_attr_t attr;
        if (pthread_getattr_np(pthread_self(), &attr) == 0) {
            pthread_attr_getstack(&attr, &t_bottom, &t_size);
            pthread_attr_destroy(&attr);
        }
    }
    *out_bottom = t_bottom;
    *out_size = t_size;
}
#endif

void ykrt_context_switch(YkContext* from, YkContext* to, int is_final) {
#ifdef YKRT_CONTEXT_ASAN
    const void* bottom = NULL;
    size_t size = 0u;
    if (to->stack != NULL) {
        bottom = (const void*)to->stack->low;
        size = to->stack->high - to->stack->low;
    } else {
        thread_stack_bounds(&bottom, &size);
    }
    __sanitizer_start_switch_fiber(is_final != 0 ? NULL : &from->sanitizer_fake_stack, bottom, size);
#else
    (void)is_final;
#endif
#ifdef YKRT_CONTEXT_TSAN
    from->sanitizer_fiber = __tsan_get_current_fiber();
    __tsan_switch_to_fiber(to->sanitizer_fiber, 0u);
#endif
    from->stack = t_current_stack;
    t_current_stack = to->stack;
    context_swap(&from->sp, to->sp);
#ifdef YKRT_CONTEXT_ASAN
    __sanitizer_finish_switch_fiber(from->sanitizer_fake_stack, NULL, NULL);
#endif
}

void ykrt_context_discard(YkContext* ctx) {
#ifdef YKRT_CONTEXT_TSAN
    if (ctx->sanitizer_fiber != NULL) {
        __tsan_destroy_fiber(ctx->sanitizer_fiber);
    }
#endif
    memset(ctx, 0, sizeof(*ctx));
}
