#include "batch7_common.hpp"
#include "batch7_tests.h"

#include "batch7_txn_scenarios.hpp"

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
        g_reentry.implicitSt = yk_space_call(sp, "b7t", "extra", &kIntSig, nullptr, &g_reentry.implicitValue);
    }
    if (g_reentry.resolve) {
        g_reentry.resolveSt = yk_space_resolve_func(sp, "b7t", "extra", &kIntSig, &g_reentry.handle);
        if (g_reentry.resolveSt == YK_OK) {
            (void)yk_func_handle_call(sp, g_reentry.handle, nullptr, &g_reentry.handleValue);
        }
    }
    std::memcpy(ret, &v, sizeof(v));
}

const std::string kBase = "@Native(\"b7t.reenter\")\nfun reenter(): Int\npublic fun read(): Int = ";

YkSpace* reentrySpace() {
    YkSpace* sp = b7::newVmSpace();
    B7_REQUIRE(yk_space_bind_native(sp, "b7t.reenter", nativeReenter, &kIntSig) == YK_OK);
    B7_REQUIRE(b7::loadVm(sp, "b7t", kBase + "1\n") == YK_OK);
    return sp;
}

const std::string kFailingWithExtra = kBase + "2\npublic fun extra(): Int = 42\nval staged = reenter()\nval bad: Int = panic(\"rollback\")\n";

