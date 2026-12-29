#include "host_groups.h"
#include "coroutine_support.hpp"

namespace {

using namespace hosttest;
using namespace hosttest::coroutine;

constexpr const char* module = "coro_ffi";

void check(bool vm, const char* name, int pauses, int visits, int result, int observed, int cancelAt = -1, int cancelled = 0) {
    auto* space = vm ? newVmSpace() : newAotSpace();
    HOST_REQUIRE(yk_space_set_external_enabled(space, 1) == YK_OK);
    HOST_REQUIRE(yk_space_add_external_search_dir(space, YK_EXT_TEST_DIR) == YK_OK);
    HOST_REQUIRE(bind_test_steps(space) == YK_OK);
    loadImage(space, vm ? YK_CORO_DIR "/coro_ffi.ykb" : YK_CORO_DIR "/coro_ffi.ykn");
    auto* task = start(space, name, {}, "Int", nullptr, 0, module);
    for (int i = 0; i < pauses; ++i) {
        HOST_REQUIRE(state(space, task) == YK_TASK_READY);
        // 已选定的写回目标不能被其他调用替换，零拷贝切片须能观察同一缓冲上的写入
        if (!i)
            HOST_EXPECT(callInt(space, module, "change") == visits, name);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        if (i == cancelAt) {
            cancel(space, task);
            HOST_EXPECT(callInt(space, module, "observed") == cancelled, name);
            HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
            return;
        }
        HOST_REQUIRE(yk_task_step(space, task) == YK_OK);
    }
    HOST_EXPECT(state(space, task) == YK_TASK_DONE && intResult(space, task) == result && callInt(space, module, "observed") == observed, name);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK && yk_space_destroy(space) == YK_OK);
}

} // namespace

int runCoroutineFfiTests() {
    int before = hosttest::failures();
    for (bool vm : {true, false}) {
        for (int stop : {-1, 0}) {
            check(vm, "scalar", 1, 1, 1, 410, stop, 110);
            check(vm, "slice", 1, 0, 30, 2109, stop, 709);
            check(vm, "temporary", 1, 0, 5, 1, stop, 1);
            check(vm, "strings", 2, 0, 231, 22, stop);
        }
        check(vm, "strings", 2, 0, 231, 22, 1, 20);
        check(vm, "receiver", 2, 0, 40, 24);
        check(vm, "receiver", 2, 0, 40, 24, 0, 6);
        check(vm, "receiver", 2, 0, 40, 24, 1, 12);
    }
    return hosttest::failures() - before;
}
