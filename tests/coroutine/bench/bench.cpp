#include "yaniko/runtime.h"
#include "../steps.h"
#include "core/space_internal.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;

void require(bool ok, const char* message) {
    if (!ok) {
        std::cerr << "Benchmark failed: " << message << '\n';
        std::exit(1);
    }
}

void check(YkSpace* space, YkStatus status) {
    if (status != YK_OK) {
        std::cerr << "Unexpected status " << status << '\n';
        require(false, yk_space_last_error(space));
    }
}

double ns(Clock::time_point begin) {
    return std::chrono::duration<double, std::nano>(Clock::now() - begin).count();
}

template <class F> double median(F sample) {
    std::array<double, 7> samples;
    for (auto& value : samples)
        value = sample();
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2];
}

YkGcStats gcStats(YkSpace* space) {
    YkGcStats result{};
    yk_gc_stats(space, &result);
    return result;
}

// 用无符号算术独立核对脚本的补码回绕，参考值始终在计时区外计算
int32_t expectedCalls(uint32_t count) {
    uint32_t value = 1;
    for (uint32_t i = 0; i < count; ++i)
        value = (value * 31u + 7u) ^ i;
    return static_cast<int32_t>(value);
}

// 基线与当前版从同一处测量普通调用，分别链接本版运行时
template <typename F> void timedCalls(YkSpace* space, F call) {
    constexpr int32_t count = 1000000;
    const auto expected = expectedCalls(count);
    auto run = [&]() {
        auto begin = Clock::now();
        call(count, expected);
        return ns(begin) / count;
    };
    run();
    const auto before = gcStats(space);
    const double time = median(run);
    require(gcStats(space).total_alloc_bytes == before.total_alloc_bytes, "allocated managed data on synchronous calls");
    std::cout << "call_ns " << time << '\n';
}

void ordinary(YkSpace* space) {
    const char* args[] = {"Int"};
    const YkHostFuncSig sig{0u, 1u, args, "Int"};
    timedCalls(space, [&](int32_t count, int32_t expected) {
        int32_t value = 0;
        check(space, yk_space_call(space, "sync_calls", "calls", &sig, &count, &value));
        require(value == expected, "unexpected synchronous result");
    });
}

struct Memory {
    int64_t address = 0;
    int64_t reserved = 0;
    int64_t commit = 0;
    int64_t working = 0;
};

Memory memory() {
    Memory m{};
    MEMORY_BASIC_INFORMATION region{};
    for (uintptr_t ptr = 0; VirtualQuery(reinterpret_cast<void*>(ptr), &region, sizeof(region));) {
        if (region.Type == MEM_PRIVATE) {
            m.address += static_cast<int64_t>(region.RegionSize);
            if (region.State == MEM_RESERVE)
                m.reserved += static_cast<int64_t>(region.RegionSize);
        }
        ptr = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
        if (ptr == 0)
            break;
    }
    PROCESS_MEMORY_COUNTERS_EX stats{};
    require(GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&stats), sizeof(stats)) != 0, "GetProcessMemoryInfo");
    m.commit = static_cast<int64_t>(stats.PrivateUsage);
    m.working = static_cast<int64_t>(stats.WorkingSetSize);
    return m;
}

YkTaskStats stats(YkSpace* space) {
    YkTaskStats result{};
    check(space, yk_space_task_stats(space, &result));
    return result;
}

struct WaitArgs;

template <typename T> YkTask* start(YkSpace* space, const char* name, T args) {
    YkTask* task = nullptr;
    const char* params[] = {std::is_same_v<T, WaitArgs> ? "ULong" : "Int", "Int"};
    const YkHostFuncSig sig{0u, std::is_same_v<T, int32_t> ? 1u : 2u, params, "Int"};
    check(space, yk_space_start_task(space, "coro_tasks", name, &sig, &args, sizeof(T), &task));
    return task;
}

void verifyAndRelease(YkSpace* space, YkTask* task, int32_t expected) {
    int32_t value = 0;
    check(space, yk_task_result(space, task, &value, sizeof(value)));
    require(value == expected, "unexpected result");
    check(space, yk_task_release(space, task));
}

