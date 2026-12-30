#include "host_groups.h"
#include "coroutine_support.hpp"
#ifdef YK_CORO_TEST_ALLOCATIONS
#include "coroutine_allocation.h"
#endif

#include <algorithm>
#include <array>
#include <thread>

namespace {

using namespace hosttest;
using namespace hosttest::coroutine;

struct Clock {
    uint64_t now = 100;
    uint32_t reads = 0;
    YkString* foreign = nullptr;

    static uint64_t read(void* data) {
        auto& self = *static_cast<Clock*>(data);
        ++self.reads;
        return self.now;
    }
};

struct Payload {
    DWORD owner = GetCurrentThreadId();
    int released = 0;

    static void release(void* data) {
        auto& self = *static_cast<Payload*>(data);
        HOST_REQUIRE(self.owner == GetCurrentThreadId());
        ++self.released;
    }
};

struct Delivery {
    DWORD owner = GetCurrentThreadId();
    int conversions = 0;
    int returned = 0;
    void* box = nullptr;
    bool fail = false;

    static void releaseRegistration(void* data) {
        auto& self = *static_cast<Delivery*>(data);
        HOST_REQUIRE(self.owner == GetCurrentThreadId());
        ++self.returned;
    }

    static YkStatus convert(YkSpace* space, void* resource, void* payload, void* ret) {
        auto& self = *static_cast<Delivery*>(resource);
        HOST_REQUIRE(self.owner == GetCurrentThreadId() && payload && !self.returned && !static_cast<Payload*>(payload)->released);
        ++self.conversions;
        if (self.fail)
            return YK_ERR_INVALID_ARG;
        void* result = self.box ? self.box : yk_string_new(space, "after", 5u);
        std::memcpy(ret, &result, sizeof(result));
        // 原生帧退出前强制收集，结果只由精确的等待槽保活
        return yk_gc_collect(space);
    }
};

YkStatus timer(YkSpace* space, void*, YkSuspendCall* call, void* args, void*) {
    uint64_t delta;
    std::memcpy(&delta, args, sizeof(delta));
    uint32_t steps;
    HOST_REQUIRE(yk_space_pump(space, 1, &steps) == YK_ERR_DENIED);
    auto status = yk_suspend_delay(call, delta);
    if (status == YK_OK)
        HOST_REQUIRE(yk_suspend_yield(call) == YK_ERR_DENIED);
    return status;
}

YkStatus readValue(YkSpace* space, void*, YkSuspendCall* call, void* args, void* ret) {
    uint64_t id;
    std::memcpy(&id, args, sizeof(id));
    HOST_REQUIRE(yk_suspend_yield(call) == YK_ERR_INVALID_ARG);
    if (!id) {
        auto* text = yk_string_new(space, "now", 3u);
        std::memcpy(ret, &text, sizeof(text));
        return YK_OK;
    }
    HOST_REQUIRE(yk_suspend_await(call, id, nullptr) == YK_ERR_INVALID_ARG);
    return yk_suspend_await(call, id, Delivery::convert);
}

YkStatus readMaybe(YkSpace*, void*, YkSuspendCall* call, void* args, void* ret) {
    uint64_t id;
    std::memcpy(&id, args, sizeof(id));
    if (!id) {
        *static_cast<uint8_t*>(ret) = 0;
        return YK_OK;
    }
    return yk_suspend_await(call, id, [](YkSpace*, void*, void* payload, void* result) {
        std::memcpy(result, payload, 1);
        return YK_OK;
    });
}

struct Labels {
    YkString* value;
    uint8_t has;
};

YkStatus writeLabels(YkSpace* space, YkString* value, void* ret) {
    auto* labels = static_cast<Labels*>(ret);
    labels->value = value;
    labels->has = 1;
    return yk_gc_collect(space);
}

YkStatus readLabels(YkSpace* space, void* data, YkSuspendCall* call, void* args, void* ret) {
    uint64_t id;
    std::memcpy(&id, args, sizeof(id));
    auto* foreign = static_cast<Clock*>(data)->foreign;
    if (foreign)
        HOST_REQUIRE(writeLabels(space, foreign, ret) == YK_OK);
    if (!id)
        return foreign ? YK_OK : writeLabels(space, yk_string_from_cstr(space, "sync"), ret);
    return yk_suspend_await(call, id, [](YkSpace* owner, void* resource, void*, void* result) {
        auto* value = resource ? static_cast<YkString*>(resource) : yk_string_from_cstr(owner, "async");
        return writeLabels(owner, value, result);
    });
}

YkStatus invalidReturn(YkSpace*, void*, YkSuspendCall* call, void* args, void*) {
    uint64_t id;
    std::memcpy(&id, args, sizeof(id));
    return id ? yk_suspend_await(call, id, [](YkSpace*, void*, void*, void*) { return YK_OK; }) : YK_OK;
}

void echo(YkSpace*, void* args, void* ret) {
    std::memcpy(ret, args, sizeof(YkClosure*));
}

constexpr const char* module = "coro_host";

YkSpace* openScheduler(bool vm, Clock& clock) {
    const char* id = "ULong";
    const char* callback = "SuspendFn(Int)->Int";
    const YkHostFuncSig pause{0u, 1u, &id, "Unit"};
    const YkHostFuncSig text{0u, 1u, &id, "String"};
    const YkHostFuncSig maybe{0u, 1u, &id, "Unit?"};
    const YkHostFuncSig labels{0u, 1u, &id, "InlineArray<String,1>?"};
    const YkHostFuncSig stop{0u, 1u, &id, "Nothing"};
    const YkHostFuncSig box{0u, 1u, &id, "coro_host.Box<String>"};
    const YkHostFuncSig actions{0u, 1u, &id, "Array<SuspendFn(Int)->Int>"};
    const YkHostFuncSig transform{0u, 1u, &callback, callback};
    for (int mismatch : {1, 2, 0}) {
        auto* space = vm ? newVmSpace() : newAotSpace();
        HOST_REQUIRE(yk_space_set_clock(space, Clock::read, &clock) == YK_OK);
        if (mismatch == 1)
            HOST_REQUIRE(yk_space_bind_native(space, "host.timer", echo, &pause) == YK_OK);
        else
            HOST_REQUIRE(yk_space_bind_suspend(space, "host.timer", timer, nullptr, nullptr, &pause) == YK_OK);
        if (mismatch == 2)
            HOST_REQUIRE(yk_space_bind_suspend(space, "host.echo", readValue, nullptr, nullptr, &transform) == YK_OK);
        else
            HOST_REQUIRE(yk_space_bind_native(space, "host.echo", echo, &transform) == YK_OK);
        HOST_REQUIRE(yk_space_bind_suspend(space, "host.labels", readLabels, &clock, nullptr, &labels) == YK_OK);
        HOST_REQUIRE(yk_space_bind_suspend(space, "host.maybe", readMaybe, nullptr, nullptr, &maybe) == YK_OK);
        HOST_REQUIRE(yk_space_bind_suspend(space, "host.stop", invalidReturn, nullptr, nullptr, &stop) == YK_OK);
        HOST_REQUIRE(yk_space_bind_suspend(space, "host.text", readValue, nullptr, nullptr, &text) == YK_OK);
        HOST_REQUIRE(yk_space_bind_suspend(space, "host.box", readValue, nullptr, nullptr, &box) == YK_OK);
        HOST_REQUIRE(yk_space_bind_suspend(space, "host.actions", readValue, nullptr, nullptr, &actions) == YK_OK);
        auto status = yk_space_load_module_file(space, vm ? YK_CORO_DIR "/coro_host.ykb" : YK_CORO_DIR "/coro_host.ykn", nullptr, 0);
        if (!mismatch) {
            if (status != YK_OK)
                std::cerr << lastError(space) << '\n';
            HOST_REQUIRE(status == YK_OK);
            return space;
        }
        HOST_REQUIRE(status == YK_ERR_BAD_MODULE && lastError(space).find("suspension mismatch") != std::string::npos);
        HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    }
    return nullptr;
}

YkTask* delayed(YkSpace* space, int32_t value, uint64_t ms) {
    struct {
        int32_t value;
        uint64_t ms;
    } args{value, ms};
    return start(space, "after", {"Int", "ULong"}, "Int", &args, sizeof(args), module);
}

uint32_t timeout(YkSpace* space) {
    uint32_t value;
    HOST_REQUIRE(yk_space_next_timeout(space, &value) == YK_OK);
    return value;
}

void pump(YkSpace* space, uint32_t budget, uint32_t expected) {
    uint32_t steps;
    HOST_REQUIRE(yk_space_pump(space, budget, &steps) == YK_OK && steps == expected);
}

#ifdef YK_CORO_TEST_ALLOCATIONS
void checkTimerAllocations(bool vm) {
    for (unsigned prior : {0u, 8u, 16u}) {
        AllocationProbe allocation;
        probe = &allocation;
        Clock clock;
        auto* space = openScheduler(vm, clock);
        std::vector<YkTask*> timers;
        for (unsigned i = 0; i < prior; ++i)
            timers.push_back(delayed(space, static_cast<int32_t>(i), i + 1));

        // 分别让任务分配和定时堆首次建立或扩容失败，原定时器仍须按期交付
        struct {
            int32_t code;
            uint64_t delay;
        } args{100, 50};
        for (unsigned fail : {1u, 2u}) {
            allocation.attempts = 0;
            allocation.failAt = fail;
            YkTask* task = nullptr;
            auto status = launch(space, module, "after", {"Int", "ULong"}, "Int", &args, sizeof(args), &task);
            allocation.failAt = 0;
            // 定时堆失败后独立任务还会尝试保存一次失败诊断
            HOST_REQUIRE(allocation.attempts == (fail == 1 ? 1u : 3u));
            if (fail == 1) {
                HOST_REQUIRE(status == YK_ERR_OOM && !task);
            } else {
                HOST_REQUIRE(status == YK_ERR_PANIC && task && lastError(space).find("scheduling timer") != std::string::npos);
                HOST_REQUIRE(state(space, task) == YK_TASK_PANICKED && yk_task_release(space, task) == YK_OK);
            }
            HOST_REQUIRE(stats(space).active == prior && timeout(space) == (prior ? 1u : UINT32_MAX));
        }
        timers.push_back(delayed(space, 100, 50));
        clock.now += 50;
        for (unsigned i = 0; i <= prior; ++i) {
            pump(space, 1, 1);
            HOST_REQUIRE(intResult(space, timers[i]) == (i == prior ? 100 : static_cast<int32_t>(i)));
            HOST_REQUIRE(yk_task_release(space, timers[i]) == YK_OK);
        }
        HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
        probe = nullptr;
        HOST_REQUIRE(!allocation.live);
    }
}
#endif

void checkTimers(YkSpace* space, Clock& clock) {
    HOST_REQUIRE(timeout(space) == UINT32_MAX && clock.reads == 0u);
    auto* immediate = delayed(space, 1, 0);
    HOST_REQUIRE(timeout(space) == 0u && clock.reads == 0u);
    HOST_REQUIRE(yk_space_set_clock(space, nullptr, nullptr) == YK_ERR_DENIED);
    pump(space, 1, 1);
    HOST_REQUIRE(intResult(space, immediate) == 1 && yk_task_release(space, immediate) == YK_OK);
    const int prior = callInt(space, module, "cleanups");
    struct Item {
        uint64_t delay;
        int32_t value;
        YkTask* task;
    };
    std::vector<Item> entries;
    for (int i = 1; i <= 49; ++i) {
        uint64_t delay = (i * 17) % 9 + 1;
        auto* task = delayed(space, i, delay);
        HOST_REQUIRE(state(space, task) == YK_TASK_WAITING && yk_task_step(space, task) == YK_ERR_NOT_FOUND);
        entries.push_back({delay, i, task});
    }
    for (auto& item : entries) {
        if (item.value % 4 == 0) {
            cancel(space, item.task);
            item.task = nullptr;
        }
    }
    std::stable_sort(entries.begin(), entries.end(), [](const Item& a, const Item& b) { return a.delay < b.delay; });
    HOST_REQUIRE(timeout(space) == 1u);
    clock.now += 9;
    for (auto& item : entries) {
        if (!item.task)
            continue;
        HOST_REQUIRE(timeout(space) == 0u);
        pump(space, 1, 1);
        HOST_REQUIRE(intResult(space, item.task) == item.value && callInt(space, module, "observed") == item.value);
        HOST_REQUIRE(yk_task_release(space, item.task) == YK_OK);
    }
    HOST_REQUIRE(callInt(space, module, "cleanups") == prior + 49 && !stats(space).active);
    auto* detached = delayed(space, 91, 100);
    HOST_REQUIRE(yk_task_release(space, detached) == YK_OK && stats(space).active == 1);
    HOST_REQUIRE(timeout(space) == 100u);
    clock.now += 100;
    pump(space, 2, 1);
    HOST_REQUIRE(!stats(space).active && callInt(space, module, "observed") == 91);
    auto* distant = delayed(space, 77, UINT64_MAX);
    HOST_REQUIRE(timeout(space) == UINT32_MAX - 1u);
    clock.now = UINT64_MAX - 1;
    HOST_REQUIRE(timeout(space) == 1);
    ++clock.now;
    pump(space, 10, 1);
    HOST_REQUIRE(intResult(space, distant) == 77 && yk_task_release(space, distant) == YK_OK);
    HOST_REQUIRE(timeout(space) == UINT32_MAX && yk_space_set_clock(space, nullptr, nullptr) == YK_OK);
    clock.now = 1;
    HOST_REQUIRE(yk_space_set_clock(space, Clock::read, &clock) == YK_OK);
}

void* noArgs(YkSpace* space, const char* name, const char* type) {
    const YkHostFuncSig sig{0u, 0u, nullptr, type};
    void* ret = nullptr;
    HOST_REQUIRE(yk_space_call(space, module, name, &sig, nullptr, &ret) == YK_OK && ret);
    return ret;
}

// 返回槽尚未完成契约核验时，GC 只能标记本空间的对象
void checkNativeResultRoots(YkSpace* space, Clock& clock) {
    auto* other = yk_space_create();
    HOST_REQUIRE(other);
    auto* foreign = yk_string_from_cstr(other, "foreign");
    HOST_REQUIRE(foreign);
    clock.foreign = foreign;
    uint64_t sync = 0;
    YkTask* invalid = nullptr;
    HOST_REQUIRE(launch(space, module, "labelCount", {"ULong"}, "Int", &sync, sizeof(sync), &invalid) == YK_ERR_PANIC);
    HOST_REQUIRE(!ykrt_obj_mark(&foreign->header) && yk_task_release(space, invalid) == YK_OK);
    for (int mode : {0, 1, 2}) {
        clock.foreign = mode ? foreign : nullptr;
        YkAsyncToken* token = nullptr;
        if (mode)
            HOST_REQUIRE(yk_async_create(space, mode == 2 ? foreign : nullptr, nullptr, &token) == YK_OK);
        auto id = yk_async_id(token);
        auto* task = start(space, "labelCount", {"ULong"}, "Int", &id, sizeof(id), module);
        if (token) {
            HOST_REQUIRE(yk_async_post(token, nullptr, nullptr) == YK_OK);
            yk_async_release(token);
            auto status = yk_task_step(space, task);
            HOST_REQUIRE(status == (mode == 2 ? YK_ERR_PANIC : YK_OK));
        }
        if (mode == 2) {
            HOST_REQUIRE(!ykrt_obj_mark(&foreign->header) && state(space, task) == YK_TASK_PANICKED);
        } else {
            HOST_REQUIRE(state(space, task) == YK_TASK_READY);
            finish(space, task);
            HOST_REQUIRE(intResult(space, task) == (mode ? 5 : 4));
        }
        HOST_REQUIRE(yk_task_release(space, task) == YK_OK && !stats(space).tickets);
    }
    clock.foreign = nullptr;
    HOST_REQUIRE(yk_space_destroy(other) == YK_OK);
}

void checkAsync(YkSpace* space) {
    uint64_t id = 0;
    auto prior = stats(space);
    auto* immediate = start(space, "text", {"ULong"}, "String", &id, sizeof(id), module);
    HOST_REQUIRE(state(space, immediate) == YK_TASK_DONE && stats(space).frames_allocated == prior.frames_allocated);
    YkString* result = nullptr;
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK && yk_task_result(space, immediate, &result, sizeof(result)) == YK_OK);
    HOST_REQUIRE(std::string(yk_string_data(result)) == "now" && yk_task_release(space, immediate) == YK_OK);
    for (bool wait : {false, true}) {
        YkAsyncToken* token = nullptr;
        if (wait)
            HOST_REQUIRE(yk_async_create(space, nullptr, nullptr, &token) == YK_OK);
        id = yk_async_id(token);
        YkTask* task = nullptr;
        auto status = launch(space, module, "stopNow", {"ULong"}, "Int", &id, sizeof(id), &task);
        if (wait) {
            HOST_REQUIRE(status == YK_OK && yk_async_post(token, nullptr, nullptr) == YK_OK);
            yk_async_release(token);
            status = yk_task_step(space, task);
        }
        HOST_REQUIRE(status == YK_ERR_PANIC && lastError(space).find("Nothing") != std::string::npos);
        HOST_REQUIRE(yk_task_release(space, task) == YK_OK && !stats(space).tickets);
    }

