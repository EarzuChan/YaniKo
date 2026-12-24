// 平台后端自身的契约：寄存器、浮点环境、对齐、栈界、保护页与资源归还，不涉及空间与协程
#include "coro/context.h"
#include "test_framework.hpp"

#include <cfenv>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

extern "C" uint64_t yk_probe_registers(uint64_t seed, void (*call)(void*), void* arg);

namespace {

constexpr size_t kStackBytes = 128u * 1024u;

// 一条裸上下文与它的恢复方
struct Fiber {
    YkStackRegion stack{};
    YkContext self{};
    YkContext resumer{};
    std::function<void(Fiber&)> body;
    bool done = false;

    explicit Fiber(std::function<void(Fiber&)> fn, size_t bytes = kStackBytes) : body(std::move(fn)) {
        YK_ASSERT_TRUE(ykrt_stack_reserve(&stack, bytes) != 0);
        ykrt_context_prepare(&self, &stack, &Fiber::entry, this);
    }
    ~Fiber() {
        ykrt_context_discard(&self);
        ykrt_stack_release(&stack);
    }
    Fiber(const Fiber&) = delete;
    Fiber& operator=(const Fiber&) = delete;

    void resume() {
        ykrt_context_switch(&resumer, &self, 0);
    }
    void yield() {
        ykrt_context_switch(&self, &resumer, 0);
    }

private:
    static void entry(void* arg) {
        Fiber& fiber = *static_cast<Fiber*>(arg);
        fiber.body(fiber);
        fiber.done = true;
        ykrt_context_switch(&fiber.self, &fiber.resumer, 1);
        std::abort();
    }
};

struct ProbeStep {
    Fiber* fiber;
    bool fromInside;
};

void switchOnce(void* arg) {
    const ProbeStep& step = *static_cast<ProbeStep*>(arg);
    if (step.fromInside) {
        step.fiber->yield();
    } else {
        step.fiber->resume();
    }
}

size_t mappingCount() {
    std::ifstream maps("/proc/self/maps");
    size_t lines = 0u;
    for (std::string line; std::getline(maps, line);) {
        ++lines;
    }
    return lines;
}

// 在子进程中执行会终止进程的行为，返回等待状态
int waitStatusOf(const std::function<void()>& body) {
    std::fflush(nullptr);
    const pid_t pid = fork();
    YK_ASSERT_TRUE(pid >= 0);
    if (pid == 0) {
        body();
        _exit(0);
    }
    int status = 0;
    YK_ASSERT_EQ(waitpid(pid, &status, 0), pid);
    return status;
}

uintptr_t g_guardLow = 0;
uintptr_t g_guardHigh = 0;

void onSegv(int, siginfo_t* info, void*) {
    const auto addr = reinterpret_cast<uintptr_t>(info->si_addr);
    _exit(addr >= g_guardLow && addr < g_guardHigh ? 77 : 78);
}

[[gnu::noinline]] int exhaustStack(int depth, int limit) {
    volatile char pad[512];
    pad[0] = static_cast<char>(depth);
    const int below = (depth < limit) ? exhaustStack(depth + 1, limit) : 0;
    return below + pad[0];
}

[[gnu::noinline]] uint64_t nested(Fiber& fiber, int depth, uint64_t seed) {
    volatile uint64_t locals[8];
    for (int i = 0; i < 8; ++i) {
        locals[i] = seed * 31u + static_cast<uint64_t>(depth * 8 + i);
    }
    const uintptr_t address = reinterpret_cast<uintptr_t>(&locals[0]);
    uint64_t below = 0u;
    if (depth > 0) {
        below = nested(fiber, depth - 1, seed + 1u);
    }
    fiber.yield();
    YK_ASSERT_EQ(reinterpret_cast<uintptr_t>(&locals[0]), address);
    uint64_t sum = below;
    for (int i = 0; i < 8; ++i) {
        YK_ASSERT_EQ(locals[i], seed * 31u + static_cast<uint64_t>(depth * 8 + i));
        sum += locals[i];
    }
    return sum;
}

} // namespace