void quick(YkSpace* space) {
    timedCalls(space, [&](int32_t count, int32_t expected) { verifyAndRelease(space, start(space, "calls", count), expected); });
    std::cout << "task_ns " << median([&]() {
        auto begin = Clock::now();
        for (int i = 0; i < 10000; ++i)
            verifyAndRelease(space, start(space, "calls", 1), expectedCalls(1));
        return ns(begin) / 10000;
    }) << '\n';
    const char* param = "Int";
    const YkHostFuncSig sig{0u, 1u, &param, "Int"};
    YkFuncHandle* handle = nullptr;
    check(space, yk_space_resolve_suspend(space, "coro_tasks", "calls", &sig, &handle));
    std::cout << "resolved_task_ns " << median([&]() {
        int32_t n = 1;
        auto begin = Clock::now();
        for (int i = 0; i < 10000; ++i) {
            YkTask* task = nullptr;
            check(space, yk_func_handle_start(space, handle, &n, sizeof(n), &task));
            verifyAndRelease(space, task, expectedCalls(1));
        }
        return ns(begin) / 10000;
    }) << '\n';
    check(space, yk_func_handle_release(space, handle));
}

struct YieldArgs {
    int32_t depth;
    int32_t rounds;
};

void yields(YkSpace* space, int depth) {
    constexpr int rounds = 100000;
    auto run = [&]() {
        auto before = stats(space);
        auto* task = start(space, "yielding", YieldArgs{depth, rounds});
        auto begin = Clock::now();
        for (int i = 0; i < rounds; ++i)
            check(space, yk_task_step(space, task));
        auto elapsed = ns(begin);
        verifyAndRelease(space, task, rounds + depth);
        require(stats(space).frames_allocated - before.frames_allocated == static_cast<uint64_t>(rounds + depth), "incorrect number of yields");
        return elapsed / rounds;
    };
    run();
    auto before = stats(space);
    std::cout << "yield_ns " << median(run) << '\n';
    std::cout << "frame_B " << double(stats(space).frame_bytes - before.frame_bytes) / (stats(space).frames_allocated - before.frames_allocated) << '\n';
}

struct WaitArgs {
    uint64_t token;
    int32_t depth;
};

void reportPending(YkSpace* space, const YkTaskStats& base, const Memory& initial, const Memory& held, int32_t count) {
    std::cout << "frame_B " << double(stats(space).frame_bytes - base.frame_bytes) / count << '\n';
    std::cout << "address_B " << double(held.address - initial.address) / count << '\n';
    std::cout << "reserve_B " << double(held.reserved - initial.reserved) / count << '\n';
    std::cout << "private_B " << double(held.commit - initial.commit) / count << '\n';
    std::cout << "working_B " << double(held.working - initial.working) / count << '\n';
    std::cout << "gc_ms " << median([&]() {
        auto started = Clock::now();
        check(space, yk_gc_collect(space));
        return ns(started) / 1000000;
    }) << '\n';
}

// 每种执行方式在独立进程中采样，预先触页宿主保存句柄的数组，避免把测量器本身计入任务驻留
void batch(YkSpace* space, int depth, bool waiting, bool cancel) {
    constexpr uint32_t count = 2000;
    std::vector<YkTask*> tasks(count);
    std::vector<YkAsyncToken*> tokens(count);
    auto* warm = start(space, "yielding", YieldArgs{depth, 1});
    check(space, yk_task_step(space, warm));
    verifyAndRelease(space, warm, 1 + depth);
    check(space, yk_gc_collect(space));
    auto base = stats(space);
    auto heap = gcStats(space);
    memory();
    auto initial = memory();
    auto begin = Clock::now();
    for (uint32_t i = 0; i < count; ++i) {
        if (waiting) {
            check(space, yk_async_create(space, nullptr, nullptr, &tokens[i]));
            tasks[i] = start(space, "waiting", WaitArgs{yk_async_id(tokens[i]), depth});
        } else {
            tasks[i] = start(space, "yielding", YieldArgs{depth, 1});
        }
    }
    const double creation = ns(begin) / count;
    auto held = memory();
    auto current = stats(space);
    require(current.active == count && current.tickets == (waiting ? count : 0u), "pending task count");
    require(current.frames_allocated - base.frames_allocated == count * (1ull + depth), "pending frame count");
    std::cout << "start_ns " << creation << '\n';
    reportPending(space, base, initial, held, count);
    int64_t result = 1;
    if (waiting && !cancel) {
        double posted = 0;
        std::thread worker([&]() {
            auto started = Clock::now();
            for (auto* token : tokens)
                require(yk_async_post(token, &result, nullptr) == YK_OK, "worker post");
            posted = ns(started);
        });
        worker.join();
        std::cout << "post_ns " << posted / count << '\n';
    }
    begin = Clock::now();
    if (cancel)
        for (auto* task : tasks)
            check(space, yk_task_cancel(space, task));
    uint32_t pumped = 0;
    check(space, yk_space_pump(space, count, &pumped));
    std::cout << (cancel ? "cancel_ns " : "resume_ns ") << ns(begin) / count << '\n';
    require(pumped == count && stats(space).active == 0 && stats(space).tickets == 0, "unfinished tasks");
    for (uint32_t i = 0; i < count; ++i) {
        if (waiting)
            yk_async_release(tokens[i]);
        if (!cancel)
            verifyAndRelease(space, tasks[i], depth + 1);
        else {
            YkTaskState state{};
            check(space, yk_task_state(space, tasks[i], &state));
            require(state == YK_TASK_CANCELLED, "missing cancellation");
            check(space, yk_task_release(space, tasks[i]));
        }
    }
    if (waiting) {
        const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
        int32_t cleanups = 0;
        check(space, yk_space_call(space, "coro_tasks", "cleanups", &sig, nullptr, &cleanups));
        require(cleanups == static_cast<int32_t>(count), "missing defer cleanup");
    }
    check(space, yk_gc_collect(space));
    require(gcStats(space).live_objects == heap.live_objects, "managed objects retained after release");
}

