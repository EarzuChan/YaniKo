// 挂起协程与真实热替换事务：依赖判据只看停放的执行与待执行清理，不扫描堆
#include "script_host.hpp"

#include "core/space_internal.h"

using namespace yk::test;

namespace {

struct StringIntArgs {
    YkString* name;
    int32_t value;
};

struct Edit {
    const char* module;
    const char* from;
    const char* to;
};

// 自带内联与清理工厂的一对小模块；夹具中的 coro_flow 含多个同形 Lambda，内联体变化会先被静态判定拒绝
FixtureModule scopeModule(const char* inlineTag, const char* cleanupTag) {
    FixtureModule unit;
    unit.name = "coro_scope";
    unit.deps = {fixtureModule("std"), fixtureModule("coro_prims")};
    unit.files.push_back({"scope.yk", std::string("namespace coro_scope\nimport coro_prims.*\n"
                                                  "public inline fun <R> scoped(block: () -> R): R {\n    defer { trace(\"") +
                                          inlineTag + "\") }\n    return block()\n}\npublic fun closeAction(): () -> Unit = { trace(\"" + cleanupTag + "\") }\n"});
    return unit;
}

FixtureModule consumerModule(const FixtureModule& scope) {
    FixtureModule unit;
    unit.name = "coro_consumer";
    unit.deps = {fixtureModule("std"), fixtureModule("coro_prims"), scope};
    unit.files.push_back({"consumer.yk", "namespace coro_consumer\nimport coro_prims.*\nimport coro_scope.*\n"
                                         "public fun inlined(): () -> Unit = {\n    scoped {\n        yieldNow()\n        trace(\"body\")\n    }\n}\n"
                                         "public fun borrowed(): () -> Unit = {\n    guarded(closeAction()) {\n        yieldNow()\n        trace(\"borrowed body\")\n    }\n}\n"});
    return unit;
}

using Patches = std::vector<std::vector<uint8_t>>;

std::vector<uint8_t> bytecode(const FixtureModule& unit) {
    return compileFixture(unit, YK_COMPILE_BYTECODE).bytes;
}

// 以当前夹具源码为基准改写若干模块并编译为一批补丁
Patches compilePatches(const std::vector<Edit>& edits) {
    Patches out;
    for (const Edit& edit : edits) {
        FixtureModule unit = fixtureModule(edit.module);
        std::string& source = unit.files.front().source;
        const size_t at = source.find(edit.from);
        YK_ASSERT_TRUE(at != std::string::npos);
        source.replace(at, std::string(edit.from).size(), edit.to);
        out.push_back(bytecode(unit));
    }
    return out;
}

YkStatus replace(ScriptHost& host, const Patches& bytes) {
    std::vector<YkBytecodePatch> patches;
    for (const auto& b : bytes) {
        patches.push_back({b.data(), b.size()});
    }
    return yk_space_hot_replace_modules(host.space(), patches.data(), patches.size());
}

YkStatus replace(ScriptHost& host, const std::vector<Edit>& edits) {
    return replace(host, compilePatches(edits));
}

std::string lastError(ScriptHost& host) {
    const char* text = yk_space_last_error(host.space());
    return text != nullptr ? text : "";
}

template <typename Batch> void requireReplaced(ScriptHost& host, const Batch& batch) {
    if (replace(host, batch) != YK_OK) {
        throw TestFailure("hot replace failed: " + lastError(host));
    }
}

const Edit kFlowEdit{"coro_flow", "\" got \"", "\" received \""};
const Edit kRelayEdit{"coro_relay", "\"relay-\"", "\"relay:\""};

struct Waiting {
    YkTask* task;
    YkCompletion* completion;
};

Waiting startWaiting(ScriptHost& host, const char* name) {
    YkCompletion* c = ykrt_completion_create(ykrt_sched_mailbox(host.scheduler()));
    ykrt_completion_retain(c);
    const int token = host.addToken(c);
    YkTask* task = host.spawn(host.makeEntry("coro_flow", "awaitValue", {"String", "Int"}, StringIntArgs{yk_string_from_cstr(host.space(), name), token}));
    host.runReady();
    YK_ASSERT_EQ(ykrt_task_state(task), YKRT_CORO_SUSPENDED);
    return {task, c};
}

void finish(Waiting& w) {
    ykrt_completion_release(w.completion);
    ykrt_task_release(w.task);
}

} // namespace

