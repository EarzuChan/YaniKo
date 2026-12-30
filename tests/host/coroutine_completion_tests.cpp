#include "host_groups.h"
#include "coroutine_support.hpp"

#include <array>
#include <atomic>
#include <thread>
#include <vector>

#ifdef YK_CORO_TEST_ALLOCATIONS
#include "coroutine_allocation.h"

using hosttest::coroutine::AllocationProbe;
using hosttest::coroutine::probe;

extern "C" void* ykrt_test_coro_calloc(size_t count, size_t size) {
    if (probe && probe->failAt && ++probe->attempts == probe->failAt)
        return nullptr;
    void* ptr = std::calloc(count, size);
    if (probe && ptr)
        ++probe->live;
    return ptr;
}

extern "C" void* ykrt_test_coro_realloc(void* ptr, size_t size) {
    if (probe && probe->failAt && ++probe->attempts == probe->failAt)
        return nullptr;
    const bool fresh = ptr == nullptr;
    void* result = std::realloc(ptr, size);
    if (probe && result && fresh)
        ++probe->live;
    return result;
}

extern "C" void ykrt_test_coro_free(void* ptr) {
    if (probe && ptr)
        --probe->live;
    std::free(ptr);
}
#endif

namespace {

struct ReleaseLog {
    DWORD owner = GetCurrentThreadId();
    std::atomic<int> calls{0};
    std::atomic<int> wrongThread{0};
};

void recordRelease(void* payload) {
    auto& log = *static_cast<ReleaseLog*>(payload);
    if (GetCurrentThreadId() != log.owner)
        ++log.wrongThread;
    ++log.calls;
}

#ifdef YK_CORO_TEST_ALLOCATIONS
void checkAllocationFailures() {
    // 逐项覆盖首次建立中心、沿用和扩容。每次都从相同的旧登记状态开始，直到首次不再命中故障
    unsigned injected = 0;
    for (unsigned prior : {0u, 1u, 16u, 32u}) {
        for (unsigned failAt = 1;; ++failAt) {
            AllocationProbe allocation;
            probe = &allocation;
            YkSpace* space = yk_space_create();
            HOST_REQUIRE(space);
            ReleaseLog registration, result, next;
            std::vector<YkAsyncToken*> tokens(prior);
            for (unsigned i = 0; i < prior; ++i) {
                HOST_REQUIRE(yk_async_create(space, &registration, recordRelease, &tokens[i]) == YK_OK);
                if (i % 3 == 0)
                    HOST_REQUIRE(yk_async_post(tokens[i], &result, recordRelease) == YK_OK);
            }
            uint32_t steps;
            HOST_REQUIRE(yk_space_pump(space, 0, &steps) == YK_OK && !steps);
            for (unsigned i = 1; i < prior; i += 3)
                HOST_REQUIRE(yk_async_post(tokens[i], &result, recordRelease) == YK_OK);

            // 只让这一次创建失败，登记表里可能已有未投递、已排队和已签收三种凭据
            YkAsyncToken* attempt = prior ? tokens.front() : nullptr;
            allocation.attempts = 0;
            allocation.failAt = failAt;
            auto status = yk_async_create(space, &next, recordRelease, &attempt);
            allocation.failAt = 0;
            const bool failed = allocation.attempts >= failAt;
            if (failed) {
                ++injected;
                HOST_REQUIRE(status == YK_ERR_OOM && !attempt && !next.calls && !result.calls && !registration.calls);
                YkTaskStats stats;
                HOST_REQUIRE(yk_space_task_stats(space, &stats) == YK_OK && stats.tickets == prior);
                status = yk_async_create(space, &next, recordRelease, &attempt);
            }

            HOST_REQUIRE(status == YK_OK && attempt && !next.calls);
            HOST_REQUIRE(yk_async_abandon(space, yk_async_id(attempt)) == YK_OK);
            yk_async_release(attempt);
            for (unsigned i = 2; i < prior; i += 3)
                HOST_REQUIRE(yk_async_post(tokens[i], &result, recordRelease) == YK_OK);
            HOST_REQUIRE(yk_space_pump(space, 0, &steps) == YK_OK && !steps);
            for (unsigned i = 0; i < prior; i += 2)
                HOST_REQUIRE(yk_async_abandon(space, yk_async_id(tokens[i])) == YK_OK);
            HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
            for (auto* token : tokens)
                yk_async_release(token);
            probe = nullptr;
            HOST_REQUIRE(next.calls == 1 && registration.calls == static_cast<int>(prior) && result.calls == static_cast<int>(prior) && allocation.live == 0);
            if (!failed) {
                HOST_REQUIRE(failAt > 1);
                break;
            }
        }
    }
    std::cout << "[coroutine] completion registration allocation failures checked: " << injected << "\n";
}
#endif

void checkOwnership() {
    YkSpace* space = yk_space_create();
    HOST_REQUIRE(space);
    ReleaseLog registration, result, rejected;
    YkAsyncToken* token = nullptr;
    HOST_REQUIRE(yk_async_create(space, &registration, recordRelease, &token) == YK_OK);
    auto id = yk_async_id(token);
    HOST_EXPECT(id != 0, "valid independent token");
    yk_async_retain(token);
    YkStatus accepted = YK_ERR_INVALID_ARG;
    YkStatus duplicate = YK_OK;
    std::thread producer([&] {
        accepted = yk_async_post(token, &result, recordRelease);
        duplicate = yk_async_post(token, &rejected, recordRelease);
        yk_async_release(token);
    });
    producer.join();
    HOST_EXPECT(accepted == YK_OK && duplicate == YK_ERR_DENIED, "only one value enters the inbox");
    HOST_EXPECT(!registration.calls && !result.calls && !rejected.calls, "post does not invoke cleanup");
    void* event = nullptr;
    void* same = nullptr;
    HOST_REQUIRE(yk_space_completion_event(space, &event) == YK_OK && event);
    HOST_REQUIRE(yk_space_completion_event(space, &same) == YK_OK && same == event);
    HOST_EXPECT(WaitForSingleObject(event, 0) == WAIT_OBJECT_0 && WaitForSingleObject(event, 0) == WAIT_OBJECT_0, "creating an event after post preserves the notification");
    uint32_t steps = 1;
    HOST_EXPECT(yk_space_pump(space, 0, &steps) == YK_OK && !steps, "accept before registration");
    HOST_EXPECT(WaitForSingleObject(event, 0) == WAIT_TIMEOUT, "accepting the last notification resets the event");
    HOST_EXPECT(yk_async_abandon(space, id) == YK_OK, "retire accepted token");
    HOST_EXPECT(yk_async_abandon(space, id) == YK_ERR_NOT_FOUND, "cannot release a token twice");
    HOST_EXPECT(yk_async_post(token, &rejected, recordRelease) == YK_ERR_DENIED, "late notification");
    HOST_EXPECT(registration.calls == 1 && result.calls == 1 && !result.wrongThread && !rejected.calls, "caller retains rejected payload");
    YkAsyncToken* other = nullptr;
    HOST_REQUIRE(yk_async_create(space, &registration, recordRelease, &other) == YK_OK);
    HOST_EXPECT(yk_async_id(other) != id, "retired ids are not recycled");
    HOST_EXPECT(yk_async_post(other, &result, recordRelease) == YK_OK, "second notification");
    YkAsyncToken* third = nullptr;
    HOST_REQUIRE(yk_async_create(space, &registration, recordRelease, &third) == YK_OK);
    HOST_REQUIRE(yk_async_post(third, &result, recordRelease) == YK_OK);
    HOST_REQUIRE(yk_async_abandon(space, yk_async_id(third)) == YK_OK);
    yk_async_release(third);
    HOST_EXPECT(WaitForSingleObject(event, 0) == WAIT_OBJECT_0, "abandoning the tail leaves earlier notifications signalled");
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    HOST_EXPECT(registration.calls == 3 && result.calls == 3 && !result.wrongThread, "destroy owns queued result");
    HOST_EXPECT(yk_async_post(other, &rejected, recordRelease) == YK_ERR_DENIED && !rejected.calls, "post to closed inbox");
    yk_async_release(other);
    yk_async_release(token);
}

constexpr const char* ticketTypes[] = {"ULong"};
constexpr YkHostFuncSig waitSig{0, 1, ticketTypes, "Long"};

struct ReentrantWait {
    YkSpace* space;
    bool cancel;
    YkTask* task = nullptr;
    ReleaseLog registration, payload, original, replacement;

