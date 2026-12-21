#pragma once

#include "batch7_common.hpp"

extern "C" void ykrt_space_debug_version_stats(const YkSpace* space, uint32_t* out_active_aot, uint32_t* out_retired_aot, uint32_t* out_retired_vm);

/*
 * S06 / S07 场景：既由 host_tests 断言可观察行为，也由 ASan 构建（xmake 目标 host_asan_txn）运行，
 * 后者对修复前的回滚记录悬垂写入给出确定性的 heap-use-after-free 报告
 */
namespace b7txn {

inline const YkHostFuncSig kIntSig{0u, 0u, nullptr, "Int"};

inline uint32_t retiredVm(YkSpace* sp) {
    uint32_t a = 0u;
    uint32_t r = 0u;
    uint32_t v = 0u;
    ykrt_space_debug_version_stats(sp, &a, &r, &v);
    return v;
}

struct DropState {
    YkSpace* space = nullptr;
    YkValueRoot* roots[2] = {nullptr, nullptr};
    YkStatus destroyed[2] = {YK_ERR_NOT_FOUND, YK_ERR_NOT_FOUND};
    void* unrootObj = nullptr;
    YkStatus unrooted = YK_ERR_NOT_FOUND;
    YkStatus collected = YK_ERR_NOT_FOUND;
    uint32_t retiredAfterGc = 99u;
};

inline DropState& dropState() {
    static DropState s;
    return s;
}

/* 候选初始化中由宿主销毁已迁移的复合值根 */
inline void nativeDropRoots(YkSpace*, void*, void* ret) {
    DropState& s = dropState();
    for (int i = 0; i < 2; ++i) {
        if (s.roots[i] != nullptr) {
            s.destroyed[i] = yk_value_root_destroy(s.roots[i]);
            s.roots[i] = nullptr;
        }
    }
    int32_t v = 0;
    std::memcpy(ret, &v, sizeof(v));
}

/* 候选初始化中使持有退役版本的唯一闭包不可达并强制 GC */
inline void nativeUnrootAndCollect(YkSpace* sp, void*, void* ret) {
    DropState& s = dropState();
    if (s.unrootObj != nullptr) {
        s.unrooted = yk_root_remove(sp, s.unrootObj);
        s.unrootObj = nullptr;
    }
    s.collected = yk_gc_collect(sp);
    s.retiredAfterGc = retiredVm(sp);
    int32_t v = 0;
    std::memcpy(ret, &v, sizeof(v));
}

inline const char* kRootModV1 = R"(namespace b7s

@Native("b7s.drop")
fun drop(): Int

public class Box(public var n: Int)
public struct Couple(public val b: Box, public val k: Int)

public fun make(): Couple = Couple(Box(1), 2)
public fun sum(p: Couple): Int = p.b.n + p.k
)";

inline std::string rootModFailing() {
    return std::string(kRootModV1) + "val staged = drop()\nval bad: Int = panic(\"rollback\")\n";
}