    enum class Mode {
        Normal,
        Cancel,
        Failed,
        Reader,
        ValidBox,
        InvalidBox
    };
    for (auto mode : {Mode::Normal, Mode::Cancel, Mode::Failed, Mode::Reader, Mode::ValidBox, Mode::InvalidBox}) {
        Delivery delivery;
        Payload payload;
        delivery.fail = mode == Mode::Failed;
        const int before = callInt(space, module, "cleanups");
        const bool box = mode == Mode::ValidBox || mode == Mode::InvalidBox;
        if (box) {
            delivery.box = noArgs(space, mode == Mode::ValidBox ? "valid" : "invalid", "AnyRef");
            HOST_REQUIRE(yk_root_add(space, delivery.box) == YK_OK);
        }
        YkAsyncToken* token;
        HOST_REQUIRE(yk_async_create(space, &delivery, Delivery::releaseRegistration, &token) == YK_OK);
        id = yk_async_id(token);
        YkTask* task = nullptr;
        if (mode == Mode::Reader) {
            auto* closure = static_cast<YkClosure*>(noArgs(space, "reader", "SuspendFn(ULong)->String"));
            const char* param = "ULong";
            const YkHostFuncSig sig{0u, 1u, &param, "String"};
            HOST_REQUIRE(yk_closure_start(space, closure, &sig, &id, sizeof(id), &task) == YK_OK);
        } else {
            task = start(space, box ? "unpack" : "text", {"ULong"}, "String", &id, sizeof(id), module);
        }
        HOST_REQUIRE(state(space, task) == YK_TASK_WAITING && timeout(space) == UINT32_MAX);
        // 工作线程只借用生产端凭据和独立结果，任何 GC 数据均由空间侧登记对象持有
        std::thread worker([token, &payload] { HOST_REQUIRE(yk_async_post(token, &payload, Payload::release) == YK_OK); });
        worker.join();
        yk_async_release(token);
        HOST_REQUIRE(timeout(space) == 0 && !delivery.conversions && !payload.released && !delivery.returned);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        if (mode == Mode::Cancel)
            HOST_REQUIRE(yk_task_cancel(space, task) == YK_OK);
        auto status = yk_task_step(space, task);
        HOST_REQUIRE(delivery.conversions == (mode == Mode::Cancel ? 0 : 1) && payload.released == 1 && delivery.returned == 1 && !stats(space).tickets);
        if (mode == Mode::Failed || mode == Mode::InvalidBox) {
            HOST_REQUIRE(status == YK_ERR_PANIC && state(space, task) == YK_TASK_PANICKED);
            HOST_EXPECT(lastError(space).find(mode == Mode::Failed ? "conversion failed" : "invalid return value") != std::string::npos, lastError(space));
        } else if (mode == Mode::Cancel) {
            HOST_REQUIRE(status == YK_OK && state(space, task) == YK_TASK_CANCELLED);
        } else {
            HOST_REQUIRE(status == YK_OK && state(space, task) == YK_TASK_DONE);
            HOST_REQUIRE(yk_gc_collect(space) == YK_OK && yk_task_result(space, task, &result, sizeof(result)) == YK_OK);
            HOST_REQUIRE(std::string(yk_string_data(result)) == (box ? "good" : "after"));
        }
        HOST_EXPECT(callInt(space, module, "cleanups") == before + (mode == Mode::Normal || mode == Mode::Cancel), "only returning and cancelled bodies clean up");
        if (box)
            HOST_REQUIRE(yk_root_remove(space, delivery.box) == YK_OK);
        HOST_REQUIRE(yk_task_release(space, task) == YK_OK && yk_gc_collect(space) == YK_OK);
    }
}

