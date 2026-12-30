#pragma once

#include "host_support.hpp"

extern "C" void ykrt_space_debug_version_stats(const YkSpace* space, uint32_t* out_active_aot, uint32_t* out_retired_aot, uint32_t* out_retired_vm);

/*
 * S06 / S07 场景：既由 host_tests 断言可观察行为，也由 ASan 构建（xmake 目标 host_asan_txn）运行，
 * 后者对修复前的回滚记录悬垂写入给出确定性的 heap-use-after-free 报告
 */
namespace rollback {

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

inline const char* kRootModV1 = R"(namespace host_s

@Native("host_s.drop")
internal fun drop(): Int

public class Box(public var n: Int)
public struct Couple(public val b: Box, public val k: Int)

public fun make(): Couple = Couple(Box(1), 2)
public fun sum(p: Couple): Int = p.b.n + p.k
)";

inline std::string rootModFailing() {
    return std::string(kRootModV1) + "internal val staged = drop()\ninternal val bad: Int = panic(\"rollback\")\n";
}

/* S06(a)：已迁移的复合值根（自身描述符与自有包装描述符）在候选初始化中被销毁后回滚 */
inline void runDestroyedValueRootRollback() {
    std::string label = "S06a value root";
    YkSpace* sp = hosttest::newVmSpace();
    DropState& s = dropState();
    s = DropState{};
    s.space = sp;
    HOST_REQUIRE(yk_space_bind_native(sp, "host_s.drop", nativeDropRoots, &kIntSig) == YK_OK);
    HOST_REQUIRE(hosttest::loadVm(sp, "host_s", kRootModV1) == YK_OK);
    struct {
        void* box;
        int32_t k;
    } pair{nullptr, 0};
    const YkHostFuncSig mkSig{0u, 0u, nullptr, "host_s.Couple"};
    HOST_REQUIRE(yk_space_call(sp, "host_s", "make", &mkSig, nullptr, &pair) == YK_OK && pair.box != nullptr);
    HOST_REQUIRE(yk_value_root_create(sp, "host_s.Couple", &pair, &s.roots[0]) == YK_OK);
    /* 可空值类型布局为 { T value; Boolean has }，has 位于 T 的完整大小之后 */
    struct {
        struct {
            void* box;
            int32_t k;
        } value;
        uint8_t has;
    } maybe{{pair.box, pair.k}, 1u};
    HOST_REQUIRE(yk_value_root_create(sp, "host_s.Couple?", &maybe, &s.roots[1]) == YK_OK);
    YkStatus st = hosttest::hotReplace(sp, "host_s", rootModFailing());
    HOST_EXPECT(st == YK_ERR_PANIC, label + " candidate init fails after destroying roots");
    HOST_EXPECT(s.destroyed[0] == YK_OK && s.destroyed[1] == YK_OK, label + " roots destroyed during candidate init");
    const char* pairT = "host_s.Couple";
    const YkHostFuncSig sumSig{0u, 1u, &pairT, "Int"};
    pair = {nullptr, 0};
    HOST_REQUIRE(yk_space_call(sp, "host_s", "make", &mkSig, nullptr, &pair) == YK_OK);
    int32_t r = 0;
    HOST_EXPECT(yk_space_call(sp, "host_s", "sum", &sumSig, &pair, &r) == YK_OK && r == 3, label + " old version keeps working");
    HOST_EXPECT(yk_gc_collect(sp) == YK_OK, label + " collection after rollback");
    HOST_EXPECT(hosttest::hotReplace(sp, "host_s", std::string(kRootModV1) + "public fun extra(): Int = 4\n") == YK_OK && hosttest::callInt(sp, "host_s", "extra") == 4, label + " next replacement succeeds");
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

inline const char* kProviderV1 = "namespace host_sa\n\npublic fun ver(): Int = 1\n";

inline std::string providerFailing() {
    return "namespace host_sa\n\n@Native(\"host_s.unroot\")\ninternal fun unroot(): Int\n\npublic fun ver(): Int = 2\ninternal val staged = unroot()\ninternal val bad: Int = panic(\"rollback\")\n";
}

inline const char* kImporterV1 = R"(namespace host_sb

import host_sa.*

public fun make(): () -> Int {
    val n = 10
    return { n + ver() }
}
)";

inline const char* kImporterV2 = R"(namespace host_sb

import host_sa.*

public fun make(): () -> Int {
    val n = 10
    val m = 20
    return { n + m + ver() }
}
)";