YK_TEST(hot_replace_rejects_module_of_waiting_frame_until_it_finishes) {
    ScriptHost host(kVmLayout);
    Waiting w = startWaiting(host, "w");
    YK_ASSERT_EQ(replace(host, std::vector<Edit>{kFlowEdit}), YK_ERR_DENIED);
    YK_ASSERT_CONTAINS(lastError(host), "a suspended coroutine is still executing");
    YK_ASSERT_CONTAINS(lastError(host), "coro_flow");
    // 拒绝不改变任何状态：等待照常完成，仍执行旧函数体
    static int32_t value = 3;
    YK_ASSERT_EQ(ykrt_completion_post(w.completion, &value, nullptr), 1);
    // 已就绪但尚未恢复时同样占用旧版本
    YK_ASSERT_EQ(replace(host, std::vector<Edit>{kFlowEdit}), YK_ERR_DENIED);
    host.runReady();
    YK_ASSERT_EQ(host.takeLog(), "w got 3|leave w");
    finish(w);
    requireReplaced(host, std::vector<Edit>{kFlowEdit});
    Waiting next = startWaiting(host, "n");
    YK_ASSERT_EQ(ykrt_completion_post(next.completion, &value, nullptr), 1);
    host.runReady();
    YK_ASSERT_EQ(host.takeLog(), "n received 3|leave n");
    finish(next);
}

YK_TEST(hot_replace_allows_modules_without_suspended_frames) {
    ScriptHost host(kVmLayout);
    Waiting w = startWaiting(host, "w");
    requireReplaced(host, std::vector<Edit>{kRelayEdit});
    static int32_t value = 8;
    YK_ASSERT_EQ(ykrt_completion_post(w.completion, &value, nullptr), 1);
    host.runReady();
    YK_ASSERT_EQ(host.takeLog(), "w got 8|leave w");
    finish(w);
}

YK_TEST(hot_replace_sees_frames_deep_in_a_cross_module_chain) {
    ScriptHost host(kVmLayout);
    // 挂起点位于 coro_flow，但链路中间有 coro_relay 的帧
    YkTask* task = host.spawn(host.makeEntry("coro_flow", "mixedChain", {"String", "Int"}, StringIntArgs{yk_string_from_cstr(host.space(), "m"), 6}));
    YK_ASSERT_EQ(ykrt_sched_pump(host.scheduler(), nullptr), YK_OK);
    YK_ASSERT_EQ(ykrt_task_state(task), YKRT_CORO_SUSPENDED);
    YK_ASSERT_EQ(replace(host, std::vector<Edit>{kRelayEdit}), YK_ERR_DENIED);
    YK_ASSERT_CONTAINS(lastError(host), "coro_relay");
    host.runReady();
    requireReplaced(host, std::vector<Edit>{kRelayEdit});
    YK_ASSERT_EQ(ykrt_task_state(task), YKRT_CORO_FINISHED);
    ykrt_task_release(task);
}

YK_TEST(hot_replace_sees_vm_frames_below_suspended_aot_frames) {
    // relay 为字节码，发起与挂起的 flow 为 AOT
    ScriptHost host(Layout{"aot-vm-aot", Engine::Aot, Engine::Aot, Engine::Vm, Engine::Aot});
    YkTask* task = host.spawn(host.makeEntry("coro_flow", "mixedChain", {"String", "Int"}, StringIntArgs{yk_string_from_cstr(host.space(), "x"), 6}));
    YK_ASSERT_EQ(ykrt_sched_pump(host.scheduler(), nullptr), YK_OK);
    YK_ASSERT_EQ(replace(host, std::vector<Edit>{kRelayEdit}), YK_ERR_DENIED);
    host.runReady();
    YK_ASSERT_EQ(ykrt_task_state(task), YKRT_CORO_FINISHED);
    requireReplaced(host, std::vector<Edit>{kRelayEdit});
    ykrt_task_release(task);
}