    static void release(void* data) {
        auto& self = *static_cast<ReentrantWait*>(data);
        recordRelease(&self.registration);
        if (self.cancel) {
            HOST_REQUIRE(yk_task_release(self.space, self.task) == YK_OK);
            self.task = nullptr;
        }
    }

    static YkStatus convert(YkSpace* space, void* data, void* payload, void* ret) {
        auto& self = *static_cast<ReentrantWait*>(data);
        HOST_REQUIRE(payload == &self.payload && !self.payload.calls && !self.registration.calls);
        // 旧请求持有原绑定，转换中更换登记项只影响以后装载的模块
        auto later = [](YkSpace*, void*, YkSuspendCall*, void*, void* out) {
            int64_t value = 73;
            std::memcpy(out, &value, sizeof(value));
            return YK_OK;
        };
        HOST_REQUIRE(yk_space_bind_suspend(space, "steps.wait", later, &self.replacement, recordRelease, &waitSig) == YK_OK && !self.original.calls);
        HOST_REQUIRE(yk_task_step(space, self.task) == YK_ERR_DENIED);
        HOST_REQUIRE(hosttest::callInt(space, "coro_io", "events") == 12 && yk_gc_collect(space) == YK_OK);
        int64_t value = 42;
        std::memcpy(ret, &value, sizeof(value));
        return self.cancel ? yk_task_cancel(space, self.task) : YK_OK;
    }
};

void checkReentrantWait(bool vm, bool cancel, bool structured) {
    using namespace hosttest;
    using namespace hosttest::coroutine;
    auto* space = vm ? newVmSpace() : newAotSpace();
    ReentrantWait request{space, cancel};
    auto wait = [](YkSpace*, void*, YkSuspendCall* call, void* args, void*) {
        uint64_t id;
        std::memcpy(&id, args, sizeof(id));
        return yk_suspend_await(call, id, ReentrantWait::convert);
    };
    ReleaseLog rejected;
    const YkHostFuncSig invalid{0, 1, nullptr, "Long"};
    HOST_REQUIRE(yk_space_bind_suspend(space, "steps.wait", wait, &rejected, recordRelease, &invalid) == YK_ERR_INVALID_ARG);
    HOST_REQUIRE(rejected.calls == 1 && !rejected.wrongThread);
    HOST_REQUIRE(yk_space_bind_suspend(space, "steps.wait", wait, &request.original, recordRelease, &waitSig) == YK_OK);
    // Unit 没有可写的返回槽，直接调用与转换回调均收到空指针
    YkAsyncToken* token = nullptr;
    unsigned conversions = 0;
    HOST_REQUIRE(yk_async_create(space, &conversions, nullptr, &token) == YK_OK);
    uint64_t pauseId = yk_async_id(token);
    const YkHostFuncSig pauseSig{0, 0, nullptr, "Unit"};
    auto pause = [](YkSpace*, void* data, YkSuspendCall* call, void*, void* ret) {
        HOST_REQUIRE(!ret);
        return yk_suspend_await(call, *static_cast<uint64_t*>(data), [](YkSpace*, void* counter, void*, void* out) {
            HOST_REQUIRE(!out);
            ++*static_cast<unsigned*>(counter);
            return YK_OK;
        });
    };
    HOST_REQUIRE(yk_space_bind_suspend(space, "steps.pause", pause, &pauseId, nullptr, &pauseSig) == YK_OK);
    loadImage(space, vm ? YK_CORO_DIR "/coro_io.ykb" : YK_CORO_DIR "/coro_io.ykn");
    loadImage(space, vm ? YK_CORO_DIR "/coro_ui.ykb" : YK_CORO_DIR "/coro_ui.ykn");
    auto* unit = start(space, "unitValue", {}, "Unit");
    HOST_REQUIRE(yk_async_post(token, nullptr, nullptr) == YK_OK);
    yk_async_release(token);
    HOST_REQUIRE(yk_task_step(space, unit) == YK_OK && conversions == 1 && yk_task_result(space, unit, nullptr, 0) == YK_OK);
    HOST_REQUIRE(yk_task_release(space, unit) == YK_OK);

    HOST_REQUIRE(yk_async_create(space, &request, ReentrantWait::release, &token) == YK_OK);
    uint64_t id = yk_async_id(token);
    request.task = start(space, structured ? "displayWhileWatching" : "displayResult", {"ULong"}, "Int", &id, sizeof(id));
    HOST_REQUIRE(yk_async_post(token, &request.payload, recordRelease) == YK_OK);
    yk_async_release(token);
    if (structured) {
        // 转换中取消父任务，归还回调还可释放正在驱动的外部句柄
        HOST_REQUIRE(yk_task_run(space, request.task) == YK_OK);
        HOST_REQUIRE(callInt(space, "coro_ui", "treePath") == 12);
    } else {
        HOST_REQUIRE(yk_task_step(space, request.task) == YK_OK);
    }
    HOST_REQUIRE(!stats(space).active && !stats(space).tickets && request.registration.calls == 1 && request.payload.calls == 1);
    HOST_REQUIRE(callInt(space, "coro_io", "events") == (cancel ? 124568 : 12345678) && callInt(space, "coro_ui", "shown") == (cancel ? -1 : 42));
    if (!cancel)
        HOST_REQUIRE(intResult(space, request.task) == 42 && yk_task_release(space, request.task) == YK_OK);
    if (vm) {
        auto bytes = readBytes(YK_CORO_DIR "/coro_ui.ykb");
        HOST_REQUIRE(yk_space_hot_replace_module(space, bytes.data(), bytes.size()) == YK_OK);
        auto* next = start(space, "waitOnly", {"ULong"}, "Long", &id, sizeof(id));
        int64_t value = 0;
        HOST_REQUIRE(yk_task_result(space, next, &value, sizeof(value)) == YK_OK && value == 73 && yk_task_release(space, next) == YK_OK);
    }
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK && request.original.calls == 1 && request.replacement.calls == 1);
    HOST_REQUIRE(!request.registration.wrongThread && !request.payload.wrongThread && !request.original.wrongThread && !request.replacement.wrongThread);
}