void checkNullableUnit(YkSpace* space) {
    auto* other = yk_space_create();
    HOST_REQUIRE(other);
    for (const uint8_t has : {0u, 1u}) {
        uint8_t value = has;
        auto* echo = start(space, "passMaybe", {"Unit?"}, "Unit?", &value, sizeof(value), module);
        value = 9;
        finish(space, echo);
        HOST_REQUIRE(yk_task_result(space, echo, &value, sizeof(value)) == YK_OK && value == has);
        HOST_REQUIRE(yk_task_release(space, echo) == YK_OK);
        uint8_t copied[] = {9, 88};
        HOST_REQUIRE(yk_space_copy_value(space, other, "Unit?", &value, copied) == YK_OK && copied[0] == has && copied[1] == 88);
        YkAsyncToken* token = nullptr;
        HOST_REQUIRE(yk_async_create(space, nullptr, nullptr, &token) == YK_OK);
        auto id = yk_async_id(token);
        auto* task = start(space, "maybe", {"ULong"}, "Unit?", &id, sizeof(id), module);
        HOST_REQUIRE(yk_async_post(token, &value, nullptr) == YK_OK);
        yk_async_release(token);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK && yk_task_step(space, task) == YK_OK);
        copied[0] = 9;
        HOST_REQUIRE(yk_task_result(space, task, copied, 2) == YK_ERR_INVALID_ARG);
        HOST_REQUIRE(yk_task_result(space, task, copied, 1) == YK_OK && copied[0] == has && copied[1] == 88);
        HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    }
    HOST_REQUIRE(yk_space_destroy(other) == YK_OK);
}