/* S06(b)（热替换 B）：不兼容捕获变化被静态拒绝；同时用仅移除未匹配 STRUCTURAL（Array<Int>）保留退役导入方，验证强制回收与回滚无悬垂 */
inline void runUnreachableRetiredImporterRollback() {
    std::string label = "S06b retired importer";
    YkSpace* sp = hosttest::newVmSpace();
    DropState& s = dropState();
    s = DropState{};
    s.space = sp;
    HOST_REQUIRE(yk_space_bind_native(sp, "host_s.unroot", nativeUnrootAndCollect, &kIntSig) == YK_OK);
    HOST_REQUIRE(hosttest::loadVm(sp, "host_sa", kProviderV1) == YK_OK);
    auto bv1 = hosttest::compileVmWithDep("host_sb", kImporterV1, "host_sa", kProviderV1);
    HOST_REQUIRE(yk_space_load_module(sp, bv1.data(), bv1.size(), nullptr, 0u) == YK_OK);
    const YkHostFuncSig mkSig{0u, 0u, nullptr, "Fn()->Int"};
    YkClosure* held = nullptr;
    HOST_REQUIRE(yk_space_call(sp, "host_sb", "make", &mkSig, nullptr, &held) == YK_OK && held != nullptr);
    HOST_REQUIRE(yk_root_add(sp, held) == YK_OK);
    auto bv2 = hosttest::compileVmWithDep("host_sb", kImporterV2, "host_sa", kProviderV1);
    HOST_EXPECT(yk_space_hot_replace_module(sp, bv2.data(), bv2.size()) == YK_ERR_BAD_MODULE, label + " incompatible capture change rejected under hot-swap B");
    HOST_REQUIRE(yk_root_remove(sp, held) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);

    // 保留未匹配 STRUCTURAL 数组描述符的退役导入方，验证候选失败回滚与强制 GC 安全
    {
        const char* arrImp1 = "namespace host_sb\nimport host_sa.*\npublic fun makeArr(): AnyRef = arrayOf(ver())\npublic fun read(): Int = ver()\n";
        const char* arrImp2 = "namespace host_sb\nimport host_sa.*\npublic fun makeArr(): AnyRef = \"replaced\"\npublic fun read(): Int = ver()\n";
        YkSpace* sp2 = hosttest::newVmSpace();
        s = DropState{};
        s.space = sp2;
        HOST_REQUIRE(yk_space_bind_native(sp2, "host_s.unroot", nativeUnrootAndCollect, &kIntSig) == YK_OK);
        HOST_REQUIRE(hosttest::loadVm(sp2, "host_sa", kProviderV1) == YK_OK);
        auto ab1 = hosttest::compileVmWithDep("host_sb", arrImp1, "host_sa", kProviderV1);
        HOST_REQUIRE(yk_space_load_module(sp2, ab1.data(), ab1.size(), nullptr, 0u) == YK_OK);
        const YkHostFuncSig anySig{0u, 0u, nullptr, "AnyRef"};
        void* arrObj = nullptr;
        HOST_REQUIRE(yk_space_call(sp2, "host_sb", "makeArr", &anySig, nullptr, &arrObj) == YK_OK && arrObj != nullptr);
        HOST_REQUIRE(yk_root_add(sp2, arrObj) == YK_OK);
        auto ab2 = hosttest::compileVmWithDep("host_sb", arrImp2, "host_sa", kProviderV1);
        HOST_REQUIRE(yk_space_hot_replace_module(sp2, ab2.data(), ab2.size()) == YK_OK);
        HOST_REQUIRE(yk_gc_collect(sp2) == YK_OK);
        HOST_EXPECT(retiredVm(sp2) == 1u, label + " live structural array keeps retired importer");
        s.unrootObj = arrObj;
        YkStatus st = hosttest::hotReplace(sp2, "host_sa", providerFailing());
        HOST_EXPECT(st == YK_ERR_PANIC, label + " candidate init fails after forced collection");
        HOST_EXPECT(s.unrooted == YK_OK && s.collected == YK_OK, label + " host dropped structural root and collected during init");
        HOST_EXPECT(yk_gc_collect(sp2) == YK_OK && retiredVm(sp2) == 0u, label + " retired importer released after collection");
        HOST_EXPECT(hosttest::callInt(sp2, "host_sb", "read") == 1, label + " rolled-back provider still routes to version 1");
        HOST_REQUIRE(yk_space_destroy(sp2) == YK_OK);
    }
}

/* ---- S07：旧闭包的兼容路由与不兼容批次拒绝 ---- */

