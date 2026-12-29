#include "host_groups.h"
#include "coroutine_support.hpp"
#include "core/space_internal.h"

#include <thread>

namespace {

using namespace hosttest;
using namespace hosttest::coroutine;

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

void cancelRunning(YkSpace* space, void* ctx, const void* const*, uint32_t, void*, void*) {
    auto* task = *static_cast<YkTask**>(ctx);
    HOST_REQUIRE(state(space, task) == YK_TASK_RUNNING);
    HOST_REQUIRE(yk_task_cancel(space, task) == YK_OK);
    HOST_REQUIRE(yk_task_step(space, task) == YK_ERR_DENIED);
}

void checkRunningCancellation(bool uiVm, bool ioVm) {
    for (int mode : {0, 1, 2}) {
        auto* space = loadPair(uiVm, ioVm);
        YkTask* task = nullptr;
        Ticket ticket(space);
        struct Args {
            YkClosure* request;
            uint64_t id;
        } args{nullptr, mode ? ticket.id : 0};
        const YkHostFuncSig sig{0u, 0u, nullptr, "Unit"};
        HOST_REQUIRE(yk_closure_from_host(space, &sig, cancelRunning, &task, nullptr, 0, nullptr, &args.request) == YK_OK);
        task = start(space, "cancelPoint", {"Fn()->Unit", "ULong"}, "Unit", &args, sizeof(args));
        HOST_REQUIRE(state(space, task) == YK_TASK_READY);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        if (mode == 2)
            ticket.post(77);
        if (mode == 0)
            HOST_REQUIRE(yk_async_abandon(space, ticket.id) == YK_OK);
        auto before = stats(space);
        HOST_REQUIRE(ykrt_coro_set_frame_limit(space, 1) == YK_OK);
        HOST_REQUIRE(yk_task_step(space, task) == YK_OK);
        HOST_REQUIRE(state(space, task) == YK_TASK_CANCELLED);
        HOST_EXPECT(stats(space).frames_allocated == before.frames_allocated, "synchronous cancellation follows cleanup edges without allocating frames");
        HOST_EXPECT(callInt(space, "coro_io", "events") == (mode ? 1245687 : 187), "ordinary cleanup call returns a value even during cancellation");
        ticket.closed(mode == 2);
        HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    }
}

void checkRegistrationFailure(YkSpace* space) {
    enum class Timing {
        BeforePost,
        Queued,
        Accepted
    };
    for (bool parent : {false, true}) {
        for (Timing timing : {Timing::BeforePost, Timing::Queued, Timing::Accepted}) {
            Ticket ticket(space);
            if (timing != Timing::BeforePost)
                ticket.post(13);
            if (timing == Timing::Accepted) {
                uint32_t steps = 1;
                HOST_REQUIRE(yk_space_pump(space, 0, &steps) == YK_OK && steps == 0);
            }
            auto prior = stats(space);
            YkTask* task = nullptr;
            HOST_REQUIRE(ykrt_coro_set_frame_limit(space, parent ? 512u : 1u) == YK_OK);
            HOST_REQUIRE(launch(space, "coro_ui", parent ? "wideParent" : "waitOnly", {"ULong"}, parent ? "Int" : "Long", &ticket.id, sizeof(ticket.id), &task) == YK_ERR_PANIC);
            HOST_EXPECT(lastError(space).find("out of memory registering coroutine frame") != std::string::npos, "controlled frame allocation failure");
            HOST_REQUIRE(task && state(space, task) == YK_TASK_PANICKED);
            auto now = stats(space);
            HOST_EXPECT(now.frames_allocated == prior.frames_allocated + (parent ? 1u : 0u) && !now.tickets && !now.active, "failed registration releases partial chain and ticket");
            ticket.closed(timing != Timing::BeforePost);
            HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
            HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        }
    }
    HOST_REQUIRE(ykrt_coro_set_frame_limit(space, 0) == YK_OK);
    Ticket ticket(space);
    auto* task = start(space, "wideParent", {"ULong"}, "Int", &ticket.id, sizeof(ticket.id));
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
    ticket.post(18);
    HOST_REQUIRE(yk_task_step(space, task) == YK_OK);
    HOST_EXPECT(intResult(space, task) == 22, "4096-byte aligned parent is restored");
    ticket.closed(1);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
}

void checkEarlyAndRepeated(YkSpace* space) {
    Ticket first(space), second(space);
    first.post(3);
    second.post(7);
    uint32_t steps = 1;
    HOST_REQUIRE(yk_space_pump(space, 0u, &steps) == YK_OK && !steps);
    uint64_t args[] = {first.id, second.id};
    auto* task = start(space, "twoWaits", {"ULong", "ULong"}, "Long", args, sizeof(args));
    HOST_EXPECT(state(space, task) == YK_TASK_READY, "signed completion before registration");
    HOST_REQUIRE(yk_task_step(space, task) == YK_OK);
    HOST_EXPECT(state(space, task) == YK_TASK_READY, "next registration bound to its own token");
    first.closed(1);
    HOST_EXPECT(second.result.count == 0, "second result still owned by its own wait");
    HOST_REQUIRE(yk_task_step(space, task) == YK_OK);
    int64_t result = 0;
    HOST_REQUIRE(yk_task_result(space, task, &result, sizeof(result)) == YK_OK && result == 37);
    second.closed(1);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    Ticket only(space);
    task = start(space, "waitOnly", {"ULong"}, "Long", &only.id, sizeof(only.id));
    HOST_EXPECT(yk_async_abandon(space, only.id) == YK_ERR_DENIED, "claimed token belongs to the waiting task");
    YkTask* duplicate = nullptr;
    HOST_REQUIRE(launch(space, "coro_ui", "waitOnly", {"ULong"}, "Long", &only.id, sizeof(only.id), &duplicate) == YK_ERR_PANIC);
    HOST_REQUIRE(yk_task_release(space, duplicate) == YK_OK);
    HOST_EXPECT(!only.registration.count && stats(space).tickets == 1, "duplicate claim cannot steal registration");
    only.post(5);
    cancel(space, task);
    only.closed(1);

    Ticket noPost(space);
    task = start(space, "waitOnly", {"ULong"}, "Long", &noPost.id, sizeof(noPost.id));
    cancel(space, task);
    noPost.closed(0);
}

void deniedOffThread(YkSpace* space, YkTask* task) {
    std::thread intruder([&] {
        uint32_t steps;
        YkTaskStats info;
        YkTaskState status;
        YkTask* other;
        YkAsyncToken* token;
        YkStatus callStatus;
        callInt(space, "coro_ui", "shown", &callStatus);
        HOST_REQUIRE(callStatus == YK_ERR_DENIED);
        HOST_REQUIRE(yk_space_pin_current_thread(space) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_space_unpin_thread(space) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_gc_collect(space) == YK_ERR_DENIED);
        HOST_REQUIRE(launch(space, "coro_ui", "missing", {}, "String?", nullptr, 0, &other) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_space_start_task(space, nullptr, nullptr, nullptr, nullptr, 0, nullptr) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_func_handle_start(space, nullptr, nullptr, 0, nullptr) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_closure_start(space, nullptr, nullptr, nullptr, 0, nullptr) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_space_resolve_suspend(space, nullptr, nullptr, nullptr, nullptr) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_space_bind_suspend(space, nullptr, nullptr, nullptr, nullptr, nullptr) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_space_completion_event(space, nullptr) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_space_set_clock(space, nullptr, nullptr) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_space_next_timeout(space, nullptr) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_task_step(space, task) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_space_pump(space, 1, &steps) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_task_cancel(space, task) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_space_task_stats(space, &info) == YK_ERR_DENIED);
        HOST_REQUIRE(ykrt_coro_set_frame_limit(space, 1) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_task_state(space, task, &status) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_task_result(space, task, nullptr, 0) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_task_release(space, task) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_async_create(space, nullptr, nullptr, &token) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_async_abandon(space, 1) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_space_destroy(space) == YK_ERR_DENIED);
    });
    intruder.join();
}

void checkThreadOwnership(YkSpace* space) {
    auto* first = start(space, "missing", {}, "String?");
    auto* second = start(space, "missing", {}, "String?");
    HOST_REQUIRE(!yk_space_get_pinned_thread_id(space));
    deniedOffThread(space, first);
    HOST_REQUIRE(yk_space_pin_current_thread(space) == YK_OK);
    HOST_REQUIRE(yk_space_unpin_thread(space) == YK_OK);
    finish(space, first);
    HOST_REQUIRE(yk_task_release(space, first) == YK_OK);
    deniedOffThread(space, second);
    HOST_REQUIRE(yk_space_pin_current_thread(space) == YK_OK);
    HOST_REQUIRE(yk_task_cancel(space, second) == YK_OK);
    deniedOffThread(space, second);
    HOST_REQUIRE(yk_task_step(space, second) == YK_OK);
    HOST_REQUIRE(yk_task_release(space, second) == YK_OK);
    HOST_REQUIRE(yk_space_get_pinned_thread_id(space) == GetCurrentThreadId());
    HOST_REQUIRE(yk_space_unpin_thread(space) == YK_OK);
    std::thread nextOwner([&] {
        HOST_REQUIRE(yk_space_pin_current_thread(space) == YK_OK);
        HOST_REQUIRE(yk_space_unpin_thread(space) == YK_OK);
        auto* next = start(space, "missing", {}, "String?");
        finish(space, next);
        HOST_REQUIRE(yk_task_release(space, next) == YK_OK);
    });
    nextOwner.join();
}

void checkMixedUnwind() {
    // VM 传入和接收 @Align(64) 的 Parcel，AOT 登记首帧时失败，两份临时缓冲都应回卷
    auto* space = loadPair(true, false);
    int32_t n = 3;
    YkTask* task = nullptr;
    HOST_REQUIRE(ykrt_coro_set_frame_limit(space, 1) == YK_OK);
    HOST_REQUIRE(launch(space, "coro_ui", "aggregate", {"Int"}, "coro_io.Parcel", &n, sizeof(n), &task) == YK_ERR_PANIC);
    HOST_REQUIRE(task && state(space, task) == YK_TASK_PANICKED);
    HOST_REQUIRE(lastError(space).find("out of memory registering coroutine frame") != std::string::npos);
    HOST_REQUIRE(!space->call_buffers && !space->unwind_top && !space->enter_depth);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    HOST_REQUIRE(ykrt_coro_set_frame_limit(space, 0) == YK_OK);
    task = start(space, "aggregate", {"Int"}, "coro_io.Parcel", &n, sizeof(n));
    HOST_REQUIRE(!space->call_buffers);
    finish(space, task);
    HOST_REQUIRE(!space->call_buffers);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

struct HeldTask {
    YkSpace* space;
    YkTask* task;
    int calls = 0;

    static void release(void* data) {
        auto& self = *static_cast<HeldTask*>(data);
        YkTaskState state;
        HOST_REQUIRE(yk_task_state(self.space, self.task, &state) == YK_ERR_DENIED);
        HOST_REQUIRE(yk_task_release(self.space, self.task) == YK_OK);
        ++self.calls;
    }
};

void checkHeldTasks(bool vm) {
    auto* space = loadPair(vm, vm);
    HeldTask detached{space, start(space, "unitValue", {}, "Unit")};
    YkAsyncToken* token = nullptr;
    HOST_REQUIRE(yk_async_create(space, &detached, HeldTask::release, &token) == YK_OK);
    HOST_REQUIRE(yk_async_abandon(space, yk_async_id(token)) == YK_OK && detached.calls == 1);
    yk_async_release(token);
    uint32_t steps;
    HOST_REQUIRE(yk_space_pump(space, 1, &steps) == YK_OK && steps == 1 && !stats(space).active);

    int32_t n = 5;
    HeldTask context{space, start(space, "aggregate", {"Int"}, "coro_io.Parcel", &n, sizeof(n))};
    finish(space, context.task);
    HOST_REQUIRE(yk_space_set_host_context(space, &context, &context, HeldTask::release) == YK_OK);
    // 关闭遍历取消第一个等待时，其释放回调恰好持有列表中的下一个任务
    HeldTask next{space, start(space, "zeroValue")};
    HOST_REQUIRE(yk_async_create(space, &next, HeldTask::release, &token) == YK_OK);
    uint64_t id = yk_async_id(token);
    start(space, "waitOnly", {"ULong"}, "Long", &id, sizeof(id));
    yk_async_release(token);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK && next.calls == 1 && context.calls == 1);
}

void checkDestroy(bool vm) {
    auto* space = loadPair(vm, vm);
    Ticket wait(space), loose(space);
    auto* waiting = start(space, "displayResult", {"ULong"}, "Int", &wait.id, sizeof(wait.id));
    wait.post(12);
    uint8_t fail = 1;
    auto* panicked = start(space, "cleanupPanic", {"Boolean"}, "Unit", &fail, sizeof(fail));
    HOST_REQUIRE(yk_space_destroy(space) == YK_ERR_PANIC);
    HOST_EXPECT(state(space, panicked) == YK_TASK_PANICKED && state(space, waiting) == YK_TASK_CANCELLED, "destroy drains independent tasks even if cleanup fails");
    HOST_EXPECT(callInt(space, "coro_ui", "outcome") == 43 && callInt(space, "coro_io", "events") == 124568 && callInt(space, "coro_ui", "shown") == -1, "actual cleanup ran and cancellation won over queued result");
    HOST_EXPECT(!stats(space).active && stats(space).tickets == 1, "failed destroy preserves space ownership");
    wait.closed(1);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    loose.closed(0);

    space = loadPair(vm, !vm);
    Ticket unposted(space);
    start(space, "displayResult", {"ULong"}, "Int", &unposted.id, sizeof(unposted.id));
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    unposted.closed(0);
}

} // namespace

int runCoroutineLifecycleTests() {
    int before = hosttest::failures();
    checkMixedUnwind();
    for (bool vm : {true, false}) {
        std::cerr << "[coroutine] task and token lifetime " << (vm ? "VM" : "AOT") << "\n";
        auto* space = loadPair(vm, vm);
        checkRegistrationFailure(space);
        checkEarlyAndRepeated(space);
        checkThreadOwnership(space);
        HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
        checkHeldTasks(vm);
        checkDestroy(vm);
        checkRunningCancellation(vm, vm);
        checkRunningCancellation(vm, !vm);
    }
    return hosttest::failures() - before;
}