YK_TEST(hot_replace_waits_for_cancelled_task_cleanup) {
    ScriptHost host(kVmLayout);
    Waiting w = startWaiting(host, "c");
    YK_ASSERT_EQ(ykrt_task_cancel(w.task), YK_OK);
    // 已请求取消但清理尚未执行：清理体仍是旧版本代码
    YK_ASSERT_EQ(replace(host, std::vector<Edit>{kFlowEdit}), YK_ERR_DENIED);
    host.runReady();
    YK_ASSERT_EQ(host.takeLog(), "leave c");
    requireReplaced(host, std::vector<Edit>{kFlowEdit});
    finish(w);
}

YK_TEST(hot_replace_sees_pending_cleanup_from_module_without_frames) {
    ScriptHost host(kVmLayout);
    const FixtureModule scope = scopeModule("inline v1", "close v1");
    host.loadBytecode(bytecode(scope));
    host.loadBytecode(bytecode(consumerModule(scope)));
    // coro_scope 没有任何帧停在栈上，只有它创建的清理闭包仍待执行
    YkTask* task = host.spawn(host.makeEntry("coro_consumer", "borrowed"));
    YK_ASSERT_EQ(ykrt_sched_pump(host.scheduler(), nullptr), YK_OK);
    YK_ASSERT_EQ(host.space()->parked_execs->core.cleanup_len, 1u);
    const Patches patch{bytecode(scopeModule("inline v1", "close v2"))};
    YK_ASSERT_EQ(replace(host, patch), YK_ERR_DENIED);
    YK_ASSERT_CONTAINS(lastError(host), "still has a pending cleanup");
    YK_ASSERT_EQ(ykrt_task_cancel(task), YK_OK);
    host.runReady();
    YK_ASSERT_EQ(host.takeLog(), "close v1");
    ykrt_task_release(task);
    requireReplaced(host, patch);
}

YK_TEST(hot_replace_of_inline_body_requires_its_suspended_consumers) {
    ScriptHost host(kVmLayout);
    const FixtureModule v1 = scopeModule("inline v1", "close");
    const FixtureModule v2 = scopeModule("inline v2", "close");
    host.loadBytecode(bytecode(v1));
    host.loadBytecode(bytecode(consumerModule(v1)));
    YkTask* task = host.spawn(host.makeEntry("coro_consumer", "inlined"));
    YK_ASSERT_EQ(ykrt_sched_pump(host.scheduler(), nullptr), YK_OK);
    // 被内联方自身没有帧。只替换它时，消费方仍内嵌旧体，由既有函数体契约核验拒绝
    YK_ASSERT_TRUE(replace(host, Patches{bytecode(v2)}) != YK_OK);
    // 带上消费方后，消费方的挂起帧使整批被拒
    const Patches batch{bytecode(v2), bytecode(consumerModule(v2))};
    YK_ASSERT_EQ(replace(host, batch), YK_ERR_DENIED);
    YK_ASSERT_CONTAINS(lastError(host), "coro_consumer");
    host.runReady();
    YK_ASSERT_EQ(host.takeLog(), "body|inline v1");
    ykrt_task_release(task);
    requireReplaced(host, batch);
    ykrt_task_release(host.spawn(host.makeEntry("coro_consumer", "inlined")));
    host.runReady();
    YK_ASSERT_EQ(host.takeLog(), "body|inline v2");
}