void checkCancelRace(YkSpace* space) {
    constexpr size_t count = 128;
    struct Request {
        Delivery delivery;
        Payload payload;
        YkAsyncToken* token = nullptr;
        YkTask* task = nullptr;
        YkStatus posted = YK_ERR_INVALID_ARG;
    };
    std::array<Request, count> requests;
    const int before = callInt(space, module, "cleanups");
    for (auto& item : requests) {
        HOST_REQUIRE(yk_async_create(space, &item.delivery, Delivery::releaseRegistration, &item.token) == YK_OK);
        uint64_t id = yk_async_id(item.token);
        item.task = start(space, "text", {"ULong"}, "String", &id, sizeof(id), module);
        HOST_REQUIRE(yk_async_abandon(space, id) == YK_ERR_DENIED);
    }
    HANDLE startRace = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HOST_REQUIRE(startRace);
    std::array<std::thread, 4> workers;
    for (size_t n = 0; n < workers.size(); ++n) {
        workers[n] = std::thread([&, n] {
            WaitForSingleObject(startRace, INFINITE);
            for (size_t i = n; i < count; i += workers.size()) {
                auto& item = requests[i];
                item.posted = yk_async_post(item.token, &item.payload, Payload::release);
                yk_async_release(item.token);
            }
        });
    }
    // 生产端投递与逐项取消并发。只要脚本未恢复，已签收或已排队的结果都必须让位给取消
    SetEvent(startRace);
    for (auto& item : requests) {
        HOST_REQUIRE(yk_task_cancel(space, item.task) == YK_OK && yk_task_step(space, item.task) == YK_OK);
        HOST_REQUIRE(state(space, item.task) == YK_TASK_CANCELLED && yk_task_release(space, item.task) == YK_OK);
    }
    for (auto& worker : workers)
        worker.join();
    CloseHandle(startRace);
    for (auto& item : requests) {
        HOST_REQUIRE(item.posted == YK_OK || item.posted == YK_ERR_DENIED);
        HOST_REQUIRE(item.delivery.returned == 1 && !item.delivery.conversions && item.payload.released == (item.posted == YK_OK));
    }
    HOST_REQUIRE(!stats(space).active && !stats(space).tickets && timeout(space) == UINT32_MAX);
    HOST_REQUIRE(callInt(space, module, "cleanups") == before + static_cast<int>(count));
}

