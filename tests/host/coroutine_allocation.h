#ifndef YK_TEST_CORO_ALLOCATION_H
#define YK_TEST_CORO_ALLOCATION_H

/* 仅 ASan 宿主的任务、定时器与凭据三个 C 文件使用，其他模块和发布库均走原分配器 */
#include <stdlib.h>

#ifdef __cplusplus
namespace hosttest::coroutine {
struct AllocationProbe {
    unsigned failAt = 0;
    unsigned attempts = 0;
    int live = 0;
};
inline thread_local AllocationProbe* probe;
} // namespace hosttest::coroutine

extern "C" {
#endif

void* ykrt_test_coro_calloc(size_t count, size_t size);
void* ykrt_test_coro_realloc(void* ptr, size_t size);
void ykrt_test_coro_free(void* ptr);

#ifdef __cplusplus
}
#else
#define calloc ykrt_test_coro_calloc
#define realloc ykrt_test_coro_realloc
#define free ykrt_test_coro_free
#endif

#endif