inline const char* kRouteA1 = "namespace host_ra\n\npublic fun ver(): Int = 1\npublic fun gone(): Int = 5\npublic fun shape(): Int = 7\n";
inline const char* kRouteA2 = "namespace host_ra\n\npublic fun ver(): Int = 2\npublic fun shape(): Long = 70L\n";
inline const char* kRouteA3 = "namespace host_ra\n\npublic fun ver(): Int = 3\npublic fun shape(): Long = 70L\n";

inline const char* kRouteB1 = R"(namespace host_rb

import host_ra.*

internal var counter: Int = 100
internal val legacy: Int = 9
internal fun helper(): Int = 1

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
internal val held = make()
public fun read(): Int = held()
)";

inline std::string routeB2(bool incompatible) {
    std::string extra = incompatible ? "    internal val m = 0\n" : "";
    std::string use = incompatible ? " + m" : "";
    return std::string("namespace host_rb\n\nimport host_ra.*\n\ninternal var counter: Int = 100\ninternal fun helper(): Int = 2\n\n") + "public fun make(): () -> Int {\n    val n = 10\n" + extra + "    return { n" + use +
           " + ver() }\n}\n" + "public fun viaHelper(): () -> Int {\n    val n = 10\n" + extra + "    return { n" + use + " + helper() }\n}\n" + "public fun viaCounter(): () -> Int {\n    val n = 10\n" + extra + "    return { n" + use +
           " + counter }\n}\n" + "public fun bump(): Int {\n    counter = counter + 1\n    return counter\n}\n" +
           "internal val held = make()\npublic fun read(): Int = held()\ninternal val seen = held()\npublic fun observed(): Int = seen\n";
}

