#include "host_groups.h"
#include "coroutine_support.hpp"
#ifdef YK_CORO_TEST_ALLOCATIONS
#include "coroutine_allocation.h"
#endif

#include <thread>

namespace {
using namespace hosttest;
using namespace hosttest::coroutine;

int path(YkSpace* space) {
    return callInt(space, "coro_ui", "treePath");
}

void checkIdle(YkSpace* space) {
    auto counts = stats(space);
    uint32_t delay;
    HOST_REQUIRE(!counts.active && !counts.tickets);
    HOST_REQUIRE(yk_space_next_timeout(space, &delay) == YK_OK && delay == UINT32_MAX);
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
}

void checkTask(YkSpace* space, YkTask* task, YkTaskState expected, int answer = 0) {
    HOST_REQUIRE(yk_task_run(space, task) == (expected == YK_TASK_PANICKED ? YK_ERR_PANIC : YK_OK));
    HOST_REQUIRE(state(space, task) == expected);
    if (expected == YK_TASK_DONE)
        HOST_REQUIRE(intResult(space, task) == answer);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
}

void checkScopes(YkSpace* space) {
    auto before = stats(space);
    auto* task = start(space, "emptyScope");
    HOST_REQUIRE(state(space, task) == YK_TASK_DONE && intResult(space, task) == 42);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    HOST_EXPECT(stats(space).frames_allocated == before.frames_allocated && stats(space).resumes == before.resumes, "no extra scheduling for a synchronous nested scope");

    checkTask(space, start(space, "crossModuleResult"), YK_TASK_DONE, 42);
    checkTask(space, start(space, "cancelScope"), YK_TASK_CANCELLED);
    HOST_EXPECT(path(space) == 123467, "cooperative cancellation drains descendants before outer cleanup");
    checkTask(space, start(space, "cancelOnExit"), YK_TASK_CANCELLED);
    HOST_EXPECT(!path(space), "a cancelling scope rejects work even without an explicit wait");
    checkTask(space, start(space, "cancelOnReturn"), YK_TASK_CANCELLED);
    HOST_EXPECT(path(space) == 1234, "an inner frame requesting cancellation must not resume outer cleanup before children");
    checkTask(space, start(space, "cancelChild"), YK_TASK_DONE, 42);
    HOST_EXPECT(path(space) == 12, "cancelled awaiter cleans up after target, join and sibling still complete");
    checkIdle(space);
}

void checkWaiters(YkSpace* space) {
    const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    int32_t code = 0;
    HOST_REQUIRE(yk_space_call(space, "coro_ui", "main", &sig, nullptr, &code) == YK_ERR_DENIED);
    HOST_REQUIRE(yk_space_call_main(space, "coro_ui", &code) == YK_OK && code == 42);
    checkIdle(space);

    uint64_t now = 100;
    HOST_REQUIRE(yk_space_set_clock(space, [](void* data) { return *static_cast<uint64_t*>(data); }, &now) == YK_OK);
    // 专用入口无人持有句柄，在自定义时钟无法自动推进时也要排空整棵树
    HOST_REQUIRE(yk_space_call_main(space, "coro_ui", &code) == YK_ERR_DENIED);
    HOST_REQUIRE(lastError(space).find("custom clock") != std::string::npos);
    checkIdle(space);
    // 同一个公开入口交给宿主分步驱动，可以在 run 让出后推进时钟
    auto* task = start(space, "main");
    HOST_REQUIRE(stats(space).active == 5 && !path(space));
    HOST_REQUIRE(yk_task_run(space, task) == YK_ERR_DENIED);
    HOST_REQUIRE(path(space) == 1 && state(space, task) == YK_TASK_WAITING && stats(space).active == 4);
    uint32_t delay;
    HOST_REQUIRE(yk_space_next_timeout(space, &delay) == YK_OK && delay == 10);
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
    now += 9;
    uint32_t steps;
    HOST_REQUIRE(yk_space_pump(space, 3, &steps) == YK_OK && !steps);
    ++now;
    HOST_REQUIRE(yk_space_pump(space, 1, &steps) == YK_OK && steps == 1 && path(space) == 12);
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
    checkTask(space, task, YK_TASK_DONE, 42);
    HOST_EXPECT(path(space) == 1234, "removing the middle waiter preserves target and FIFO wake order");
    checkIdle(space);
    HOST_REQUIRE(yk_space_set_clock(space, nullptr, nullptr) == YK_OK);
}

void checkFailure(YkSpace* space) {
    checkTask(space, start(space, "childFailure"), YK_TASK_PANICKED);
    HOST_EXPECT(lastError(space) == "primary child failure", "cleanup panic must not replace the first failure");
    const int history = path(space);
    HOST_EXPECT(history == 348 || history == 438, "failed child skips its own defer, sibling and grandchild clean up before parent");
    // 默认循环可能顺带跑完另一棵树，稍后观察其失败不能读到当前树的诊断
    auto* earlier = start(space, "selfWait");
    checkTask(space, start(space, "nativeFailure"), YK_TASK_PANICKED);
    HOST_EXPECT(lastError(space) == "suspending native callback failed" && path(space) == 12, "host failure cancels siblings");
    HOST_REQUIRE(state(space, earlier) == YK_TASK_PANICKED);
    int value;
    HOST_REQUIRE(yk_task_result(space, earlier, &value, sizeof(value)) == YK_ERR_PANIC && lastError(space) == "cyclic task wait");
    auto* single = start(space, "neverReturns");
    HOST_REQUIRE(yk_task_run(space, single) == YK_ERR_PANIC && lastError(space) == "stop after yield");
    checkTask(space, earlier, YK_TASK_PANICKED);
    HOST_EXPECT(lastError(space) == "cyclic task wait", "each tree retains its first failure");
    checkTask(space, single, YK_TASK_PANICKED);
    HOST_REQUIRE(lastError(space) == "stop after yield");
    for (auto name : {"siblingWait", "ancestorWait"}) {
        checkTask(space, start(space, name), YK_TASK_PANICKED);
        HOST_EXPECT(lastError(space) == "cyclic task wait", name);
        checkIdle(space);
    }

    // 等待关系已建立，保存父级续体失败，排队但尚未启动的子任务也必须回收
    HOST_REQUIRE(ykrt_coro_set_frame_limit(space, 1) == YK_OK);
    auto* task = start(space, "oneChild");
    HOST_REQUIRE(state(space, task) == YK_TASK_CANCEL_PENDING);
    checkTask(space, task, YK_TASK_PANICKED);
    HOST_REQUIRE(lastError(space).find("out of memory registering coroutine frame") != std::string::npos);
    HOST_REQUIRE(ykrt_coro_set_frame_limit(space, 0) == YK_OK);
    checkIdle(space);
}

YkGcStats collect(YkSpace* space) {
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
    YkGcStats counts{};
    yk_gc_stats(space, &counts);
    return counts;
}

void checkPublished(YkSpace* space) {
    for (int32_t mode : {0, 1, 2}) {
        auto* owner = start(space, "publishJob", {"Int"}, "Int", &mode, sizeof(mode));
        auto* observer = start(space, "joinPublished");
        auto* reader = start(space, "awaitPublished");
        auto* drop = start(space, "awaitPublished");
        HOST_REQUIRE(yk_task_cancel(space, drop) == YK_OK);
        checkTask(space, drop, YK_TASK_CANCELLED);
        checkTask(space, owner, mode == 2 ? YK_TASK_PANICKED : YK_TASK_DONE, 7);
        checkTask(space, observer, YK_TASK_DONE, 8);
        const auto expected = mode == 2 ? YK_TASK_PANICKED : mode == 1 ? YK_TASK_CANCELLED : YK_TASK_DONE;
        checkTask(space, reader, expected, 42);
        checkIdle(space);
        // 已不再有活动任务和外部句柄，结果只由全局 Deferred 保活
        checkTask(space, start(space, "joinPublished"), YK_TASK_DONE, 8);
        YkTask* again = nullptr;
        HOST_REQUIRE(launch(space, "coro_ui", "awaitPublished", {}, "Int", nullptr, 0, &again) == (mode == 2 ? YK_ERR_PANIC : YK_OK));
        HOST_REQUIRE(state(space, again) == expected);
        checkTask(space, again, expected, 42);
        auto held = collect(space);
        HOST_REQUIRE(callInt(space, "coro_ui", "clearPublished") == 0);
        auto released = collect(space);
        HOST_EXPECT(held.live_objects >= released.live_objects + (mode ? 2 : 4), "release task handle and successful aggregate result");
    }
}

void checkDelivery(YkSpace* space) {
    for (int mode : {0, 1, 2, 3}) {
        Ticket ticket(space);
        auto* task = start(space, "waitTree", {"ULong"}, "Int", &ticket.id, sizeof(ticket.id));
        uint32_t steps;
        HOST_REQUIRE(yk_space_pump(space, 8, &steps) == YK_OK && steps == 2 && stats(space).active == 3);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        if (!mode) {
            // 生产者只投递。默认循环负责签收、消费并唤醒两层等待者
            std::thread worker([&] { ticket.post(42); });
            auto status = yk_task_run(space, task);
            worker.join();
            HOST_REQUIRE(status == YK_OK && state(space, task) == YK_TASK_DONE && intResult(space, task) == 42);
        } else {
            if (mode > 1)
                ticket.post(7);
            if (mode == 3)
                HOST_REQUIRE(yk_space_pump(space, 0, &steps) == YK_OK);
            HOST_REQUIRE(yk_task_cancel(space, task) == YK_OK && yk_task_cancel(space, task) == YK_OK);
            HOST_REQUIRE(yk_task_step(space, task) == YK_ERR_NOT_FOUND);
            HOST_REQUIRE(yk_space_pump(space, 1, &steps) == YK_OK && steps == 1 && path(space) == 1);
            HOST_REQUIRE(yk_space_pump(space, 1, &steps) == YK_OK && steps == 1 && path(space) == 12);
            HOST_REQUIRE(yk_task_step(space, task) == YK_OK && state(space, task) == YK_TASK_CANCELLED);
        }
        HOST_REQUIRE(path(space) == 123 && yk_task_release(space, task) == YK_OK);
        ticket.closed(mode != 1);
        checkIdle(space);
    }
}

void checkClose(bool uiVm, bool ioVm) {
    auto* space = loadPair(uiVm, ioVm);
    Ticket waiting(space), ready(space);
    start(space, "waitTree", {"ULong"}, "Int", &waiting.id, sizeof(waiting.id));
    auto* detached = start(space, "waitTree", {"ULong"}, "Int", &ready.id, sizeof(ready.id));
    HOST_REQUIRE(yk_task_release(space, detached) == YK_OK);
    uint32_t steps;
    HOST_REQUIRE(yk_space_pump(space, 20, &steps) == YK_OK && steps == 4);
    ready.post(1);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    waiting.closed(0);
    ready.closed(1);
}

#ifdef YK_CORO_TEST_ALLOCATIONS
void checkAllocations(bool vm) {
    AllocationProbe allocation;
    probe = &allocation;
    auto* space = loadPair(vm, vm);
    checkTask(space, start(space, "emptyScope"), YK_TASK_DONE, 42);
    const int baseline = allocation.live;
    // 根任务分配成功后，依次让首个父子关系和子任务分配失败
    for (unsigned fail : {2u, 3u}) {
        allocation.attempts = 0;
        allocation.failAt = fail;
        YkTask* task = nullptr;
        HOST_REQUIRE(launch(space, "coro_ui", "oneChild", {}, "Int", nullptr, 0, &task) == YK_ERR_PANIC);
        HOST_REQUIRE(allocation.attempts == 3 && lastError(space).find(fail == 2 ? "creating task tree" : "starting child task") != std::string::npos);
        allocation.failAt = 0;
        checkTask(space, task, YK_TASK_PANICKED);
        HOST_REQUIRE(allocation.live == baseline);
        checkIdle(space);
    }
    // 无子任务的根首次需要保存诊断时分配失败，首次返回仍报告原始 panic
    auto* single = start(space, "neverReturns");
    allocation.attempts = 0;
    allocation.failAt = 1;
    HOST_REQUIRE(yk_task_run(space, single) == YK_ERR_PANIC && lastError(space) == "stop after yield");
    allocation.failAt = 0;
    HOST_REQUIRE(allocation.attempts == 1);
    checkTask(space, single, YK_TASK_PANICKED);
    HOST_REQUIRE(lastError(space).find("diagnostic unavailable") != std::string::npos && allocation.live == baseline);
    checkTask(space, start(space, "oneChild"), YK_TASK_DONE, 42);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    probe = nullptr;
    HOST_REQUIRE(!allocation.live);
}
#endif
} // namespace

int runCoroutineStructureTests() {
    const int before = hosttest::failures();
    for (bool uiVm : {true, false}) {
        for (bool ioVm : {true, false}) {
            std::cerr << "[coroutine] structured tasks, UI " << (uiVm ? "VM" : "AOT") << ", IO " << (ioVm ? "VM" : "AOT") << "\n";
            auto* space = loadPair(uiVm, ioVm);
            checkScopes(space);
            checkWaiters(space);
            checkFailure(space);
            checkPublished(space);
            checkDelivery(space);
            HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
            checkClose(uiVm, ioVm);
        }
#ifdef YK_CORO_TEST_ALLOCATIONS
        checkAllocations(uiVm);
#endif
    }
    return hosttest::failures() - before;
}