/* S06(a)：已迁移的复合值根（自身描述符与自有包装描述符）在候选初始化中被销毁后回滚 */
inline void runDestroyedValueRootRollback() {
    std::string label = "S06a value root";
    YkSpace* sp = b7::newVmSpace();
    DropState& s = dropState();
    s = DropState{};
    s.space = sp;
    B7_REQUIRE(yk_space_bind_native(sp, "b7s.drop", nativeDropRoots, &kIntSig) == YK_OK);
    B7_REQUIRE(b7::loadVm(sp, "b7s", kRootModV1) == YK_OK);
    struct {
        void* box;
        int32_t k;
    } pair{nullptr, 0};
    const YkHostFuncSig mkSig{0u, 0u, nullptr, "b7s.Couple"};
    B7_REQUIRE(yk_space_call(sp, "b7s", "make", &mkSig, nullptr, &pair) == YK_OK && pair.box != nullptr);
    B7_REQUIRE(yk_value_root_create(sp, "b7s.Couple", &pair, &s.roots[0]) == YK_OK);
    /* 可空值类型布局为 { T value; Boolean has }，has 位于 T 的完整大小之后 */
    struct {
        struct {
            void* box;
            int32_t k;
        } value;
        uint8_t has;
    } maybe{{pair.box, pair.k}, 1u};
    B7_REQUIRE(yk_value_root_create(sp, "b7s.Couple?", &maybe, &s.roots[1]) == YK_OK);
    YkStatus st = b7::hotReplace(sp, "b7s", rootModFailing());
    B7_EXPECT(st == YK_ERR_PANIC, label + " candidate init fails after destroying roots");
    B7_EXPECT(s.destroyed[0] == YK_OK && s.destroyed[1] == YK_OK, label + " roots destroyed during candidate init");
    const char* pairT = "b7s.Couple";
    const YkHostFuncSig sumSig{0u, 1u, &pairT, "Int"};
    pair = {nullptr, 0};
    B7_REQUIRE(yk_space_call(sp, "b7s", "make", &mkSig, nullptr, &pair) == YK_OK);
    int32_t r = 0;
    B7_EXPECT(yk_space_call(sp, "b7s", "sum", &sumSig, &pair, &r) == YK_OK && r == 3, label + " old version keeps working");
    B7_EXPECT(yk_gc_collect(sp) == YK_OK, label + " collection after rollback");
    B7_EXPECT(b7::hotReplace(sp, "b7s", std::string(kRootModV1) + "public fun extra(): Int = 4\n") == YK_OK && b7::callInt(sp, "b7s", "extra") == 4, label + " next replacement succeeds");
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

inline const char* kProviderV1 = "namespace b7sa\n\npublic fun ver(): Int = 1\n";

inline std::string providerFailing() {
    return "namespace b7sa\n\n@Native(\"b7s.unroot\")\nfun unroot(): Int\n\npublic fun ver(): Int = 2\nval staged = unroot()\nval bad: Int = panic(\"rollback\")\n";
}

inline const char* kImporterV1 = R"(namespace b7sb

import b7sa.*

public fun make(): () -> Int {
    val n = 10
    return { n + ver() }
}
)";

inline const char* kImporterV2 = R"(namespace b7sb

import b7sa.*

public fun make(): () -> Int {
    val n = 10
    val m = 20
    return { n + m + ver() }
}
)";

/* S06(b)：退役导入方在候选初始化中变得不可达并被强制收集，随后初始化失败回滚其导入槽 */
inline void runUnreachableRetiredImporterRollback() {
    std::string label = "S06b retired importer";
    YkSpace* sp = b7::newVmSpace();
    DropState& s = dropState();
    s = DropState{};
    s.space = sp;
    B7_REQUIRE(yk_space_bind_native(sp, "b7s.unroot", nativeUnrootAndCollect, &kIntSig) == YK_OK);
    B7_REQUIRE(b7::loadVm(sp, "b7sa", kProviderV1) == YK_OK);
    auto bv1 = b7::compileVmWithDep("b7sb", kImporterV1, "b7sa", kProviderV1);
    B7_REQUIRE(yk_space_load_module(sp, bv1.data(), bv1.size(), nullptr, 0u) == YK_OK);
    const YkHostFuncSig mkSig{0u, 0u, nullptr, "Fn()->Int"};
    YkClosure* held = nullptr;
    B7_REQUIRE(yk_space_call(sp, "b7sb", "make", &mkSig, nullptr, &held) == YK_OK && held != nullptr);
    B7_REQUIRE(yk_root_add(sp, held) == YK_OK);
    auto bv2 = b7::compileVmWithDep("b7sb", kImporterV2, "b7sa", kProviderV1);
    B7_REQUIRE(yk_space_hot_replace_module(sp, bv2.data(), bv2.size()) == YK_OK);
    B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
    B7_EXPECT(retiredVm(sp) == 1u, label + " incompatible closure keeps the retired importer");
    s.unrootObj = held;
    YkStatus st = b7::hotReplace(sp, "b7sa", providerFailing());
    B7_EXPECT(st == YK_ERR_PANIC, label + " candidate init fails after forced collection");
    B7_EXPECT(s.unrooted == YK_OK && s.collected == YK_OK, label + " host dropped the closure and collected during init");
    B7_EXPECT(s.retiredAfterGc == 1u, label + " retired importer kept until the transaction ends");
    B7_EXPECT(yk_gc_collect(sp) == YK_OK && retiredVm(sp) == 0u, label + " retired importer released after the transaction");
    YkClosure* fresh = nullptr;
    B7_REQUIRE(yk_space_call(sp, "b7sb", "make", &mkSig, nullptr, &fresh) == YK_OK);
    int32_t r = 0;
    const YkHostFuncSig callSig{0u, 0u, nullptr, "Int"};
    B7_EXPECT(yk_closure_call(sp, fresh, &callSig, nullptr, &r) == YK_OK && r == 31, label + " rolled-back provider still routes to version 1");
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

inline void runRollbackRecordLifetimeScenarios(bool verbose) {
    if (verbose) {
        std::cerr << "[batch7] S06 destroyed value root rollback\n";
    }
    runDestroyedValueRootRollback();
    if (verbose) {
        std::cerr << "[batch7] S06 unreachable retired importer rollback\n";
    }
    runUnreachableRetiredImporterRollback();
}

/* ---- S07：本批刚退役版本中不兼容旧闭包发出的调用与状态访问按当前路由（D3） ---- */

inline const char* kRouteA1 = "namespace b7ra\n\npublic fun ver(): Int = 1\npublic fun gone(): Int = 5\npublic fun shape(): Int = 7\n";
inline const char* kRouteA2 = "namespace b7ra\n\npublic fun ver(): Int = 2\npublic fun shape(): Long = 70L\n";
inline const char* kRouteA3 = "namespace b7ra\n\npublic fun ver(): Int = 3\npublic fun shape(): Long = 70L\n";

inline const char* kRouteB1 = R"(namespace b7rb

import b7ra.*

var counter: Int = 100
val legacy: Int = 9
fun helper(): Int = 1

public fun make(): () -> Int {
    val n = 10
    return { n + ver() }
}
public fun viaHelper(): () -> Int {
    val n = 10
    return { n + helper() }
}
public fun viaCounter(): () -> Int {
    val n = 10
    return { n + counter }
}
public fun viaGone(): () -> Int {
    val n = 10
    return { n + gone() }
}
public fun viaShape(): () -> Int {
    val n = 10
    return { n + shape() }
}
public fun viaLegacy(): () -> Int {
    val n = 10
    return { n + legacy }
}
val held = make()
public fun read(): Int = held()
)";