inline YkClosure* hostClosure(YkSpace* sp, const char* fn) {
    const YkHostFuncSig mkSig{0u, 0u, nullptr, "Fn()->Int"};
    YkClosure* c = nullptr;
    HOST_REQUIRE(yk_space_call(sp, "host_rb", fn, &mkSig, nullptr, &c) == YK_OK && c != nullptr);
    HOST_REQUIRE(yk_root_add(sp, c) == YK_OK);
    /* 工厂函数在新版本中删除：解除一次性调用留下的隐式契约，只保留闭包本身 */
    HOST_REQUIRE(yk_space_unbind_call(sp, "host_rb", fn, &mkSig) == YK_OK);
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
    YkSpace* sp = hosttest::newVmSpace();
    HOST_REQUIRE(hosttest::loadVm(sp, "host_ra", kRouteA1) == YK_OK);
    auto b1 = hosttest::compileVmWithDep("host_rb", kRouteB1, "host_ra", kRouteA1);
    HOST_REQUIRE(yk_space_load_module(sp, b1.data(), b1.size(), nullptr, 0u) == YK_OK);
    HOST_EXPECT(hosttest::callInt(sp, "host_rb", "read") == 11, label + " initial read");
    YkClosure* helperC = hostClosure(sp, "viaHelper");
    YkClosure* counterC = hostClosure(sp, "viaCounter");
    YkClosure* goneC = hostClosure(sp, "viaGone");
    YkClosure* shapeC = hostClosure(sp, "viaShape");
    YkClosure* legacyC = hostClosure(sp, "viaLegacy");
    HOST_EXPECT(callClosure(sp, goneC) == 15 && callClosure(sp, shapeC) == 17 && callClosure(sp, legacyC) == 19, label + " initial closures");

    // 热替换 B：原 D3 删除函数/变量、改变签名与捕获的批次在预检阶段整体拒绝
    auto a2 = hosttest::compileVm("host_ra", kRouteA2);
    auto b2 = hosttest::compileVmWithDep("host_rb", routeB2(incompatible), "host_ra", kRouteA2);
    YkBytecodePatch patches[2] = {{a2.data(), a2.size()}, {b2.data(), b2.size()}};
    YkStatus st = yk_space_hot_replace_modules(sp, patches, 2u);
    HOST_EXPECT(st == YK_ERR_BAD_MODULE, label + " incompatible batch rejected statically (" + hosttest::lastError(sp) + ")");
    HOST_EXPECT(hosttest::callInt(sp, "host_rb", "read") == 11, label + " old batch remains intact");
    HOST_EXPECT(callClosure(sp, helperC) == 11 && callClosure(sp, counterC) == 110 && callClosure(sp, goneC) == 15 && callClosure(sp, shapeC) == 17 && callClosure(sp, legacyC) == 19, label + " old closures untouched");
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* S07 正例与回滚：兼容批次中旧闭包与候选视图均路由到新 A/B，单换 A 继续跟随，兼容批次初始化失败整批回滚 */
inline void runRetiredRoutingRollback() {
    std::string label = "S07 compatible batch & rollback";
    const char* a1 = "namespace host_ra\n\npublic fun ver(): Int = 1\n";
    const char* a2 = "namespace host_ra\n\npublic fun ver(): Int = 2\n";
    const char* a3 = "namespace host_ra\n\npublic fun ver(): Int = 3\n";
    const char* b1 = "namespace host_rb\nimport host_ra.*\ninternal var counter: Int = 100\ninternal fun helper(): Int = 1\npublic fun make(): () -> Int { val n = 10; return { n + ver() } }\npublic fun viaCounter(): () -> Int { val n = "
                     "10; return { n + counter } "
                     "}\npublic fun bump(): Int { counter = counter + 1; return counter }\ninternal val held = make()\npublic fun read(): Int = held()\n";
    const char* b2 = "namespace host_rb\nimport host_ra.*\ninternal var counter: Int = 100\ninternal fun helper(): Int = 2\npublic fun make(): () -> Int { val n = 10; return { n + ver() + 1 } }\npublic fun viaCounter(): () -> Int { val n "
                     "= 10; return { n + "
                     "counter } }\npublic fun bump(): Int { counter = counter + 1; return counter }\ninternal val held = make()\npublic fun read(): Int = held()\ninternal val seen = held()\npublic fun observed(): Int = seen\n";
    const char* bFail = "namespace host_rb\nimport host_ra.*\ninternal var counter: Int = 100\ninternal fun helper(): Int = 2\npublic fun make(): () -> Int { val n = 10; return { n + ver() + 1 } }\npublic fun viaCounter(): () -> Int { val "
                        "n = 10; return { n + "
                        "counter } }\npublic fun bump(): Int { counter = counter + 1; return counter }\ninternal val held = make()\npublic fun read(): Int = held()\ninternal val bad: Int = panic(\"rollback\")\n";

    YkSpace* sp = hosttest::newVmSpace();
    HOST_REQUIRE(hosttest::loadVm(sp, "host_ra", a1) == YK_OK);
    auto bcB1 = hosttest::compileVmWithDep("host_rb", b1, "host_ra", a1);
    HOST_REQUIRE(yk_space_load_module(sp, bcB1.data(), bcB1.size(), nullptr, 0u) == YK_OK);
    YkClosure* counterC = hostClosure(sp, "viaCounter");
    HOST_EXPECT(hosttest::callInt(sp, "host_rb", "read") == 11 && callClosure(sp, counterC) == 110, label + " initial");

    auto bcA2 = hosttest::compileVm("host_ra", a2);
    auto bcBFail = hosttest::compileVmWithDep("host_rb", bFail, "host_ra", a2);
    YkBytecodePatch failPatches[2] = {{bcA2.data(), bcA2.size()}, {bcBFail.data(), bcBFail.size()}};
    HOST_EXPECT(yk_space_hot_replace_modules(sp, failPatches, 2u) == YK_ERR_PANIC, label + " compatible failing batch rolls back");
    HOST_EXPECT(hosttest::callInt(sp, "host_rb", "read") == 11 && callClosure(sp, counterC) == 110, label + " rollback restores A1/B1");

    auto bcB2 = hosttest::compileVmWithDep("host_rb", b2, "host_ra", a2);
    YkBytecodePatch okPatches[2] = {{bcA2.data(), bcA2.size()}, {bcB2.data(), bcB2.size()}};
    HOST_EXPECT(yk_space_hot_replace_modules(sp, okPatches, 2u) == YK_OK, label + " compatible batch applies: " + hosttest::lastError(sp));
    HOST_EXPECT(hosttest::callInt(sp, "host_rb", "observed") == 13 && hosttest::callInt(sp, "host_rb", "read") == 13, label + " candidate and commit view match");
    HOST_EXPECT(hosttest::callInt(sp, "host_rb", "bump") == 101 && callClosure(sp, counterC) == 111, label + " preserved state updated");
    HOST_EXPECT(hosttest::hotReplace(sp, "host_ra", a3) == YK_OK && hosttest::callInt(sp, "host_rb", "read") == 14, label + " subsequent A-only update routes B2 to A3");
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

inline void runRetiredRoutingScenarios() {
    runRetiredRouting(true);
    runRetiredRouting(false);
    runRetiredRoutingRollback();
}

} // namespace rollback