YK_TEST(hot_replace_reaches_entry_closure_of_task_not_yet_started) {
    ScriptHost host(kVmLayout);
    // 未开始的协程没有执行帧，只持有入口闭包，与普通兼容闭包同规则：允许更新并进入新版
    YkTask* task = host.spawn(host.makeEntry("coro_flow", "virtualStep", {"String"}, yk_string_from_cstr(host.space(), "early")));
    requireReplaced(host, std::vector<Edit>{{"coro_flow", "Adder(40)", "Adder(50)"}});
    YK_ASSERT_EQ(yk_gc_collect(host.space()), YK_OK);
    host.runReady();
    YK_ASSERT_EQ(host.takeLog(), "early=52");
    ykrt_task_release(task);
}

YK_TEST(hot_replace_transaction_cannot_gain_new_suspensions) {
    ScriptHost host(kVmLayout);
    Waiting w = startWaiting(host, "t");
    // 候选初始化在同一事务内执行脚本；其中既不能驱动调度器，也不能自行挂起
    YkStatus inner[2] = {YK_OK, YK_OK};
    int hookRuns = 0;
    host.hostHook = [&] {
        ++hookRuns;
        inner[0] = ykrt_task_cancel(w.task);
        inner[1] = ykrt_sched_pump(host.scheduler(), nullptr);
    };
    const Edit initEdit{"coro_relay", "public interface Step {",
                        "public val probe: Int = probeDuringInit()\n\nfun probeDuringInit(): Int {\n    callThroughHost { trace(\"init canSuspend=\" + canSuspend().toString()) }\n    return 1\n}\n\npublic interface Step {"};
    requireReplaced(host, std::vector<Edit>{initEdit});
    YK_ASSERT_EQ(hookRuns, 1);
    YK_ASSERT_EQ(inner[0], YK_OK);
    YK_ASSERT_EQ(inner[1], YK_ERR_DENIED);
    YK_ASSERT_EQ(host.takeLog(), "init canSuspend=false");
    YK_ASSERT_EQ(ykrt_task_state(w.task), YKRT_CORO_SUSPENDED);
    // 事务内的驱动被拒绝后任务仍在就绪队列，提交后照常完成清理
    host.runReady();
    YK_ASSERT_EQ(ykrt_task_state(w.task), YKRT_CORO_CANCELLED);
    YK_ASSERT_EQ(host.takeLog(), "leave t");
    finish(w);
}

YK_TEST(hot_replace_from_inside_a_coroutine_is_rejected) {
    ScriptHost host(kVmLayout);
    YkStatus inner = YK_OK;
    const Patches patch = compilePatches({kRelayEdit});
    host.hostHook = [&] { inner = replace(host, patch); };
    YkTask* task = host.spawn(host.makeEntry("coro_flow", "queryThroughHost"));
    host.runReady();
    YK_ASSERT_EQ(inner, YK_ERR_DENIED);
    YK_ASSERT_EQ(ykrt_task_state(task), YKRT_CORO_FINISHED);
    ykrt_task_release(task);
    requireReplaced(host, std::vector<Edit>{kRelayEdit});
}

YK_TEST(hot_replace_repeatedly_around_suspended_tasks_does_not_leak) {
    ScriptHost host(kVmLayout);
    const Edit versions[] = {{"coro_relay", "\"relay-\"", "\"relay+\""}, {"coro_relay", "\"relay-\"", "\"relay/\""}};
    uint64_t live = 0u;
    for (int i = 0; i < 20; ++i) {
        Waiting w = startWaiting(host, "r");
        requireReplaced(host, std::vector<Edit>{versions[i % 2]});
        YK_ASSERT_EQ(ykrt_task_cancel(w.task), YK_OK);
        host.runReady();
        finish(w);
        YK_ASSERT_EQ(yk_gc_collect(host.space()), YK_OK);
        YkGcStats stats{};
        yk_gc_stats(host.space(), &stats);
        if (i == 3) {
            live = stats.live_objects;
        } else if (i > 3) {
            YK_ASSERT_EQ(stats.live_objects, live);
        }
    }
}