inline std::string routeB2(bool incompatible) {
    std::string extra = incompatible ? "    val m = 0\n" : "";
    std::string use = incompatible ? " + m" : "";
    return std::string("namespace b7rb\n\nimport b7ra.*\n\nvar counter: Int = 100\nfun helper(): Int = 2\n\n") + "public fun make(): () -> Int {\n    val n = 10\n" + extra + "    return { n" + use + " + ver() }\n}\n" +
           "public fun viaHelper(): () -> Int {\n    val n = 10\n" + extra + "    return { n" + use + " + helper() }\n}\n" + "public fun viaCounter(): () -> Int {\n    val n = 10\n" + extra + "    return { n" + use + " + counter }\n}\n" +
           "public fun bump(): Int {\n    counter = counter + 1\n    return counter\n}\n" + "val held = make()\npublic fun read(): Int = held()\nval seen = held()\npublic fun observed(): Int = seen\n";
}

inline YkClosure* hostClosure(YkSpace* sp, const char* fn) {
    const YkHostFuncSig mkSig{0u, 0u, nullptr, "Fn()->Int"};
    YkClosure* c = nullptr;
    B7_REQUIRE(yk_space_call(sp, "b7rb", fn, &mkSig, nullptr, &c) == YK_OK && c != nullptr);
    B7_REQUIRE(yk_root_add(sp, c) == YK_OK);
    /* 工厂函数在新版本中删除：解除一次性调用留下的隐式契约，只保留闭包本身 */
    B7_REQUIRE(yk_space_unbind_call(sp, "b7rb", fn, &mkSig) == YK_OK);
    return c;
}

inline int32_t callClosure(YkSpace* sp, YkClosure* c, YkStatus* outSt = nullptr) {
    const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    int32_t r = -1;
    YkStatus st = yk_closure_call(sp, c, &sig, nullptr, &r);
    if (outSt != nullptr) {
        *outSt = st;
    }
    return st == YK_OK ? r : -1000 - static_cast<int32_t>(st);
}