// 可控时钟使深链与扇出都先完整停在一次定时等待上，避免计入外部等待时间
struct TreeRun {
    YkSpace* space;
    uint64_t now = 0;
    int32_t released = 0;

    explicit TreeRun(YkSpace* sp) : space(sp) {
        check(space, yk_space_set_clock(space, [](void* data) { return *static_cast<uint64_t*>(data); }, &now));
    }

    TreeRun(const TreeRun&) = delete;
    TreeRun& operator=(const TreeRun&) = delete;

    ~TreeRun() {
        check(space, yk_space_set_clock(space, nullptr, nullptr));
    }

    YkTask* park(bool deep, int32_t count) {
        YkTask* root = nullptr;
        const char* param = "Int";
        const YkHostFuncSig sig{0u, 1u, &param, "Int"};
        check(space, yk_space_start_task(space, "task_tree", deep ? "chain" : "fanout", &sig, &count, sizeof(count), &root));
        uint32_t steps = 0;
        check(space, yk_space_pump(space, UINT32_MAX, &steps));
        uint32_t timeout;
        check(space, yk_space_next_timeout(space, &timeout));
        auto held = stats(space);
        require(steps == static_cast<uint32_t>(count) && held.active == steps + 1 && held.tickets == 0 && timeout == 10, "incomplete task tree");
        return root;
    }

    double drain(YkTask* root, int32_t count, bool cancel) {
        auto begin = Clock::now();
        if (cancel)
            check(space, yk_task_cancel(space, root));
        else
            now += 10;
        uint32_t steps = 0;
        check(space, yk_space_pump(space, UINT32_MAX, &steps));
        double elapsed = ns(begin);
        auto current = stats(space);
        uint32_t timeout;
        check(space, yk_space_next_timeout(space, &timeout));
        require(steps == static_cast<uint32_t>(count + 1) && !current.active && !current.tickets && timeout == UINT32_MAX, "task tree not drained");
        if (cancel) {
            YkTaskState state;
            check(space, yk_task_state(space, root, &state));
            require(state == YK_TASK_CANCELLED, "task tree not cancelled");
            check(space, yk_task_release(space, root));
        } else {
            verifyAndRelease(space, root, count);
        }
        const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
        int32_t actual = 0;
        check(space, yk_space_call(space, "task_tree", "cleanups", &sig, nullptr, &actual));
        released += count + 1;
        require(actual == released, "incorrect task tree cleanup count");
        return elapsed;
    }
};

void checkHeap(YkSpace* space, const YkGcStats& base) {
    check(space, yk_gc_collect(space));
    const auto current = gcStats(space);
    require(current.live_objects == base.live_objects && current.live_bytes == base.live_bytes, "task tree retained after collection");
}