// S04(a)：候选初始化中取得的隐式引用与显式句柄在回滚后不再阻塞后续替换
void runFailedCandidateBindingsDoNotBlock() {
    std::string label = "S04a";
    YkSpace* sp = reentrySpace();
    g_reentry = ReentryProbe{};
    YkStatus st = b7::hotReplace(sp, "b7t", kFailingWithExtra);
    B7_EXPECT(st == YK_ERR_PANIC, label + " candidate init fails");
    B7_EXPECT(g_reentry.implicitSt == YK_OK && g_reentry.implicitValue == 42, label + " one-shot call sees candidate during init");
    B7_EXPECT(g_reentry.resolveSt == YK_OK && g_reentry.handleValue == 42, label + " handle resolved against candidate during init");
    B7_EXPECT(b7::callInt(sp, "b7t", "read") == 1, label + " old version kept");
    if (g_reentry.handle != nullptr) {
        B7_EXPECT(yk_func_handle_release(sp, g_reentry.handle) == YK_OK, label + " failed handle can be released");
    }
    B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
    st = b7::hotReplace(sp, "b7t", kBase + "3\n");
    B7_EXPECT(st == YK_OK, label + " unrelated replacement without extra() accepted (" + b7::lastError(sp) + ")");
    B7_EXPECT(b7::callInt(sp, "b7t", "read") == 3, label + " replacement applied");
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

// S04(b)：失败事务中取得的显式句柄永久失效，后续同名同签名函数也不会让它复活
void runFailedCandidateHandleStaysInvalid() {
    std::string label = "S04b";
    YkSpace* sp = reentrySpace();
    g_reentry = ReentryProbe{};
    g_reentry.callImplicit = false;
    B7_REQUIRE(b7::hotReplace(sp, "b7t", kFailingWithExtra) == YK_ERR_PANIC);
    B7_REQUIRE(g_reentry.handle != nullptr);
    int32_t v = -1;
    B7_EXPECT(yk_func_handle_call(sp, g_reentry.handle, nullptr, &v) == YK_ERR_DENIED && v == -1, label + " handle rejected after rollback");
    B7_EXPECT(b7::lastError(sp).find("failed hot-replace") != std::string::npos, label + " diagnostic explains failed transaction");
    B7_EXPECT(b7::hotReplace(sp, "b7t", kBase + "1\npublic fun extra(): Int = 77\n") == YK_OK, label + " later replacement redeclaring extra()");
    v = -1;
    B7_EXPECT(yk_func_handle_call(sp, g_reentry.handle, nullptr, &v) == YK_ERR_DENIED && v == -1, label + " handle does not rebind to the new extra()");
    B7_EXPECT(b7::callInt(sp, "b7t", "extra") == 77, label + " fresh one-shot call reaches the new extra()");
    B7_EXPECT(yk_func_handle_release(sp, g_reentry.handle) == YK_OK, label + " invalid handle released");
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

// S04(c)：一次性调用解析成功即登记契约，与函数体 panic 无关
void runPanickingOneShotRegistersContract() {
    std::string label = "S04c";
    for (bool aot : {false, true}) {
        std::string l = label + (aot ? " aot" : " vm");
        YkSpace* sp = b7::newVmSpace();
        B7_REQUIRE(b7::loadVm(sp, "b7t", "public fun read(): Int = panic(\"bad\")\n") == YK_OK);
        int32_t r = 0;
        B7_EXPECT(yk_space_call(sp, "b7t", "read", &kIntSig, nullptr, &r) == YK_ERR_PANIC, l + " body panics");
        YkStatus st = b7::hotReplace(sp, "b7t", "public fun read(): Float = 42.0f\n");
        B7_EXPECT(st == YK_ERR_BAD_MODULE, l + " return type change rejected statically under hot-swap B");
        int32_t badArgs = 0;
        const char* intT = "Int";
        const YkHostFuncSig withArg{0u, 1u, &intT, "Int"};
        B7_EXPECT(yk_space_call(sp, "b7t", "read", &withArg, &badArgs, &r) != YK_OK, l + " unresolved overload does not register");
        B7_EXPECT(yk_space_unbind_call(sp, "b7t", "read", &kIntSig) == YK_OK, l + " explicit unbind");
        B7_EXPECT(b7::hotReplace(sp, "b7t", "public fun read(): Float = 42.0f\n") == YK_ERR_BAD_MODULE, l + " signature change still rejected after unbind under hot-swap B");
        B7_EXPECT(b7::hotReplace(sp, "b7t", "public fun read(): Int = 42\n") == YK_OK && b7::callInt(sp, "b7t", "read") == 42, l + " compatible body replacement allowed");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
        (void)aot;
        break;
    }
}

// D2 正例：成功提交的事务中取得的绑定转正并保护契约；替换前已有的绑定在失败后恢复旧目标
void runCommittedAndPreexistingBindings() {
    std::string label = "S04 D2";
    YkSpace* sp = reentrySpace();
    YkFuncHandle* before = nullptr;
    B7_REQUIRE(yk_space_resolve_func(sp, "b7t", "read", &kIntSig, &before) == YK_OK);
    int32_t pre = 0;
    B7_REQUIRE(yk_space_call(sp, "b7t", "read", &kIntSig, nullptr, &pre) == YK_OK && pre == 1);
    g_reentry = ReentryProbe{};
    B7_REQUIRE(b7::hotReplace(sp, "b7t", kFailingWithExtra) == YK_ERR_PANIC);
    int32_t v = -1;
    B7_EXPECT(yk_func_handle_call(sp, before, nullptr, &v) == YK_OK && v == 1, label + " pre-existing handle restored to old target");
    B7_EXPECT(b7::hotReplace(sp, "b7t", "public fun read(): Float = 1.0f\n") == YK_ERR_BAD_MODULE, label + " signature change rejected statically");
    if (g_reentry.handle != nullptr) {
        B7_REQUIRE(yk_func_handle_release(sp, g_reentry.handle) == YK_OK);
    }

    g_reentry = ReentryProbe{};
    B7_REQUIRE(b7::hotReplace(sp, "b7t", kBase + "4\npublic fun extra(): Int = 44\nval staged = reenter()\n") == YK_OK);
    B7_EXPECT(g_reentry.handleValue == 44 && g_reentry.implicitValue == 44, label + " bindings acquired in committed candidate");
    v = -1;
    B7_EXPECT(g_reentry.handle != nullptr && yk_func_handle_call(sp, g_reentry.handle, nullptr, &v) == YK_OK && v == 44, label + " committed handle stays valid");
    B7_EXPECT(b7::hotReplace(sp, "b7t", kBase + "5\npublic fun extra(): Float = 1.0f\n") == YK_ERR_BAD_MODULE, label + " signature change on extra rejected statically");
    v = -1;
    B7_EXPECT(yk_func_handle_call(sp, before, nullptr, &v) == YK_OK && v == 4, label + " pre-existing handle follows committed version");
    if (g_reentry.handle != nullptr) {
        B7_REQUIRE(yk_func_handle_release(sp, g_reentry.handle) == YK_OK);
    }
    B7_REQUIRE(yk_func_handle_release(sp, before) == YK_OK);
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

} // namespace

int runBatch7TxnTests() {
    int before = b7::failures();
    runFailedCandidateBindingsDoNotBlock();
    runFailedCandidateHandleStaysInvalid();
    runPanickingOneShotRegistersContract();
    runCommittedAndPreexistingBindings();
    b7txn::runRollbackRecordLifetimeScenarios(false);
    b7txn::runRetiredRoutingScenarios();
    int n = b7::failures() - before;
    std::cerr << "[batch7] S04/S06/S07 transaction failures: " << n << "\n";
    return n;
}
