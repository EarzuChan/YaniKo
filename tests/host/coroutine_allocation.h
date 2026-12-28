#ifndef YK_TEST_CORO_ALLOCATION_H
#define YK_TEST_CORO_ALLOCATION_H

/* 仅 ASan 宿主的任务与凭据两个 C 文件使用，其他模块和发布库均走原分配器 */
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

void* ykrt_test_coro_calloc(size_t count, size_t size);
void ykrt_test_coro_free(void* ptr);

#ifdef __cplusplus
}
#else
#define calloc ykrt_test_coro_calloc
#define free ykrt_test_coro_free
#endif

#endif
