// 协程底座的开销与内存对照；输出为单次运行样本，比较时取多次运行的中位数
#include "coro/context.h"
#include "coro/coroutine.h"
#include "script_host.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <malloc.h>
#include <string>
#include <vector>

using namespace yk::test;

namespace {

using Clock = std::chrono::steady_clock;

// 重复若干轮取最小值，压低调度噪声；返回单次操作的纳秒数
template <typename Fn> double nanosPerOp(uint64_t ops, Fn&& fn) {
    double best = 1e300;
    for (int i = 0; i < 7; ++i) {
        const auto start = Clock::now();
        fn();
        best = std::min(best, std::chrono::duration<double, std::nano>(Clock::now() - start).count());
    }
    return best / static_cast<double>(ops);
}

void report(const char* name, double value, const char* unit) {
    std::printf("%-46s %12.1f %s\n", name, value, unit);
}

// 单位 KiB；Rss 为实际驻留，VmSize 为地址空间
long statusField(const char* field) {
    std::ifstream status("/proc/self/status");
    for (std::string line; std::getline(status, line);) {
        if (line.rfind(field, 0) == 0) {
            return std::stol(line.substr(std::string(field).size() + 1u));
        }
    }
    return 0;
}

size_t heapInUse() {
    const struct mallinfo2 info = mallinfo2();
    return info.uordblks + info.hblkhd;
}

[[gnu::noinline]] uint64_t plainCall(uint64_t v) {
    asm volatile("" : "+r"(v));
    return v + 1u;
}

struct RawPair {
    YkContext self{};
    YkContext resumer{};
    uint64_t rounds = 0u;
};

void contextCosts() {
    constexpr uint64_t kOps = 2000000u;
    uint64_t sink = 0u;
    report("plain noinline call",
           nanosPerOp(kOps,
                      [&] {
                          for (uint64_t i = 0u; i < kOps; ++i) {
                              sink = plainCall(sink);
                          }
                      }),
           "ns/call");
    YkStackRegion stack{};
    YK_ASSERT_TRUE(ykrt_stack_reserve(&stack, 64u * 1024u) != 0);
    RawPair pair;
    ykrt_context_prepare(
        &pair.self, &stack,
        [](void* arg) {
            RawPair& p = *static_cast<RawPair*>(arg);
            for (;;) {
                ++p.rounds;
                ykrt_context_switch(&p.self, &p.resumer, 0);
            }
        },
        &pair);
    report("raw context round trip (2 switches)",
           nanosPerOp(kOps,
                      [&] {
                          for (uint64_t i = 0u; i < kOps; ++i) {
                              ykrt_context_switch(&pair.resumer, &pair.self, 0);
                          }
                      }),
           "ns/trip");
    ykrt_context_discard(&pair.self);
    ykrt_stack_release(&stack);
}

void yieldForever(YkSpace* space, void*, void*) {
    for (;;) {
        ykrt_coro_suspend(space);
    }
}

void returnAtOnce(YkSpace*, void*, void*) {}

void coroutineCosts(ScriptHost& host) {
    YkSpace* space = host.space();
    constexpr uint64_t kTrips = 500000u;
    YkCoroutine* co = nullptr;
    YK_ASSERT_EQ(ykrt_coro_create(space, yieldForever, nullptr, nullptr, &co), YK_OK);
    report("coroutine resume + suspend, C entry",
           nanosPerOp(kTrips,
                      [&] {
                          for (uint64_t i = 0u; i < kTrips; ++i) {
                              ykrt_coro_resume(co);
                          }
                      }),
           "ns/trip");
    ykrt_coro_request_cancel(co);
    ykrt_coro_resume(co);
    ykrt_coro_destroy(co);

    constexpr uint64_t kCreates = 4000u;
    report("create + destroy, never started",
           nanosPerOp(kCreates,
                      [&] {
                          for (uint64_t i = 0u; i < kCreates; ++i) {
                              YkCoroutine* c = nullptr;
                              ykrt_coro_create(space, returnAtOnce, nullptr, nullptr, &c);
                              ykrt_coro_destroy(c);
                          }
                      }),
           "ns");
    report("create + run to end + destroy",
           nanosPerOp(kCreates,
                      [&] {
                          for (uint64_t i = 0u; i < kCreates; ++i) {
                              YkCoroutine* c = nullptr;
                              ykrt_coro_create(space, returnAtOnce, nullptr, nullptr, &c);
                              ykrt_coro_resume(c);
                              ykrt_coro_destroy(c);
                          }
                      }),
           "ns");
}

int32_t callInt(ScriptHost& host, const char* func, int32_t arg) {
    int32_t out = 0;
    host.callExport("coro_bench", func, {"Int"}, &arg, "Int", &out);
    return out;
}

struct YieldArgs {
    int32_t depth;
    int32_t rounds;
};

void scriptCosts(ScriptHost& host, const std::string& engine) {
    constexpr int32_t kRounds = 200000;
    const struct {
        const char* func;
        const char* label;
    } cases[] = {{"syncCalls", " synchronous call loop"}, {"syncAllocations", " synchronous allocation loop"}, {"staticDefer", " static defer per scope"}, {"registeredCleanup", " registered cleanup per scope"}};
    for (const auto& c : cases) {
        report((engine + c.label).c_str(), nanosPerOp(kRounds, [&] { callInt(host, c.func, kRounds); }), "ns/iter");
    }
    for (const int32_t depth : {0, 50}) {
        report((engine + " scheduler yield at call depth " + std::to_string(depth)).c_str(),
               nanosPerOp(kRounds,
                          [&] {
                              ykrt_task_release(host.spawn(host.makeEntry("coro_bench", "yielding", {"Int", "Int"}, YieldArgs{depth, kRounds})));
                              host.runReady();
                          }),
               "ns/yield");
    }
}

void suspendedMemory(ScriptHost& host, const std::string& engine) {
    constexpr int kTasks = 2000;
    for (const int32_t depth : {0, 50}) {
        // 先归还空闲堆页，否则此前释放的内存会被复用而掩盖增长
        malloc_trim(0u);
        const long rss = statusField("VmRSS:");
        const size_t heap = heapInUse();
        const long virt = statusField("VmSize:");
        std::vector<YkTask*> tasks;
        for (int i = 0; i < kTasks; ++i) {
            tasks.push_back(host.spawn(host.makeEntry("coro_bench", "yielding", {"Int", "Int"}, YieldArgs{depth, 1000000})));
        }
        YK_ASSERT_EQ(ykrt_sched_pump(host.scheduler(), nullptr), YK_OK);
        const std::string label = engine + " suspended at depth " + std::to_string(depth);
        report((label + ", resident").c_str(), static_cast<double>(statusField("VmRSS:") - rss) / kTasks, "KiB/task");
        report((label + ", heap part").c_str(), static_cast<double>(heapInUse() - heap) / 1024.0 / kTasks, "KiB/task");
        report((label + ", address space").c_str(), static_cast<double>(statusField("VmSize:") - virt) / kTasks, "KiB/task");
        const auto start = Clock::now();
        YK_ASSERT_EQ(yk_gc_collect(host.space()), YK_OK);
        report((label + ", full collection").c_str(), std::chrono::duration<double, std::micro>(Clock::now() - start).count(), "us/2000 tasks");
        for (YkTask* task : tasks) {
            ykrt_task_cancel(task);
        }
        host.runReady();
        for (YkTask* task : tasks) {
            ykrt_task_release(task);
        }
    }
}

} // namespace

int main() {
    contextCosts();
    for (const Layout& layout : {kVmLayout, kAotLayout}) {
        ScriptHost host(layout);
        host.load("coro_bench", layout.flow);
        if (layout.flow == Engine::Vm) {
            coroutineCosts(host);
        }
        const std::string engine = layout.name;
        scriptCosts(host, engine);
        suspendedMemory(host, engine);
    }
    return 0;
}
