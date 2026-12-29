#ifndef YK_TEST_COROUTINE_STEPS_H
#define YK_TEST_COROUTINE_STEPS_H

#include "yaniko/runtime.h"
#include <string.h>

/* 贯穿测试和基准共用的两个宿主操作。工作线程仅投递首字段为 int64_t 的独立载荷 */
static inline YkStatus test_pause(YkSpace* space, void* user_data, YkSuspendCall* call, void* args, void* ret) {
    (void)space;
    (void)user_data;
    (void)args;
    (void)ret;
    return yk_suspend_yield(call);
}

static inline YkStatus test_read_value(YkSpace* space, void* resource, void* payload, void* ret) {
    (void)space;
    (void)resource;
    if (!payload || !ret)
        return YK_ERR_INVALID_ARG;
    memcpy(ret, payload, sizeof(int64_t));
    return YK_OK;
}

static inline YkStatus test_wait(YkSpace* space, void* user_data, YkSuspendCall* call, void* args, void* ret) {
    (void)space;
    (void)user_data;
    (void)ret;
    uint64_t id;
    memcpy(&id, args, sizeof(id));
    return yk_suspend_await(call, id, test_read_value);
}

static inline YkStatus bind_test_steps(YkSpace* space) {
    const YkHostFuncSig pause_sig = {0u, 0u, NULL, "Unit"};
    const char* types[] = {"ULong"};
    const YkHostFuncSig wait_sig = {0u, 1u, types, "Long"};
    YkStatus status = yk_space_bind_suspend(space, "steps.pause", test_pause, NULL, NULL, &pause_sig);
    if (status != YK_OK)
        return status;
    return yk_space_bind_suspend(space, "steps.wait", test_wait, NULL, NULL, &wait_sig);
}

#endif
