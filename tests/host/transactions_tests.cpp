#include "host_support.hpp"
#include "host_groups.h"

#include "rollback_scenarios.hpp"

extern "C" void ykrt_space_debug_version_stats(const YkSpace* space, uint32_t* out_active_aot, uint32_t* out_retired_aot, uint32_t* out_retired_vm);

/* S04：宿主函数绑定纳入热替换事务（D2）；S06：回滚记录引用的状态在事务内保持有效；S07：本批刚退役版本按当前路由（D3） */

namespace {

const YkHostFuncSig kIntSig{0u, 0u, nullptr, "Int"};

struct ReentryProbe {
    YkFuncHandle* handle = nullptr;
    YkStatus resolveSt = YK_ERR_NOT_FOUND;
    YkStatus implicitSt = YK_ERR_NOT_FOUND;
    int32_t implicitValue = -1;
    int32_t handleValue = -1;
    bool callImplicit = true;
    bool resolve = true;
};

ReentryProbe g_reentry;

void nativeReenter(YkSpace* sp, void*, void* ret) {
    int32_t v = 0;
    if (g_reentry.callImplicit) {
        g_reentry.implicitSt = yk_space_call(sp, "host_t", "extra", &kIntSig, nullptr, &g_reentry.implicitValue);
    }
    if (g_reentry.resolve) {
        g_reentry.resolveSt = yk_space_resolve_func(sp, "host_t", "extra", &kIntSig, &g_reentry.handle);
        if (g_reentry.resolveSt == YK_OK) {
            (void)yk_func_handle_call(sp, g_reentry.handle, nullptr, &g_reentry.handleValue);
        }
    }
    std::memcpy(ret, &v, sizeof(v));
}

const std::string kBase = "@Native(\"host_t.reenter\")\ninternal fun reenter(): Int\npublic fun read(): Int = ";

YkSpace* reentrySpace() {
    YkSpace* sp = hosttest::newVmSpace();
    HOST_REQUIRE(yk_space_bind_native(sp, "host_t.reenter", nativeReenter, &kIntSig) == YK_OK);
    HOST_REQUIRE(hosttest::loadVm(sp, "host_t", kBase + "1\n") == YK_OK);
    return sp;
}

const std::string kFailingWithExtra = kBase + "2\npublic fun extra(): Int = 42\ninternal val staged = reenter()\ninternal val bad: Int = panic(\"rollback\")\n";

// 首次装载失败时也可能已有宿主绑定。回收失败版本后改用另一后端重装同名模块
void runFailedLoadBindings() {
    const auto bad = hosttest::buildModuleFiles("binding_fail", "host_t", "namespace host_t\n" + kFailingWithExtra);
    const auto good = hosttest::buildModuleFiles("binding_retry", "host_t", "namespace host_t\npublic fun extra(): Int = 73\n");
    for (bool aot : {false, true}) {
        const std::string label = aot ? "AOT failed load" : "VM failed load";
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(yk_space_bind_native(sp, "host_t.reenter", nativeReenter, &kIntSig) == YK_OK);
        HOST_REQUIRE(hosttest::loadVm(sp, "untouched", "public fun extra(): Int = 9\n") == YK_OK);
        HOST_REQUIRE(hosttest::callInt(sp, "untouched", "extra") == 9);
        YkFuncHandle* before = nullptr;
        HOST_REQUIRE(yk_space_resolve_func(sp, "untouched", "extra", &kIntSig, &before) == YK_OK);
        g_reentry = ReentryProbe{};
        HOST_REQUIRE(yk_space_load_module_file(sp, (aot ? bad.ykn : bad.ykb).string().c_str(), nullptr, 0u) == YK_ERR_PANIC);
        HOST_REQUIRE(g_reentry.implicitSt == YK_OK && g_reentry.implicitValue == 42);
        HOST_REQUIRE(g_reentry.resolveSt == YK_OK && g_reentry.handle && g_reentry.handleValue == 42);
        HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
        uint32_t active, retiredAot, retiredVm;
        ykrt_space_debug_version_stats(sp, &active, &retiredAot, &retiredVm);
        HOST_EXPECT(retiredAot == 0 && retiredVm == 0, label + " released the failed version");
        int32_t value = -1;
        HOST_EXPECT(yk_func_handle_call(sp, g_reentry.handle, nullptr, &value) == YK_ERR_DENIED && value == -1, label + " invalidated the explicit handle");
        HOST_EXPECT(yk_space_unbind_call(sp, "host_t", "extra", &kIntSig) == YK_ERR_NOT_FOUND, label + " removed the implicit binding");
        HOST_EXPECT(yk_func_handle_call(sp, before, nullptr, &value) == YK_OK && value == 9, label + " kept unrelated handle");
        HOST_EXPECT(yk_space_unbind_call(sp, "untouched", "extra", &kIntSig) == YK_OK, label + " kept unrelated implicit binding");
        HOST_REQUIRE(yk_space_load_module_file(sp, (aot ? good.ykb : good.ykn).string().c_str(), nullptr, 0u) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "host_t", "extra") == 73, label + " new call targets the other backend");
        HOST_EXPECT(yk_func_handle_call(sp, g_reentry.handle, nullptr, &value) == YK_ERR_DENIED, label + " old handle cannot revive");
        HOST_REQUIRE(yk_func_handle_release(sp, g_reentry.handle) == YK_OK);
        HOST_REQUIRE(yk_func_handle_release(sp, before) == YK_OK);
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

// S04(a)：候选初始化中取得的隐式引用与显式句柄在回滚后不再阻塞后续替换
void runFailedCandidateBindingsDoNotBlock() {
    std::string label = "S04a";
    YkSpace* sp = reentrySpace();
    g_reentry = ReentryProbe{};
    YkStatus st = hosttest::hotReplace(sp, "host_t", kFailingWithExtra);
    HOST_EXPECT(st == YK_ERR_PANIC, label + " candidate init fails");
    HOST_EXPECT(g_reentry.implicitSt == YK_OK && g_reentry.implicitValue == 42, label + " one-shot call sees candidate during init");
    HOST_EXPECT(g_reentry.resolveSt == YK_OK && g_reentry.handleValue == 42, label + " handle resolved against candidate during init");
    HOST_EXPECT(hosttest::callInt(sp, "host_t", "read") == 1, label + " old version kept");
    if (g_reentry.handle != nullptr) {
        HOST_EXPECT(yk_func_handle_release(sp, g_reentry.handle) == YK_OK, label + " failed handle can be released");
    }
    HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
    st = hosttest::hotReplace(sp, "host_t", kBase + "3\n");
    HOST_EXPECT(st == YK_OK, label + " unrelated replacement without extra() accepted (" + hosttest::lastError(sp) + ")");
    HOST_EXPECT(hosttest::callInt(sp, "host_t", "read") == 3, label + " replacement applied");
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

// S04(b)：失败事务中取得的显式句柄永久失效，后续同名同签名函数也不会让它复活
void runFailedCandidateHandleStaysInvalid() {
    std::string label = "S04b";
    YkSpace* sp = reentrySpace();
    g_reentry = ReentryProbe{};
    g_reentry.callImplicit = false;
    HOST_REQUIRE(hosttest::hotReplace(sp, "host_t", kFailingWithExtra) == YK_ERR_PANIC);
    HOST_REQUIRE(g_reentry.handle != nullptr);
    int32_t v = -1;
    HOST_EXPECT(yk_func_handle_call(sp, g_reentry.handle, nullptr, &v) == YK_ERR_DENIED && v == -1, label + " handle rejected after rollback");
    HOST_EXPECT(hosttest::lastError(sp).find("failed hot-replace") != std::string::npos, label + " diagnostic explains failed transaction");
    HOST_EXPECT(hosttest::hotReplace(sp, "host_t", kBase + "1\npublic fun extra(): Int = 77\n") == YK_OK, label + " later replacement redeclaring extra()");
    v = -1;
    HOST_EXPECT(yk_func_handle_call(sp, g_reentry.handle, nullptr, &v) == YK_ERR_DENIED && v == -1, label + " handle does not rebind to the new extra()");
    HOST_EXPECT(hosttest::callInt(sp, "host_t", "extra") == 77, label + " fresh one-shot call reaches the new extra()");
    HOST_EXPECT(yk_func_handle_release(sp, g_reentry.handle) == YK_OK, label + " invalid handle released");
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

// S04(c)：一次性调用解析成功即登记契约，与函数体 panic 无关
void runPanickingOneShotRegistersContract() {
    std::string label = "S04c";
    for (bool aot : {false, true}) {
        std::string l = label + (aot ? " aot" : " vm");
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "host_t", "public fun read(): Int = panic(\"bad\")\n") == YK_OK);
        int32_t r = 0;
        HOST_EXPECT(yk_space_call(sp, "host_t", "read", &kIntSig, nullptr, &r) == YK_ERR_PANIC, l + " body panics");
        YkStatus st = hosttest::hotReplace(sp, "host_t", "public fun read(): Float = 42.0f\n");
        HOST_EXPECT(st == YK_ERR_BAD_MODULE, l + " return type change rejected statically under hot-swap B");
        int32_t badArgs = 0;
        const char* intT = "Int";
        const YkHostFuncSig withArg{0u, 1u, &intT, "Int"};
        HOST_EXPECT(yk_space_call(sp, "host_t", "read", &withArg, &badArgs, &r) != YK_OK, l + " unresolved overload does not register");
        HOST_EXPECT(yk_space_unbind_call(sp, "host_t", "read", &kIntSig) == YK_OK, l + " explicit unbind");
        HOST_EXPECT(hosttest::hotReplace(sp, "host_t", "public fun read(): Float = 42.0f\n") == YK_ERR_BAD_MODULE, l + " signature change still rejected after unbind under hot-swap B");
        HOST_EXPECT(hosttest::hotReplace(sp, "host_t", "public fun read(): Int = 42\n") == YK_OK && hosttest::callInt(sp, "host_t", "read") == 42, l + " compatible body replacement allowed");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        (void)aot;
        break;
    }
}

// D2 正例：成功提交的事务中取得的绑定转正并保护契约；替换前已有的绑定在失败后恢复旧目标
void runCommittedAndPreexistingBindings() {
    std::string label = "S04 D2";
    YkSpace* sp = reentrySpace();
    YkFuncHandle* before = nullptr;
    HOST_REQUIRE(yk_space_resolve_func(sp, "host_t", "read", &kIntSig, &before) == YK_OK);
    int32_t pre = 0;
    HOST_REQUIRE(yk_space_call(sp, "host_t", "read", &kIntSig, nullptr, &pre) == YK_OK && pre == 1);
    g_reentry = ReentryProbe{};
    HOST_REQUIRE(hosttest::hotReplace(sp, "host_t", kFailingWithExtra) == YK_ERR_PANIC);
    int32_t v = -1;
    HOST_EXPECT(yk_func_handle_call(sp, before, nullptr, &v) == YK_OK && v == 1, label + " pre-existing handle restored to old target");
    HOST_EXPECT(hosttest::hotReplace(sp, "host_t", "public fun read(): Float = 1.0f\n") == YK_ERR_BAD_MODULE, label + " signature change rejected statically");
    if (g_reentry.handle != nullptr) {
        HOST_REQUIRE(yk_func_handle_release(sp, g_reentry.handle) == YK_OK);
    }

    g_reentry = ReentryProbe{};
    HOST_REQUIRE(hosttest::hotReplace(sp, "host_t", kBase + "4\npublic fun extra(): Int = 44\ninternal val staged = reenter()\n") == YK_OK);
    HOST_EXPECT(g_reentry.handleValue == 44 && g_reentry.implicitValue == 44, label + " bindings acquired in committed candidate");
    v = -1;
    HOST_EXPECT(g_reentry.handle != nullptr && yk_func_handle_call(sp, g_reentry.handle, nullptr, &v) == YK_OK && v == 44, label + " committed handle stays valid");
    HOST_EXPECT(hosttest::hotReplace(sp, "host_t", kBase + "5\npublic fun extra(): Float = 1.0f\n") == YK_ERR_BAD_MODULE, label + " signature change on extra rejected statically");
    v = -1;
    HOST_EXPECT(yk_func_handle_call(sp, before, nullptr, &v) == YK_OK && v == 4, label + " pre-existing handle follows committed version");
    if (g_reentry.handle != nullptr) {
        HOST_REQUIRE(yk_func_handle_release(sp, g_reentry.handle) == YK_OK);
    }
    HOST_REQUIRE(yk_func_handle_release(sp, before) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

} // namespace

int runTransactionsTests() {
    int before = hosttest::failures();
    runFailedLoadBindings();
    runFailedCandidateBindingsDoNotBlock();
    runFailedCandidateHandleStaysInvalid();
    runPanickingOneShotRegistersContract();
    runCommittedAndPreexistingBindings();
    rollback::runDestroyedValueRootRollback();
    rollback::runUnreachableRetiredImporterRollback();
    rollback::runRetiredRoutingScenarios();
    int n = hosttest::failures() - before;
    std::cerr << "[host] S04/S06/S07 transaction failures: " << n << "\n";
    return n;
}