inline void runRetiredRouting(bool incompatible) {
    std::string label = std::string("S07 ") + (incompatible ? "incompatible" : "compatible");
    YkSpace* sp = b7::newVmSpace();
    B7_REQUIRE(b7::loadVm(sp, "b7ra", kRouteA1) == YK_OK);
    auto b1 = b7::compileVmWithDep("b7rb", kRouteB1, "b7ra", kRouteA1);
    B7_REQUIRE(yk_space_load_module(sp, b1.data(), b1.size(), nullptr, 0u) == YK_OK);
    B7_EXPECT(b7::callInt(sp, "b7rb", "read") == 11, label + " initial read");
    YkClosure* helperC = hostClosure(sp, "viaHelper");
    YkClosure* counterC = hostClosure(sp, "viaCounter");
    YkClosure* goneC = hostClosure(sp, "viaGone");
    YkClosure* shapeC = hostClosure(sp, "viaShape");
    YkClosure* legacyC = hostClosure(sp, "viaLegacy");
    B7_EXPECT(callClosure(sp, goneC) == 15 && callClosure(sp, shapeC) == 17 && callClosure(sp, legacyC) == 19, label + " initial closures");

    auto a2 = b7::compileVm("b7ra", kRouteA2);
    auto b2 = b7::compileVmWithDep("b7rb", routeB2(incompatible), "b7ra", kRouteA2);
    YkBytecodePatch patches[2] = {{a2.data(), a2.size()}, {b2.data(), b2.size()}};
    YkStatus st = yk_space_hot_replace_modules(sp, patches, 2u);
    B7_EXPECT(st == YK_OK, label + " batch replacement of A and B (" + b7::lastError(sp) + ")");
    B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
    B7_EXPECT(b7::callInt(sp, "b7rb", "observed") == 12, label + " initializer saw candidate A through the old closure");
    B7_EXPECT(b7::callInt(sp, "b7rb", "read") == 12, label + " old closure calls new A after commit");
    B7_EXPECT(callClosure(sp, helperC) == 12, label + " same-module call follows current version");
    B7_EXPECT(callClosure(sp, counterC) == 110, label + " top-level state follows current version");
    B7_EXPECT(b7::callInt(sp, "b7rb", "bump") == 101 && callClosure(sp, counterC) == 111, label + " old closure sees state written by new code");
    B7_EXPECT(callClosure(sp, goneC) == 15, label + " deleted callee keeps old implementation");
    B7_EXPECT(callClosure(sp, shapeC) == 17, label + " incompatible callee keeps old implementation");
    YkStatus legacySt = YK_OK;
    callClosure(sp, legacyC, &legacySt);
    B7_EXPECT(legacySt == YK_ERR_PANIC && b7::lastError(sp).find("no longer exists after hot-replace") != std::string::npos, label + " deleted top-level variable panics");

    B7_EXPECT(b7::hotReplace(sp, "b7ra", kRouteA3) == YK_OK, label + " later replacement of A alone");
    B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
    B7_EXPECT(b7::callInt(sp, "b7rb", "read") == 13 && b7::callInt(sp, "b7rb", "observed") == 12, label + " retired importer follows A again");
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* S07：批次失败时本批旧版本的导入随候选视图一并恢复 */
inline void runRetiredRoutingRollback() {
    std::string label = "S07 rollback";
    YkSpace* sp = b7::newVmSpace();
    B7_REQUIRE(b7::loadVm(sp, "b7ra", kRouteA1) == YK_OK);
    auto b1 = b7::compileVmWithDep("b7rb", kRouteB1, "b7ra", kRouteA1);
    B7_REQUIRE(yk_space_load_module(sp, b1.data(), b1.size(), nullptr, 0u) == YK_OK);
    auto a2 = b7::compileVm("b7ra", kRouteA2);
    std::string failingB = routeB2(true) + "val bad: Int = panic(\"rollback\")\n";
    auto b2 = b7::compileVmWithDep("b7rb", failingB, "b7ra", kRouteA2);
    YkBytecodePatch patches[2] = {{a2.data(), a2.size()}, {b2.data(), b2.size()}};
    B7_EXPECT(yk_space_hot_replace_modules(sp, patches, 2u) == YK_ERR_PANIC, label + " batch fails");
    B7_EXPECT(b7::callInt(sp, "b7rb", "read") == 11, label + " old importer routes back to A version 1");
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

inline void runRetiredRoutingScenarios() {
    runRetiredRouting(true);
    runRetiredRouting(false);
    runRetiredRoutingRollback();
}

} // namespace b7txn
