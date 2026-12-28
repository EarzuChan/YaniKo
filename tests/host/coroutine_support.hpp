#pragma once

#include "host_support.hpp"
#include "core/coro.h"

namespace hosttest::coroutine {

inline void loadImage(YkSpace* space, const char* path) {
    auto status = yk_space_load_module_file(space, path, nullptr, 0);
    if (status != YK_OK)
        std::cerr << "[coroutine] " << path << " load failed: " << lastError(space) << "\n";
    HOST_REQUIRE(status == YK_OK);
}

inline YkSpace* loadPair(bool uiVm, bool ioVm) {
    auto* space = ioVm ? newVmSpace() : newAotSpace();
    loadImage(space, ioVm ? YK_CORO_DIR "/coro_io.ykb" : YK_CORO_DIR "/coro_io.ykn");
    loadImage(space, uiVm ? YK_CORO_DIR "/coro_ui.ykb" : YK_CORO_DIR "/coro_ui.ykn");
    return space;
}

inline YkCoroStats stats(YkSpace* space) {
    YkCoroStats result{};
    HOST_REQUIRE(ykrt_coro_stats(space, &result) == YK_OK);
    return result;
}

inline YkTaskState state(YkSpace* space, YkCoroTask* task) {
    YkTaskState result{};
    HOST_REQUIRE(ykrt_coro_task_state(space, task, &result) == YK_OK);
    return result;
}

inline YkCoroTask* start(YkSpace* space, const char* name, void* args = nullptr, uint32_t size = 0u, const char* module = "coro_ui") {
    YkCoroTask* task = nullptr;
    auto status = ykrt_coro_start(space, module, name, args, size, &task);
    if (status != YK_OK)
        std::cerr << "[coroutine] cannot start " << name << ": " << lastError(space) << "\n";
    HOST_REQUIRE(status == YK_OK && task);
    return task;
}

inline void finish(YkSpace* space, YkCoroTask* task) {
    for (unsigned step = 0; state(space, task) == YK_TASK_READY; ++step) {
        HOST_REQUIRE(step < 100);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        HOST_REQUIRE(ykrt_coro_step(space, task) == YK_OK);
    }
    HOST_REQUIRE(state(space, task) == YK_TASK_DONE);
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
}

inline int32_t intResult(YkSpace* space, YkCoroTask* task) {
    int32_t value = 0;
    HOST_REQUIRE(ykrt_coro_result(space, task, &value, sizeof(value)) == YK_OK);
    return value;
}

inline void cancel(YkSpace* space, YkCoroTask* task) {
    HOST_REQUIRE(ykrt_coro_cancel(space, task) == YK_OK && ykrt_coro_cancel(space, task) == YK_OK);
    HOST_REQUIRE(state(space, task) == YK_TASK_CANCEL_PENDING);
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
    HOST_REQUIRE(ykrt_coro_step(space, task) == YK_OK);
    HOST_REQUIRE(state(space, task) == YK_TASK_CANCELLED && ykrt_coro_step(space, task) == YK_ERR_DENIED);
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
}

} // namespace hosttest::coroutine
