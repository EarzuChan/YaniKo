#pragma once

#include "host_support.hpp"
#include "core/coro.h"
#include "../coroutine/steps.h"

#include <initializer_list>

namespace hosttest::coroutine {

struct Resource {
    int64_t value = 0;
    DWORD owner = GetCurrentThreadId();
    int count = 0;
    static void release(void* opaque) {
        auto* resource = static_cast<Resource*>(opaque);
        HOST_REQUIRE(GetCurrentThreadId() == resource->owner);
        ++resource->count;
    }
};

struct Ticket {
    YkAsyncToken* token = nullptr;
    Resource registration;
    Resource result;
    uint64_t id;

    explicit Ticket(YkSpace* space) {
        HOST_REQUIRE(yk_async_create(space, &registration, Resource::release, &token) == YK_OK);
        id = yk_async_id(token);
    }
    Ticket(const Ticket&) = delete;
    Ticket& operator=(const Ticket&) = delete;
    ~Ticket() {
        yk_async_release(token);
    }
    void post(int64_t value) {
        result.value = value;
        HOST_REQUIRE(yk_async_post(token, &result, Resource::release) == YK_OK);
    }
    void closed(int delivered) {
        HOST_EXPECT(yk_async_post(token, &result, Resource::release) == YK_ERR_DENIED, "late post must leave the new result with the caller");
        HOST_EXPECT(registration.count == 1 && result.count == delivered, "exactly one release for each owned resource");
    }
};

inline void loadImage(YkSpace* space, const char* path) {
    auto status = yk_space_load_module_file(space, path, nullptr, 0);
    if (status != YK_OK)
        std::cerr << "[coroutine] " << path << " load failed: " << lastError(space) << "\n";
    HOST_REQUIRE(status == YK_OK);
}

inline YkSpace* loadPair(bool uiVm, bool ioVm) {
    auto* space = ioVm ? newVmSpace() : newAotSpace();
    HOST_REQUIRE(bind_test_steps(space) == YK_OK);
    loadImage(space, ioVm ? YK_CORO_DIR "/coro_io.ykb" : YK_CORO_DIR "/coro_io.ykn");
    loadImage(space, uiVm ? YK_CORO_DIR "/coro_ui.ykb" : YK_CORO_DIR "/coro_ui.ykn");
    return space;
}

inline YkTaskStats stats(YkSpace* space) {
    YkTaskStats result{};
    HOST_REQUIRE(yk_space_task_stats(space, &result) == YK_OK);
    return result;
}

inline YkTaskState state(YkSpace* space, YkTask* task) {
    YkTaskState result{};
    HOST_REQUIRE(yk_task_state(space, task, &result) == YK_OK);
    return result;
}

inline YkStatus launch(YkSpace* space, const char* module, const char* name, std::initializer_list<const char*> types, const char* result, void* args, size_t size, YkTask** task) {
    const YkHostFuncSig sig{0u, static_cast<uint32_t>(types.size()), types.begin(), result};
    return yk_space_start_task(space, module, name, &sig, args, size, task);
}

inline YkTask* start(YkSpace* space, const char* name, std::initializer_list<const char*> types = {}, const char* result = "Int", void* args = nullptr, size_t size = 0u, const char* module = "coro_ui") {
    YkTask* task = nullptr;
    auto status = launch(space, module, name, types, result, args, size, &task);
    if (status != YK_OK)
        std::cerr << "[coroutine] cannot start " << name << ": " << lastError(space) << "\n";
    HOST_REQUIRE(status == YK_OK && task);
    return task;
}

inline void finish(YkSpace* space, YkTask* task) {
    for (unsigned step = 0; state(space, task) == YK_TASK_READY; ++step) {
        HOST_REQUIRE(step < 100);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        HOST_REQUIRE(yk_task_step(space, task) == YK_OK);
    }
    HOST_REQUIRE(state(space, task) == YK_TASK_DONE);
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
}

inline int32_t intResult(YkSpace* space, YkTask* task) {
    int32_t value = 0;
    HOST_REQUIRE(yk_task_result(space, task, &value, sizeof(value)) == YK_OK);
    return value;
}

inline void cancel(YkSpace* space, YkTask* task) {
    HOST_REQUIRE(yk_task_cancel(space, task) == YK_OK && yk_task_cancel(space, task) == YK_OK);
    HOST_REQUIRE(state(space, task) == YK_TASK_CANCEL_PENDING);
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
    HOST_REQUIRE(yk_task_step(space, task) == YK_OK);
    HOST_REQUIRE(state(space, task) == YK_TASK_CANCELLED && yk_task_step(space, task) == YK_ERR_DENIED);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
}

} // namespace hosttest::coroutine
