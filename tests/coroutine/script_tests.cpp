// 真实编译器、VM、AOT、GC 与混跑上的协程行为；每个用例在全部执行模式组合上各跑一遍
#include "script_host.hpp"

#include "core/space_internal.h"

using namespace yk::test;

namespace {

struct StringIntArgs {
    YkString* name;
    int32_t value;
};

struct IntIntArgs {
    int32_t first;
    int32_t second;
};

struct StringIntIntArgs {
    YkString* name;
    int32_t first;
    int32_t second;
};

YkString* str(ScriptHost& host, const char* text) {
    return yk_string_from_cstr(host.space(), text);
}

template <typename Fn> void forEachLayout(Fn&& fn) {
    for (const Layout& layout : kLayouts) {
        try {
            ScriptHost host(layout);
            fn(host);
            YK_ASSERT_EQ(host.shutdown(), YK_OK);
        } catch (const std::exception& e) {
            throw TestFailure(std::string("[") + layout.name + "] " + e.what());
        }
    }
}

// 取入口闭包、启动、驱动到任务结束，返回终态
YkCoroState runToEnd(ScriptHost& host, YkClosure* entry) {
    YkTask* task = host.spawn(entry);
    host.runReady();
    const YkCoroState state = ykrt_task_state(task);
    ykrt_task_release(task);
    return state;
}

// 启动后恢复 steps 次停在挂起点，随后请求取消并驱动到结束
YkCoroState cancelAfter(ScriptHost& host, YkClosure* entry, int steps) {
    YkTask* task = host.spawn(entry);
    for (int i = 0; i < steps; ++i) {
        YK_ASSERT_EQ(ykrt_sched_pump(host.scheduler(), nullptr), YK_OK);
    }
    YK_ASSERT_EQ(ykrt_task_state(task), YKRT_CORO_SUSPENDED);
    YK_ASSERT_EQ(ykrt_task_cancel(task), YK_OK);
    YK_ASSERT_EQ(ykrt_task_cancel(task), YK_OK);
    host.runReady();
    const YkCoroState state = ykrt_task_state(task);
    YK_ASSERT_EQ(ykrt_task_cancel(task), YK_OK);
    ykrt_task_release(task);
    return state;
}

} // namespace

YK_TEST(script_deep_calls_keep_frames_across_suspension) {
    forEachLayout([](ScriptHost& host) {
        YkTask* a = host.spawn(host.makeEntry("coro_flow", "deepCalls", {"String", "Int", "Int"}, StringIntIntArgs{str(host, "a"), 12, 100}));
        YkTask* b = host.spawn(host.makeEntry("coro_flow", "deepCalls", {"String", "Int", "Int"}, StringIntIntArgs{str(host, "b"), 5, 1000}));
        while (ykrt_sched_unfinished_count(host.scheduler()) > 0u) {
            YK_ASSERT_EQ(ykrt_sched_pump(host.scheduler(), nullptr), YK_OK);
            YK_ASSERT_EQ(yk_gc_collect(host.space()), YK_OK);
        }
        // b 的让出次数更少，先结束
        YK_ASSERT_EQ(host.takeLog(), "b=6015|a=1378");
        YK_ASSERT_EQ(ykrt_task_state(a), YKRT_CORO_FINISHED);
        YK_ASSERT_EQ(ykrt_task_state(b), YKRT_CORO_FINISHED);
        ykrt_task_release(a);
        ykrt_task_release(b);
    });
}

YK_TEST(script_suspends_through_mixed_engine_chain) {
    forEachLayout([](ScriptHost& host) {
        YkTask* a = host.spawn(host.makeEntry("coro_flow", "mixedChain", {"String", "Int"}, StringIntArgs{str(host, "a"), 4}));
        YkTask* b = host.spawn(host.makeEntry("coro_flow", "mixedChain", {"String", "Int"}, StringIntArgs{str(host, "b"), 9}));
        while (ykrt_sched_unfinished_count(host.scheduler()) > 0u) {
            YK_ASSERT_EQ(ykrt_sched_pump(host.scheduler(), nullptr), YK_OK);
            YK_ASSERT_EQ(yk_gc_collect(host.space()), YK_OK);
        }
        YK_ASSERT_EQ(host.takeLog(), "a=118|b=128");
        ykrt_task_release(a);
        ykrt_task_release(b);
        YK_ASSERT_EQ(runToEnd(host, host.makeEntry("coro_flow", "virtualStep", {"String"}, str(host, "v"))), YKRT_CORO_FINISHED);
        YK_ASSERT_EQ(host.takeLog(), "v=42");
    });
}