void checkActionArray(YkSpace* space) {
    // 外层都是引用数组，元素也都是闭包。只有具体类型证据能区分元素的挂起能力
    for (bool good : {true, false}) {
        Delivery delivery;
        Payload payload;
        delivery.box = noArgs(space, good ? "validActions" : "invalidActions", "AnyRef");
        HOST_REQUIRE(yk_root_add(space, delivery.box) == YK_OK);
        YkAsyncToken* token = nullptr;
        HOST_REQUIRE(yk_async_create(space, &delivery, Delivery::releaseRegistration, &token) == YK_OK);
        auto id = yk_async_id(token);
        auto* task = start(space, "callFirst", {"ULong"}, "Int", &id, sizeof(id), module);
        HOST_REQUIRE(yk_async_post(token, &payload, Payload::release) == YK_OK);
        yk_async_release(token);
        auto status = yk_task_step(space, task);
        HOST_REQUIRE(delivery.conversions == 1 && delivery.returned == 1 && payload.released == 1 && !stats(space).tickets);
        if (good)
            HOST_REQUIRE(status == YK_OK && intResult(space, task) == 42);
        else
            HOST_REQUIRE(status == YK_ERR_PANIC && state(space, task) == YK_TASK_PANICKED && lastError(space).find("Array<SuspendFn(Int)->Int>") != std::string::npos);
        HOST_REQUIRE(yk_root_remove(space, delivery.box) == YK_OK);
        HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    }
}