void treeBatch(YkSpace* space, int32_t count, bool deep, bool cancel) {
    TreeRun run(space);
    run.drain(run.park(deep, 8), 8, false);
    check(space, yk_gc_collect(space));
    auto heap = gcStats(space);
    auto base = stats(space);
    memory();
    auto initial = memory();
    auto begin = Clock::now();
    auto* root = run.park(deep, count);
    std::cout << "start_ns " << ns(begin) / count << '\n';
    reportPending(space, base, initial, memory(), count);
    std::cout << "live_B " << double(gcStats(space).live_bytes - heap.live_bytes) / count << '\n';
    std::cout << (cancel ? "cancel_ns " : "resume_ns ") << run.drain(root, count, cancel) / count << '\n';
    checkHeap(space, heap);
}

// 在同一个空间中交替跑两种树形与退出方式。每轮核对资源和清理，分批核对完整回收后的存活量
void repeatTrees(YkSpace* space, int32_t rounds) {
    constexpr int32_t count = 256;
    TreeRun run(space);
    auto cycle = [&](int i) { run.drain(run.park((i & 2) != 0, count), count, (i & 1) != 0); };
    for (int i = 0; i < 64; ++i)
        cycle(i);
    check(space, yk_gc_collect(space));
    auto base = gcStats(space);
    auto initial = memory();
    auto peak = initial;
    auto begin = Clock::now();
    for (int i = 1; i <= rounds; ++i) {
        cycle(i);
        if (i % 64 == 0) {
            checkHeap(space, base);
            auto sample = memory();
            peak.commit = std::max(peak.commit, sample.commit);
            peak.working = std::max(peak.working, sample.working);
        }
    }
    std::cout << "elapsed_ms " << ns(begin) / 1000000 << '\n';
    std::cout << "gc_count " << gcStats(space).gc_count - base.gc_count << '\n';
    std::cout << "children " << rounds * count << '\n';
    std::cout << "peak_private_delta_B " << peak.commit - initial.commit << '\n';
    std::cout << "peak_working_delta_B " << peak.working - initial.working << '\n';
    std::cout << "final_private_delta_B " << memory().commit - initial.commit << '\n';
    std::cout << "heap_delta_B " << int64_t(gcStats(space).heap_blocks_bytes) - int64_t(base.heap_blocks_bytes) << '\n';
}
} // namespace

int main(int argc, char** argv) {
    require(argc == 5, "usage: coroutine_bench <std> <module> <scenario> <depth or task count>");
    yk_vm_install();
    auto* space = yk_space_create();
    require(space && !yk_space_get_gc_stress(space), "expected GC stress to be disabled");
    check(space, yk_space_register_std_natives(space));
    std::string_view mode = argv[3];
    const bool tree = mode == "chain" || mode == "chain-cancel" || mode == "fanout" || mode == "fanout-cancel";
    if (!tree && mode != "sync" && mode != "repeat")
        check(space, bind_test_steps(space));
    for (int i : {1, 2})
        check(space, yk_space_load_module_file(space, argv[i], nullptr, 0));
    std::string_view depth = argv[4];
    int n = 0;
    auto [end, error] = std::from_chars(depth.data(), depth.data() + depth.size(), n);
    require(error == std::errc{} && end == depth.data() + depth.size(), "invalid count");
    if (mode == "repeat")
        require(n >= 64 && n <= 1000000 && n % 64 == 0, "expected full groups of 64 rounds");
    else
        require(tree ? n > 0 && n <= 100000 : n == 0 || n == 50, "invalid depth or count");
    if (mode == "repeat")
        repeatTrees(space, n);
    else if (tree)
        treeBatch(space, n, mode.starts_with("chain"), mode.ends_with("-cancel"));
    else if (mode == "sync")
        ordinary(space);
    else if (mode == "quick")
        quick(space);
    else if (mode == "yield")
        yields(space, n);
    else if (mode == "batch" || mode == "wait" || mode == "cancel")
        batch(space, n, mode != "batch", mode == "cancel");
    else
        require(false, "unknown scenario");
    if (mode == "sync" || mode == "quick") {
        require(stats(space).frames_allocated == 0, "allocated a continuation on synchronous execution");
        if (mode == "sync")
            require(!space->scheduler, "allocated scheduler on ordinary calls");
        std::cout << "frames " << stats(space).frames_allocated << '\n';
    }
    require(yk_space_destroy(space) == YK_OK, "space teardown");
}