YK_TEST(script_objects_held_only_by_suspended_frames_survive_collection) {
    forEachLayout([](ScriptHost& host) {
        const int before = ScriptHost::liveResources();
        YkCompletion* gate = ykrt_completion_create(ykrt_sched_mailbox(host.scheduler()));
        ykrt_completion_retain(gate);
        YkTask* task = host.spawn(host.makeEntry("coro_flow", "frameOnlyObject", {"Int", "Int"}, IntIntArgs{7, host.addToken(gate)}));
        host.runReady();
        YK_ASSERT_EQ(ScriptHost::liveResources(), before + 3);
        // 其他执行分配并触发多轮收集，挂起帧是这些对象唯一的引用来源
        for (int i = 0; i < 3; ++i) {
            YK_ASSERT_EQ(runToEnd(host, host.makeEntry("coro_flow", "deepCalls", {"String", "Int", "Int"}, StringIntIntArgs{str(host, "noise"), 8, i})), YKRT_CORO_FINISHED);
            YK_ASSERT_EQ(yk_gc_collect(host.space()), YK_OK);
        }
        YK_ASSERT_EQ(ykrt_task_state(task), YKRT_CORO_SUSPENDED);
        YK_ASSERT_EQ(ScriptHost::liveResources(), before + 3);
        host.takeLog();
        YK_ASSERT_EQ(ykrt_completion_post(gate, nullptr, nullptr), 1);
        ykrt_completion_release(gate);
        host.runReady();
        YK_ASSERT_EQ(host.takeLog(), "payload-7:ab");
        YK_ASSERT_EQ(ykrt_task_state(task), YKRT_CORO_FINISHED);
        ykrt_task_release(task);
        YK_ASSERT_EQ(yk_gc_collect(host.space()), YK_OK);
        YK_ASSERT_EQ(ScriptHost::liveResources(), before);
    });
}

YK_TEST(script_cancelled_frames_release_their_objects) {
    forEachLayout([](ScriptHost& host) {
        const int before = ScriptHost::liveResources();
        const int token = host.addToken(ykrt_completion_create(ykrt_sched_mailbox(host.scheduler())));
        YK_ASSERT_EQ(cancelAfter(host, host.makeEntry("coro_flow", "frameOnlyObject", {"Int", "Int"}, IntIntArgs{1, token}), 1), YKRT_CORO_CANCELLED);
        YK_ASSERT_EQ(ScriptHost::liveResources(), before + 3);
        YK_ASSERT_EQ(yk_gc_collect(host.space()), YK_OK);
        YK_ASSERT_EQ(ScriptHost::liveResources(), before);
        YK_ASSERT_EQ(host.takeLog(), "");
    });
}

YK_TEST(script_panic_stays_in_its_own_coroutine) {
    forEachLayout([](ScriptHost& host) {
        YkTask* bad = host.spawn(host.makeEntry("coro_flow", "panicAfterResume", {"String"}, str(host, "bad")));
        YkTask* good = host.spawn(host.makeEntry("coro_flow", "nestedCleanup", {"String"}, str(host, "good")));
        host.runReady();
        YK_ASSERT_EQ(ykrt_task_state(bad), YKRT_CORO_PANICKED);
        YK_ASSERT_EQ(ykrt_task_state(good), YKRT_CORO_FINISHED);
        // panic 不执行清理；另一条协程的清理各执行一次
        YK_ASSERT_EQ(host.takeLog(), "resumed good|inner good|close relay good|outer good|done good");
        ykrt_task_release(bad);
        ykrt_task_release(good);
        YK_ASSERT_TRUE(host.space()->exec.unwind_top == nullptr);
        YK_ASSERT_TRUE(host.space()->exec.top_frame == nullptr);
    });
}

YK_TEST(script_stack_overflow_in_coroutine_is_a_contained_panic) {
    forEachLayout([](ScriptHost& host) {
        yk_space_set_vm_max_frames(host.space(), 2000u);
        YK_ASSERT_EQ(runToEnd(host, host.makeEntry("coro_flow", "overflow")), YKRT_CORO_PANICKED);
        YK_ASSERT_CONTAINS(yk_space_last_error(host.space()), "stack overflow");
        YK_ASSERT_EQ(runToEnd(host, host.makeEntry("coro_flow", "virtualStep", {"String"}, str(host, "after"))), YKRT_CORO_FINISHED);
        YK_ASSERT_EQ(host.takeLog(), "after=42");
    });
}