YK_TEST(context_switch_preserves_non_volatile_registers) {
    constexpr int kRounds = 2000;
    uint64_t insideMismatch = 0u;
    Fiber fiber([&](Fiber& self) {
        for (int i = 0; i < kRounds; ++i) {
            ProbeStep step{&self, true};
            insideMismatch |= yk_probe_registers(0x1111000000000000u + static_cast<uint64_t>(i) * 64u, switchOnce, &step);
        }
    });
    uint64_t outsideMismatch = 0u;
    for (int i = 0; i < kRounds; ++i) {
        ProbeStep step{&fiber, false};
        outsideMismatch |= yk_probe_registers(0x2222000000000000u + static_cast<uint64_t>(i) * 64u, switchOnce, &step);
    }
    fiber.resume();
    YK_ASSERT_TRUE(fiber.done);
    YK_ASSERT_EQ(insideMismatch, 0u);
    YK_ASSERT_EQ(outsideMismatch, 0u);
}

YK_TEST(context_keeps_its_own_floating_point_control_state) {
    volatile double one = 1.0;
    volatile double three = 3.0;
    const double nearest = one / three;
    double inside[3] = {};
    int insideModes[3] = {};
    std::fesetround(FE_DOWNWARD);
    Fiber fiber([&](Fiber& self) {
        // 继承创建者的舍入模式，随后各自独立
        insideModes[0] = std::fegetround();
        inside[0] = one / three;
        std::fesetround(FE_UPWARD);
        self.yield();
        insideModes[1] = std::fegetround();
        inside[1] = one / three;
        self.yield();
        insideModes[2] = std::fegetround();
        inside[2] = one / three;
    });
    std::fesetround(FE_TONEAREST);
    const int outsideMode = std::fegetround();
    for (int i = 0; i < 3; ++i) {
        fiber.resume();
        YK_ASSERT_EQ(std::fegetround(), outsideMode);
        YK_ASSERT_TRUE(one / three == nearest);
    }
    YK_ASSERT_TRUE(fiber.done);
    YK_ASSERT_EQ(insideModes[0], static_cast<int>(FE_DOWNWARD));
    YK_ASSERT_EQ(insideModes[1], static_cast<int>(FE_UPWARD));
    YK_ASSERT_EQ(insideModes[2], static_cast<int>(FE_UPWARD));
    YK_ASSERT_TRUE(inside[0] <= nearest && inside[1] > inside[0] && inside[2] == inside[1]);
}

YK_TEST(context_entry_stack_is_aligned_and_inside_its_region) {
    uintptr_t address = 0u;
    const YkStackRegion* seen = nullptr;
    char text[64] = {};
    Fiber fiber([&](Fiber&) {
        alignas(16) volatile uint8_t slot[16] = {};
        address = reinterpret_cast<uintptr_t>(&slot[0]);
        seen = ykrt_stack_current();
        // 变参与浮点格式化依赖调用约定要求的栈对齐
        std::snprintf(text, sizeof(text), "%.3f/%d/%s", 2.5, 7, "ok");
    });
    YK_ASSERT_TRUE(ykrt_stack_current() == nullptr);
    fiber.resume();
    YK_ASSERT_TRUE(ykrt_stack_current() == nullptr);
    YK_ASSERT_TRUE(seen == &fiber.stack);
    YK_ASSERT_EQ(address % 16u, 0u);
#if !defined(__SANITIZE_ADDRESS__) && !__has_feature(address_sanitizer)
    // 消毒器可能把局部变量放进伪栈，地址判断只在普通构建中有意义
    YK_ASSERT_TRUE(address >= fiber.stack.low && address < fiber.stack.high);
#endif
    YK_ASSERT_EQ(std::string(text), "2.500/7/ok");
}