void checkNativeCallback(YkSpace* space) {
    HOST_REQUIRE(yk_space_set_external_enabled(space, 1) == YK_OK);
    // 两个真实闭包的物理参数布局完全相同，跳板只允许普通函数
    auto allocate = [](YkSpace* sp, void* raw) {
        const YkCallbackParamDesc arg{YK_TYPE_I32, 0, 0, 4, 4, 0};
        const YkCallbackSigDesc sig{1, YK_TYPE_I32, 0, 0, 4, 0, 4, 4, 4, &arg};
        auto* handle = static_cast<YkCallbackHandle*>(yk_callback_alloc(sp, static_cast<YkClosure*>(raw), &sig, 1u));
        if (!handle)
            return YK_ERR_DENIED;
        ykrt_callback_close(sp, handle);
        return YK_OK;
    };
    HOST_REQUIRE(ykrt_space_run_protected(space, allocate, noArgs(space, "regular", "Fn(Int)->Int")) == YK_OK);
    HOST_REQUIRE(ykrt_space_run_protected(space, allocate, noArgs(space, "deferred", "SuspendFn(Int)->Int")) == YK_ERR_PANIC);
    HOST_REQUIRE(lastError(space).find("non-suspend function") != std::string::npos);
    HOST_REQUIRE(yk_space_set_external_enabled(space, 0) == YK_OK);
}

void checkArgumentRoots(YkSpace* space) {
    YkValueRoot* root = nullptr;
    auto* text = yk_string_from_cstr(space, "held");
    HOST_REQUIRE(text);
    HOST_REQUIRE(yk_call_arg_root_create(space, "String", &text, 1, &root) == YK_ERR_INVALID_ARG && !root);
    HOST_REQUIRE(yk_call_arg_root_create(space, "String", &text, 2 * sizeof(text), &root) == YK_ERR_INVALID_ARG && !root);
    HOST_REQUIRE(yk_call_arg_root_create(space, "String", &text, sizeof(text), &root) == YK_OK && root);
    text = nullptr;
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
    std::memcpy(&text, yk_value_root_get(root), sizeof(text));
    HOST_REQUIRE(text && std::strcmp(yk_string_data(text), "held") == 0);
    HOST_REQUIRE(yk_value_root_destroy(root) == YK_OK);
    text = nullptr;
    HOST_REQUIRE(yk_call_arg_root_create(space, "String", &text, sizeof(text), &root) == YK_ERR_INVALID_ARG && !root);
    HOST_REQUIRE(yk_call_arg_root_create(space, "String?", &text, sizeof(text), &root) == YK_OK && root);
    HOST_REQUIRE(yk_value_root_destroy(root) == YK_OK);
    uint8_t unit = 0;
    HOST_REQUIRE(yk_call_arg_root_create(space, "Unit", &unit, 1, &root) == YK_OK && !root);
    struct {
        uint32_t code;
        uint8_t visible;
    } glyph{0x10FFFF, 1};
    HOST_REQUIRE(yk_call_arg_root_create(space, "coro_scalars.Glyph", &glyph, sizeof(glyph), &root) == YK_OK && !root);
    glyph.visible = 2;
    HOST_REQUIRE(yk_call_arg_root_create(space, "coro_scalars.Glyph", &glyph, sizeof(glyph), &root) == YK_ERR_INVALID_ARG && !root);
    glyph = {0xD800, 0};
    HOST_REQUIRE(yk_call_arg_root_create(space, "coro_scalars.Glyph", &glyph, sizeof(glyph), &root) == YK_ERR_INVALID_ARG && !root);
}