YK_TEST(script_cancellation_runs_entered_scopes_in_reverse_once) {
    forEachLayout([](ScriptHost& host) {
        YK_ASSERT_EQ(cancelAfter(host, host.makeEntry("coro_flow", "nestedCleanup", {"String"}, str(host, "x")), 1), YKRT_CORO_CANCELLED);
        YK_ASSERT_EQ(host.takeLog(), "inner x|close relay x|outer x");
        // 同一作用域正常退出时顺序一致
        YK_ASSERT_EQ(runToEnd(host, host.makeEntry("coro_flow", "nestedCleanup", {"String"}, str(host, "y"))), YKRT_CORO_FINISHED);
        YK_ASSERT_EQ(host.takeLog(), "resumed y|inner y|close relay y|outer y|done y");
    });
}

YK_TEST(script_cancellation_in_loop_skips_already_left_scopes) {
    forEachLayout([](ScriptHost& host) {
        // 第 0 轮已正常退出，第 1 轮经 continue 离开，取消发生在第 2 轮内
        YK_ASSERT_EQ(cancelAfter(host, host.makeEntry("coro_flow", "loopCleanup", {"String", "Int"}, StringIntArgs{str(host, "l"), 5}), 2), YKRT_CORO_CANCELLED);
        YK_ASSERT_EQ(host.takeLog(), "round 0|skip 1|round 2");
        YK_ASSERT_EQ(runToEnd(host, host.makeEntry("coro_flow", "loopCleanup", {"String", "Int"}, StringIntArgs{str(host, "l"), 3})), YKRT_CORO_FINISHED);
        YK_ASSERT_EQ(host.takeLog(), "round 0|skip 1|round 2|done l");
    });
}

YK_TEST(script_inline_non_local_return_and_cancellation_share_cleanup) {
    forEachLayout([](ScriptHost& host) {
        YK_ASSERT_EQ(runToEnd(host, host.makeEntry("coro_flow", "nonLocalReturn", {"Int"}, int32_t{2})), YKRT_CORO_FINISHED);
        YK_ASSERT_EQ(host.takeLog(), "leave 1|leave 2|leave firstMatch|found 200");
        YK_ASSERT_EQ(cancelAfter(host, host.makeEntry("coro_flow", "nonLocalReturn", {"Int"}, int32_t{3}), 2), YKRT_CORO_CANCELLED);
        YK_ASSERT_EQ(host.takeLog(), "leave 1|leave 2|leave firstMatch");
    });
}

YK_TEST(script_registered_use_closes_resources_on_cancellation) {
    forEachLayout([](ScriptHost& host) {
        YK_ASSERT_EQ(cancelAfter(host, host.makeEntry("coro_flow", "useResources", {"String"}, str(host, "front")), 1), YKRT_CORO_CANCELLED);
        YK_ASSERT_EQ(host.takeLog(), "close ticket 7|close front x1");
        YK_ASSERT_EQ(runToEnd(host, host.makeEntry("coro_flow", "useResources", {"String"}, str(host, "back"))), YKRT_CORO_FINISHED);
        YK_ASSERT_EQ(host.takeLog(), "using back 7|close ticket 7|close back x1");
    });
}

YK_TEST(script_cancellation_cleanup_observes_current_locals) {
    forEachLayout([](ScriptHost& host) {
        YK_ASSERT_EQ(cancelAfter(host, host.makeEntry("coro_flow", "cleanupReadsLatestState"), 2), YKRT_CORO_CANCELLED);
        YK_ASSERT_EQ(host.takeLog(), "stage 2");
    });
}

YK_TEST(script_panic_in_cancellation_cleanup_ends_as_panic) {
    forEachLayout([](ScriptHost& host) {
        YK_ASSERT_EQ(cancelAfter(host, host.makeEntry("coro_flow", "panicInCleanup"), 1), YKRT_CORO_PANICKED);
        // 失败的清理不重试，外层清理按 panic 规则不再执行
        YK_ASSERT_EQ(host.takeLog(), "inner cleanup");
        YK_ASSERT_EQ(host.space()->exec.cleanup_len, 0u);
    });
}