void checkRace() {
    constexpr size_t count = 1024;
    YkSpace* space = yk_space_create();
    HOST_REQUIRE(space);
    ReleaseLog registrations, results;
    std::array<YkAsyncToken*, count> tokens{};
    for (auto& token : tokens)
        HOST_REQUIRE(yk_async_create(space, &registrations, recordRelease, &token) == YK_OK);
    std::atomic<int> accepted{0}, denied{0}, late{0};
    HANDLE start = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE closed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HOST_REQUIRE(start && closed);
    std::array<std::thread, 4> workers;
    for (size_t n = 0; n < workers.size(); ++n) {
        workers[n] = std::thread([&, n] {
            WaitForSingleObject(start, INFINITE);
            for (size_t i = n; i < count; i += workers.size()) {
                auto status = yk_async_post(tokens[i], &results, recordRelease);
                if (status == YK_OK)
                    ++accepted;
                else if (status == YK_ERR_DENIED)
                    ++denied;
            }
            WaitForSingleObject(closed, INFINITE);
            for (size_t i = n; i < count; i += workers.size()) {
                if (yk_async_post(tokens[i], &results, recordRelease) == YK_ERR_DENIED)
                    ++late;
                yk_async_release(tokens[i]);
            }
        });
    }
    SetEvent(start);
    for (size_t i = 0; i < count / 4; ++i)
        HOST_REQUIRE(yk_async_abandon(space, yk_async_id(tokens[i])) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    SetEvent(closed);
    for (auto& worker : workers)
        worker.join();
    CloseHandle(start);
    CloseHandle(closed);
    HOST_EXPECT(accepted + denied == count && late == count, "every producer receives an ownership decision");
    HOST_EXPECT(registrations.calls == count && !registrations.wrongThread, "one registration release per token");
    HOST_EXPECT(results.calls == accepted && !results.wrongThread, "accepted payloads released once by original thread");
}

} // namespace

int runCoroutineCompletionTests() {
    int before = hosttest::failures();
#ifdef YK_CORO_TEST_ALLOCATIONS
    checkAllocationFailures();
#endif
    checkOwnership();
    for (bool vm : {true, false})
        for (bool cancel : {false, true})
            for (bool structured : {false, true})
                checkReentrantWait(vm, cancel, structured);
    checkRace();
    return hosttest::failures() - before;
}