YK_TEST(context_nested_c_calls_resume_with_intact_frames) {
    uint64_t results[2] = {};
    Fiber a([&](Fiber& self) { results[0] = nested(self, 40, 3u); });
    Fiber b([&](Fiber& self) { results[1] = nested(self, 25, 900u); });
    int switches = 0;
    while (!a.done || !b.done) {
        if (!a.done) {
            a.resume();
            ++switches;
        }
        if (!b.done) {
            b.resume();
            ++switches;
        }
    }
    YK_ASSERT_EQ(switches, 42 + 27);
    uint64_t expected[2] = {};
    const int depths[2] = {40, 25};
    const uint64_t seeds[2] = {3u, 900u};
    for (int c = 0; c < 2; ++c) {
        for (int d = depths[c]; d >= 0; --d) {
            for (int i = 0; i < 8; ++i) {
                expected[c] += (seeds[c] + static_cast<uint64_t>(depths[c] - d)) * 31u + static_cast<uint64_t>(d * 8 + i);
            }
        }
        YK_ASSERT_EQ(results[c], expected[c]);
    }
}

YK_TEST(context_stack_overflow_hits_the_guard_page) {
    const int status = waitStatusOf([] {
        Fiber fiber([](Fiber&) { std::printf("%d", exhaustStack(0, 1 << 20)); });
        g_guardLow = reinterpret_cast<uintptr_t>(fiber.stack.reserve_base);
        g_guardHigh = fiber.stack.low;
        static char handlerStack[64 * 1024];
        stack_t alt{};
        alt.ss_sp = handlerStack;
        alt.ss_size = sizeof(handlerStack);
        sigaltstack(&alt, nullptr);
        struct sigaction action{};
        action.sa_sigaction = onSegv;
        action.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigaction(SIGSEGV, &action, nullptr);
        sigaction(SIGBUS, &action, nullptr);
        fiber.resume();
    });
    YK_ASSERT_TRUE(WIFEXITED(status));
    YK_ASSERT_EQ(WEXITSTATUS(status), 77);
}

YK_TEST(context_entry_returning_traps_instead_of_running_on) {
    const int status = waitStatusOf([] {
        std::signal(SIGTRAP, SIG_DFL);
        YkStackRegion stack{};
        if (ykrt_stack_reserve(&stack, kStackBytes) == 0) {
            _exit(1);
        }
        YkContext self{};
        YkContext resumer{};
        ykrt_context_prepare(&self, &stack, [](void*) {}, nullptr);
        ykrt_context_switch(&resumer, &self, 0);
    });
    YK_ASSERT_TRUE(WIFSIGNALED(status));
    YK_ASSERT_EQ(WTERMSIG(status), SIGTRAP);
}

YK_TEST(context_stack_reservation_failure_leaves_nothing_behind) {
    // 首轮只作预热，读取映射表与消毒器分配器自身也会新增映射
    size_t counts[3] = {};
    for (size_t& count : counts) {
        YkStackRegion stack{};
        for (int i = 0; i < 100; ++i) {
            YK_ASSERT_EQ(ykrt_stack_reserve(&stack, 0u), 0);
            YK_ASSERT_EQ(ykrt_stack_reserve(&stack, SIZE_MAX), 0);
            YK_ASSERT_EQ(ykrt_stack_reserve(&stack, size_t{1} << 60u), 0);
            YK_ASSERT_TRUE(stack.reserve_base == nullptr);
        }
        count = mappingCount();
    }
    YK_ASSERT_EQ(counts[2], counts[1]);
}

YK_TEST(context_stacks_are_page_rounded_and_fully_returned) {
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    // 前段轮次作预热，之后映射数不再随轮次增长；若每轮有遗漏，后段会多出数百项
    constexpr int kRounds = 60;
    size_t settled = 0u;
    for (int round = 0; round < kRounds; ++round) {
        if (round == kRounds / 2) {
            settled = mappingCount();
        }
        YkStackRegion stacks[16];
        for (auto& s : stacks) {
            YK_ASSERT_TRUE(ykrt_stack_reserve(&s, 100001u) != 0);
            YK_ASSERT_EQ(s.low % page, 0u);
            YK_ASSERT_EQ(s.high - s.low, (100001u + page - 1u) / page * page);
            YK_ASSERT_EQ(s.low - reinterpret_cast<uintptr_t>(s.reserve_base), page);
        }
        for (auto& s : stacks) {
            ykrt_stack_release(&s);
        }
    }
    YK_ASSERT_TRUE(mappingCount() <= settled + 1u);
}