YK_TEST(script_cleanup_must_not_suspend) {
    forEachLayout([](ScriptHost& host) {
        YK_ASSERT_EQ(cancelAfter(host, host.makeEntry("coro_flow", "suspendInCleanup"), 1), YKRT_CORO_PANICKED);
        YK_ASSERT_EQ(host.takeLog(), "cleanup canSuspend=false");
        YK_ASSERT_CONTAINS(yk_space_last_error(host.space()), "cannot suspend while running scope cleanup");
        // 正常退出路径上的同一清理适用同一限制
        YK_ASSERT_EQ(runToEnd(host, host.makeEntry("coro_flow", "suspendInCleanup")), YKRT_CORO_PANICKED);
        YK_ASSERT_EQ(host.takeLog(), "cleanup canSuspend=false");
    });
}

// 语言现有 defer 只在正常退出边上静态展开，取消越过它。此用例记录缺口，编译器接入清理登记后应改为期望 defer 执行
YK_TEST(script_plain_defer_is_not_yet_visible_to_cancellation) {
    forEachLayout([](ScriptHost& host) {
        YK_ASSERT_EQ(cancelAfter(host, host.makeEntry("coro_flow", "plainDefer"), 1), YKRT_CORO_CANCELLED);
        YK_ASSERT_EQ(host.takeLog(), "");
        YK_ASSERT_EQ(runToEnd(host, host.makeEntry("coro_flow", "plainDefer")), YKRT_CORO_FINISHED);
        YK_ASSERT_EQ(host.takeLog(), "body end|plain defer");
    });
}

YK_TEST(script_can_suspend_matches_actual_check) {
    forEachLayout([](ScriptHost& host) {
        uint8_t outside = 1u;
        host.callExport("coro_flow", "probeOutside", {}, nullptr, "Boolean", &outside);
        YK_ASSERT_EQ(static_cast<int>(outside), 0);
        const YkHostFuncSig sig{0u, 0u, nullptr, "Unit"};
        YK_ASSERT_EQ(yk_space_call(host.space(), "coro_flow", "yieldOutside", &sig, nullptr, nullptr), YK_ERR_PANIC);
        YK_ASSERT_CONTAINS(yk_space_last_error(host.space()), "cannot suspend outside a coroutine");

        YK_ASSERT_EQ(runToEnd(host, host.makeEntry("coro_flow", "suspendInConstructor")), YKRT_CORO_PANICKED);
        YK_ASSERT_EQ(host.takeLog(), "before canSuspend=true|ctor canSuspend=false");
        YK_ASSERT_CONTAINS(yk_space_last_error(host.space()), "cannot suspend while constructing an object");

        YK_ASSERT_EQ(runToEnd(host, host.makeEntry("coro_flow", "querySingletonInit")), YKRT_CORO_FINISHED);
        YK_ASSERT_EQ(host.takeLog(), "singleton canSuspend=false|after canSuspend=true");

        YK_ASSERT_EQ(runToEnd(host, host.makeEntry("coro_flow", "queryThroughHost")), YKRT_CORO_FINISHED);
        YK_ASSERT_EQ(host.takeLog(), "host canSuspend=false|after canSuspend=true");
    });
}

YK_TEST(script_finished_coroutines_leave_no_retained_objects) {
    forEachLayout([](ScriptHost& host) {
        runToEnd(host, host.makeEntry("coro_flow", "useResources", {"String"}, str(host, "warm")));
        YK_ASSERT_EQ(yk_gc_collect(host.space()), YK_OK);
        YkGcStats before{};
        yk_gc_stats(host.space(), &before);
        for (int i = 0; i < 200; ++i) {
            runToEnd(host, host.makeEntry("coro_flow", "useResources", {"String"}, str(host, "again")));
            cancelAfter(host, host.makeEntry("coro_flow", "nestedCleanup", {"String"}, str(host, "again")), 1);
        }
        host.takeLog();
        YK_ASSERT_EQ(yk_gc_collect(host.space()), YK_OK);
        YkGcStats after{};
        yk_gc_stats(host.space(), &after);
        YK_ASSERT_EQ(after.live_objects, before.live_objects);
        YK_ASSERT_TRUE(host.space()->parked_execs == nullptr);
    });
}