struct Scalar {
    uint32_t value;
    size_t size;

    static YkStatus convert(YkSpace*, void*, void* payload, void* ret) {
        auto& self = *static_cast<Scalar*>(payload);
        std::memcpy(ret, &self.value, self.size);
        return YK_OK;
    }

    static YkStatus read(YkSpace* space, void* data, YkSuspendCall* call, void* args, void* ret) {
        uint64_t id;
        std::memcpy(&id, args, sizeof(id));
        return id ? yk_suspend_await(call, id, convert) : convert(space, nullptr, data, ret);
    }
};

void checkScalarContracts(bool vm) {
    auto* space = vm ? newVmSpace() : newAotSpace();
    constexpr const char* script = "coro_scalars";
    const char* idType = "ULong";
    const YkHostFuncSig character{0, 1, &idType, "Char"};
    const YkHostFuncSig boolean{0, 1, &idType, "Boolean"};
    Scalar sample{};
    HOST_REQUIRE(yk_space_bind_suspend(space, "scalar.char", Scalar::read, &sample, nullptr, &character) == YK_OK);
    HOST_REQUIRE(yk_space_bind_suspend(space, "scalar.boolean", Scalar::read, &sample, nullptr, &boolean) == YK_OK);
    loadImage(space, vm ? YK_CORO_DIR "/coro_scalars.ykb" : YK_CORO_DIR "/coro_scalars.ykn");
    checkArgumentRoots(space);

    auto checkArg = [&](const char* name, const char* sig, void* storage, size_t size, bool valid, int32_t expected) {
        YkTask* task = nullptr;
        auto status = launch(space, script, name, {sig}, "Int", storage, size, &task);
        if (!valid) {
            HOST_REQUIRE(status == YK_ERR_INVALID_ARG && !task);
            return;
        }
        HOST_REQUIRE(status == YK_OK && task && state(space, task) == YK_TASK_DONE);
        HOST_REQUIRE(intResult(space, task) == expected && yk_task_release(space, task) == YK_OK);
    };
    auto checkScalar = [&](bool flag, uint32_t value, bool valid) {
        sample = {value, flag ? 1u : 4u};
        checkArg(flag ? "flagArg" : "charArg", flag ? "Boolean" : "Char", &sample.value, sample.size, valid, static_cast<int32_t>(value));
        for (bool async : {false, true}) {
            YkAsyncToken* token = nullptr;
            if (async)
                HOST_REQUIRE(yk_async_create(space, nullptr, nullptr, &token) == YK_OK);
            uint64_t id = yk_async_id(token);
            YkTask* task = nullptr;
            auto status = launch(space, script, flag ? "flagResult" : "charResult", {"ULong"}, "Int", &id, sizeof(id), &task);
            if (async) {
                HOST_REQUIRE(status == YK_OK && task && state(space, task) == YK_TASK_WAITING);
                HOST_REQUIRE(yk_async_post(token, &sample, nullptr) == YK_OK);
                yk_async_release(token);
                status = yk_task_step(space, task);
            }
            if (valid) {
                HOST_REQUIRE(status == YK_OK && task && state(space, task) == YK_TASK_DONE && intResult(space, task) == static_cast<int32_t>(value));
            } else {
                HOST_REQUIRE(status == YK_ERR_PANIC && task && state(space, task) == YK_TASK_PANICKED);
                HOST_EXPECT(lastError(space).find(flag ? "Boolean" : "Unicode scalar") != std::string::npos, lastError(space));
            }
            HOST_REQUIRE(yk_task_release(space, task) == YK_OK && !stats(space).tickets);
        }
    };
    for (uint32_t code : {0u, 0xD7FFu, 0xE000u, 0x10FFFFu})
        checkScalar(false, code, true);
    for (uint32_t code : {0xD800u, 0xDFFFu, 0x110000u})
        checkScalar(false, code, false);
    for (uint32_t flag : {0u, 1u, 2u})
        checkScalar(true, flag, flag <= 1u);

    struct {
        uint32_t code;
        uint8_t has;
    } optional{0xD800, 0};
    checkArg("optionalArg", "InlineArray<Char,1>?", &optional, sizeof(optional), true, -1);
    optional.has = 1;
    checkArg("optionalArg", "InlineArray<Char,1>?", &optional, sizeof(optional), false, 0);
    optional = {42, 2};
    checkArg("optionalArg", "InlineArray<Char,1>?", &optional, sizeof(optional), false, 0);
    optional.has = 1;
    checkArg("optionalArg", "InlineArray<Char,1>?", &optional, sizeof(optional), true, 42);
    YkArray* array = nullptr;
    const uint8_t flags[] = {1, 0};
    HOST_REQUIRE(yk_array_new_values(space, "Boolean", 2, flags, &array) == YK_OK);
    size_t count = 0;
    auto* raw = static_cast<uint8_t*>(yk_array_data_mut(space, array, "Boolean", &count));
    HOST_REQUIRE(raw && count == 2);
    raw[1] = 2;
    checkArg("arrayArg", "Array<Boolean>", &array, sizeof(array), false, 0);
    raw[1] = 1;
    checkArg("arrayArg", "Array<Boolean>", &array, sizeof(array), true, 1);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

void checkContracts(YkSpace* space, Clock& clock) {
    const char* idType = "ULong";
    const YkHostFuncSig sig{0u, 1u, &idType, "String"};
    const YkHostFuncSig ordinary{0u, 0u, nullptr, "Int"};
    YkFuncHandle* function = nullptr;
    HOST_REQUIRE(yk_space_resolve_func(space, module, "text", &sig, &function) == YK_ERR_DENIED && !function);
    HOST_REQUIRE(yk_space_resolve_suspend(space, module, "observed", &ordinary, &function) == YK_ERR_DENIED && !function);
    YkTask* task = nullptr;
    HOST_REQUIRE(yk_space_resolve_func(space, module, "observed", &ordinary, &function) == YK_OK);
    HOST_REQUIRE(yk_func_handle_start(space, function, nullptr, 0, &task) == YK_ERR_DENIED && !task);
    HOST_REQUIRE(yk_func_handle_release(space, function) == YK_OK);
    HOST_REQUIRE(yk_space_resolve_suspend(space, module, "text", &sig, &function) == YK_OK);
    uint64_t id = 0;
    YkString* value = nullptr;
    HOST_REQUIRE(yk_func_handle_call(space, function, &id, &value) == YK_ERR_DENIED && !value);
    HOST_REQUIRE(yk_func_handle_start(space, function, &id, sizeof(id) - 1, &task) == YK_ERR_INVALID_ARG && !task);
    HOST_REQUIRE(yk_func_handle_start(space, function, &id, sizeof(id) + 1, &task) == YK_ERR_INVALID_ARG && !task);
    HOST_REQUIRE(yk_func_handle_release(space, function) == YK_OK);
    HOST_REQUIRE(launch(space, module, "text", {"Long"}, "String", &id, sizeof(id), &task) == YK_ERR_INVALID_ARG && !task);
    HOST_REQUIRE(launch(space, module, "text", {"ULong"}, "AnyRef", &id, sizeof(id), &task) == YK_ERR_INVALID_ARG && !task);

    struct {
        void* action;
        int32_t n;
    } args{noArgs(space, "regular", "Fn(Int)->Int"), 40};
    HOST_REQUIRE(launch(space, module, "apply", {"SuspendFn(Int)->Int", "Int"}, "Int", &args, sizeof(args), &task) == YK_ERR_INVALID_ARG && !task);
    args.action = noArgs(space, "deferred", "SuspendFn(Int)->Int");
    task = start(space, "apply", {"SuspendFn(Int)->Int", "Int"}, "Int", &args, sizeof(args), module);
    HOST_REQUIRE(timeout(space) == 1 && yk_gc_collect(space) == YK_OK);
    ++clock.now;
    pump(space, 1, 1);
    HOST_REQUIRE(intResult(space, task) == 41 && yk_task_release(space, task) == YK_OK);

    auto* maker = start(space, "receiver", {}, "SuspendReceiverFn(String,Int)->Int", nullptr, 0, module);
    YkClosure* receiver = nullptr;
    HOST_REQUIRE(yk_task_result(space, maker, &receiver, sizeof(receiver)) == YK_OK && receiver);
    const char* types[] = {"String", "Int"};
    const YkHostFuncSig method{0u, 2u, types, "Int"};
    args.action = yk_string_new(space, "test", 4u);
    HOST_REQUIRE(yk_closure_start(space, receiver, &method, &args, sizeof(args), &task) == YK_OK);
    HOST_REQUIRE(yk_task_release(space, maker) == YK_OK);
    finish(space, task);
    HOST_REQUIRE(intResult(space, task) == 44 && yk_task_release(space, task) == YK_OK);
}

} // namespace

int runCoroutineSchedulerTests() {
    int before = hosttest::failures();
    for (bool vm : {true, false}) {
#ifdef YK_CORO_TEST_ALLOCATIONS
        checkTimerAllocations(vm);
#endif
        Clock clock;
        checkScalarContracts(vm);
        auto* space = openScheduler(vm, clock);
        checkTimers(space, clock);
        checkNativeResultRoots(space, clock);
        checkAsync(space);
        checkNullableUnit(space);
        checkCancelRace(space);
        checkActionArray(space);
        checkNativeCallback(space);
        checkContracts(space, clock);
        auto* pending = delayed(space, 7, 100);
        HOST_REQUIRE(yk_task_release(space, pending) == YK_OK);
        HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    }
    return hosttest::failures() - before;
}
