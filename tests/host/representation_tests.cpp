#include "host_support.hpp"
#include "host_groups.h"

#include "yaniko/dev.h"

/*
 * D11：同一空间内同一名义类型的表示一经确定（整批预检通过、进入初始化前），后续冷装载、失败后重装与热替换都不得赋予不兼容的表示；
 * 仅预检失败不留记录，初始化回滚与 GC 都不解除约束，普通方法体不属于表示，新空间不受影响
 */

namespace {

std::string repSrc(const std::string& typeDecl, const std::string& extra, const std::string& make = "T(1)") {
    return "namespace host_rep\n\n@Native(\"host_rep.fail\")\ninternal val FAIL: Boolean\n\n@Native(\"host_rep.tick\")\ninternal fun tick(): Int\n\n@Native(\"host_rep.save\")\ninternal fun save(o: AnyRef)\n\n" + typeDecl + extra +
           "\ninternal val started = tick()\ninternal val ready = setup()\n\ninternal fun setup(): Int {\n    if (FAIL) {\n        save(" + make + ")\n        panic(\"init failed\")\n    }\n    return 0\n}\n\npublic fun probe(): Int = 1\n";
}

const std::string kBaseT = "public class T(public val a: Int) {\n    public fun m(): Int = a\n}\n";
const std::string kChangedT = "public class T(public val a: String, public val b: Int) {\n    public fun m(): Int = b\n}\n";
const std::string kMethodT = "public class T(public val a: Int) {\n    public fun m(): Int = a + 1\n}\n";
const std::string kIfaceT = "public interface I {\n    internal fun f(): Int\n}\n\npublic class T(public val a: Int) : I {\n    public fun m(): Int = a\n    public override fun f(): Int = a\n}\n";
const std::string kReadA = "public fun readA(o: AnyRef): Int = (o as T).a\n";

int g_ticks = 0;
std::vector<void*> g_saved;

void nativeTick(YkSpace*, void*, void* ret) {
    int32_t v = ++g_ticks;
    std::memcpy(ret, &v, sizeof(v));
}

void nativeSave(YkSpace* sp, void* args, void*) {
    void* obj = nullptr;
    std::memcpy(&obj, args, sizeof(obj));
    HOST_REQUIRE(yk_root_add(sp, obj) == YK_OK);
    g_saved.push_back(obj);
}

YkSpace* repSpace(bool aot) {
    YkSpace* sp = aot ? hosttest::newAotSpace() : hosttest::newVmSpace();
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
    HOST_REQUIRE(yk_space_bind_native(sp, "host_rep.save", nativeSave, &saveSig) == YK_OK);
    HOST_REQUIRE(yk_space_bind_native(sp, "host_rep.tick", nativeTick, &tickSig) == YK_OK);
    g_ticks = 0;
    g_saved.clear();
    return sp;
}

void setFail(YkSpace* sp, bool fail) {
    uint8_t v = fail ? 1u : 0u;
    HOST_REQUIRE(yk_space_provide_val(sp, "host_rep.fail", "Boolean", &v, 1u) == YK_OK);
}

YkStatus loadBytes(YkSpace* sp, const std::vector<uint8_t>& bytes) {
    return yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
}

void releaseAll(YkSpace* sp) {
    for (void* o : g_saved) {
        HOST_REQUIRE(yk_root_remove(sp, o) == YK_OK);
    }
    g_saved.clear();
    HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
}

void expectRejectedBeforeInit(YkSpace* sp, YkStatus st, int ticksBefore, const std::string& label) {
    HOST_EXPECT(st == YK_ERR_BAD_MODULE, label + " incompatible representation rejected (status " + std::to_string(static_cast<int>(st)) + ")");
    HOST_EXPECT(g_ticks == ticksBefore, label + " rejected before initialization");
    HOST_EXPECT(hosttest::lastError(sp).find("host_rep.T") != std::string::npos && hosttest::lastError(sp).find("representation") != std::string::npos, label + " diagnostic names the type: " + hosttest::lastError(sp));
}

void runPrecheckOnly() {
    std::string label = "D11 precheck-only failure";
    YkSpace* sp = repSpace(false);
    setFail(sp, false);
    auto bad = hosttest::compileVm("host_rep", repSrc(kBaseT, "\n@Native(\"host_rep.missing\")\ninternal fun missing(): Int\n"));
    YkStatus st = loadBytes(sp, bad);
    HOST_EXPECT(st != YK_OK && st != YK_ERR_PANIC && g_ticks == 0, label + " fails during precheck");
    auto changed = hosttest::compileVm("host_rep", repSrc(kChangedT, "", "T(\"x\", 1)"));
    HOST_EXPECT(loadBytes(sp, changed) == YK_OK && g_ticks == 1, label + " leaves no representation record: " + hosttest::lastError(sp));
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

void runInitFailure(bool releaseAndCollect) {
    std::string label = std::string("D11 init failure") + (releaseAndCollect ? " (roots released, GC)" : " (object kept)");
    YkSpace* sp = repSpace(false);
    setFail(sp, true);
    auto base = hosttest::compileVm("host_rep", repSrc(kBaseT, kReadA));
    HOST_EXPECT(loadBytes(sp, base) == YK_ERR_PANIC && g_ticks == 1, label + " first load fails in init");
    if (releaseAndCollect) {
        releaseAll(sp);
    }
    setFail(sp, false);
    expectRejectedBeforeInit(sp, loadBytes(sp, hosttest::compileVm("host_rep", repSrc(kChangedT, "", "T(\"x\", 1)"))), 1, label + " changed fields");
    expectRejectedBeforeInit(sp, loadBytes(sp, hosttest::compileVm("host_rep", repSrc(kIfaceT, ""))), 1, label + " changed interface set");
    HOST_EXPECT(loadBytes(sp, hosttest::compileVm("host_rep", repSrc(kMethodT, kReadA))) == YK_OK && g_ticks == 2, label + " method-body change reloads: " + hosttest::lastError(sp));
    if (!releaseAndCollect && g_saved.size() == 1u) {
        const char* anyT = "AnyRef";
        const YkHostFuncSig sig{0u, 1u, &anyT, "Int"};
        int32_t r = -1;
        HOST_EXPECT(yk_space_call(sp, "host_rep", "readA", &sig, &g_saved[0], &r) == YK_OK && r == 1, label + " old object field stays readable under the same representation");
    }
    releaseAll(sp);
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);

    YkSpace* fresh = repSpace(false);
    setFail(fresh, false);
    HOST_EXPECT(loadBytes(fresh, hosttest::compileVm("host_rep", repSrc(kChangedT, "", "T(\"x\", 1)"))) == YK_OK, label + " new space accepts the other representation");
    HOST_REQUIRE(yk_space_destroy(fresh) == YK_OK);
}

void runAotForms() {
    std::string label = "D11 aot";
    hosttest::BuiltModule base = hosttest::buildModuleFiles("fixture_rep_base", "host_rep", repSrc(kBaseT, ""));
    hosttest::BuiltModule changed = hosttest::buildModuleFiles("fixture_rep_changed", "host_rep", repSrc(kChangedT, "", "T(\"x\", 1)"));
    hosttest::BuiltModule method = hosttest::buildModuleFiles("fixture_rep_method", "host_rep", repSrc(kMethodT, ""));
    for (bool fromFile : {true, false}) {
        std::string l = label + (fromFile ? " file" : " bytes");
        YkSpace* sp = repSpace(true);
        setFail(sp, true);
        YkStatus st = fromFile ? yk_space_load_module_file(sp, base.ykn.string().c_str(), nullptr, 0u) : loadBytes(sp, hosttest::readBytes(base.ykn));
        HOST_EXPECT(st == YK_ERR_PANIC, l + " first load fails in init");
        releaseAll(sp);
        setFail(sp, false);
        st = fromFile ? yk_space_load_module_file(sp, changed.ykn.string().c_str(), nullptr, 0u) : loadBytes(sp, hosttest::readBytes(changed.ykn));
        expectRejectedBeforeInit(sp, st, 1, l + " changed image");
        expectRejectedBeforeInit(sp, loadBytes(sp, hosttest::readBytes(changed.ykb)), 1, l + " changed bytecode after a failed image");
        st = fromFile ? yk_space_load_module_file(sp, method.ykn.string().c_str(), nullptr, 0u) : loadBytes(sp, hosttest::readBytes(method.ykn));
        HOST_EXPECT(st == YK_OK, l + " method-body change reloads: " + hosttest::lastError(sp));
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

/* 热替换候选新增的类型：进入候选初始化即确定表示，回滚后不解除 */
void runCandidateNewType() {
    std::string label = "D11 candidate new type";
    YkSpace* sp = repSpace(false);
    setFail(sp, false);
    const std::string v1 = repSrc(kBaseT, "");
    HOST_REQUIRE(loadBytes(sp, hosttest::compileVm("host_rep", v1)) == YK_OK);
    int ticks = g_ticks;
    const std::string n1 = "public class N(public val a: Int) {\n    public fun g(): Int = a\n}\n";
    const std::string n2 = "public class N(public val a: String) {\n    public fun g(): Int = 2\n}\n";
    const std::string n3 = "public class N(public val a: Int) {\n    public fun g(): Int = a + 10\n}\n";
    HOST_EXPECT(hosttest::hotReplace(sp, "host_rep", repSrc(kBaseT, n1 + "internal val made = save(N(1))\ninternal val later = tick()\ninternal val bad: Int = panic(\"candidate failed\")\n")) == YK_ERR_PANIC,
                label + " candidate fails in init");
    ticks = g_ticks;
    releaseAll(sp);
    YkStatus st = hosttest::hotReplace(sp, "host_rep", repSrc(kBaseT, n2 + "internal val later = tick()\n"));
    HOST_EXPECT(st == YK_ERR_BAD_MODULE && g_ticks == ticks, label + " incompatible representation rejected before init");
    HOST_EXPECT(hosttest::lastError(sp).find("host_rep.N") != std::string::npos, label + " diagnostic names the candidate type: " + hosttest::lastError(sp));
    HOST_EXPECT(hosttest::hotReplace(sp, "host_rep", repSrc(kBaseT, n3 + "internal val later = tick()\n")) == YK_OK && g_ticks == ticks + 1, label + " same representation accepted: " + hosttest::lastError(sp));
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* U01 / D11 / D3：跨版本逻辑类型契约（共享表示不得消除逻辑实参、可空性、函数签名、嵌套值、枚举负载、实现接口与泛型声明差异） */
void runLogicalReload() {
    const std::string prefix = "namespace zz\n\npublic class Item(public val n: Int)\n";
    auto makeV1 = [&](const std::string& extra) {
        return prefix +
               "public class T(public val xs: List<String>)\n"
               "@Native(\"zz.save\")\ninternal fun keep(o: AnyRef)\n"
               "@Native(\"zz.tick\")\ninternal fun tick(): Int\n"
               "internal val started = tick()\n"
               "internal val saved = keep(T(listOf(\"abc\")))\n" +
               extra + "internal val stop: Int = panic(\"no\")\n";
    };
    auto makeV2 = [&](const std::string& decl, const std::string& bodyExtra) {
        return prefix + decl +
               "\n@Native(\"zz.tick\")\ninternal fun tick(): Int\n"
               "internal val started = tick()\n" +
               bodyExtra;
    };
    const std::string v1Src = makeV1("");
    const std::string v2ItemSrc = makeV2("public class T(public val xs: List<Item>)\n", "public fun observed(o: AnyRef): AnyRef = (o as T).xs[0]\n"
                                                                                        "public fun isItem(o: AnyRef): Boolean = o is Item\n"
                                                                                        "public fun isString(o: AnyRef): Boolean = o is String\n");
    const std::string v2SameSrc = makeV2("public class T(public val xs: List<String>)\n", "public fun observed(o: AnyRef): AnyRef = (o as T).xs[0]\n"
                                                                                          "public fun isItem(o: AnyRef): Boolean = o is Item\n"
                                                                                          "public fun isString(o: AnyRef): Boolean = o is String\n");
    const std::string v2AnyRefSrc = makeV2("public class T(public val xs: List<AnyRef>)\n", "public fun ok(): Int = 1\n");
    const std::string v2IntSrc = makeV2("public class T(public val xs: List<Int>)\n", "public fun ok(): Int = 1\n");
    const std::string v2NullSrc = makeV2("public class T(public val xs: List<String>?)\n", "public fun ok(): Int = 1\n");

    hosttest::BuiltModule b1 = hosttest::buildModuleFiles("fixture_u01_v1", "zz", v1Src);
    hosttest::BuiltModule b2Item = hosttest::buildModuleFiles("fixture_u01_v2_item", "zz", v2ItemSrc);
    hosttest::BuiltModule b2Same = hosttest::buildModuleFiles("fixture_u01_v2_same", "zz", v2SameSrc);
    hosttest::BuiltModule b2Any = hosttest::buildModuleFiles("fixture_u01_v2_any", "zz", v2AnyRefSrc);
    hosttest::BuiltModule b2Int = hosttest::buildModuleFiles("fixture_u01_v2_int", "zz", v2IntSrc);
    hosttest::BuiltModule b2Null = hosttest::buildModuleFiles("fixture_u01_v2_null", "zz", v2NullSrc);

    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
    const YkHostFuncSig readSig{0u, 1u, &anyT, "AnyRef"};
    const YkHostFuncSig testSig{0u, 1u, &anyT, "Boolean"};

    // 1. 预检失败不留表示约束
    {
        YkSpace* sp = hosttest::newVmSpace();
        g_ticks = 0;
        g_saved.clear();
        HOST_REQUIRE(yk_space_bind_native(sp, "zz.save", nativeSave, &saveSig) == YK_OK);
        HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
        auto bad = hosttest::compileVm("zz", makeV1("@Native(\"zz.missing\")\ninternal fun missing(): Int\n"));
        YkStatus st = loadBytes(sp, bad);
        HOST_EXPECT(st != YK_OK && st != YK_ERR_PANIC && g_ticks == 0, "U01 precheck-only failure does not run init");
        HOST_EXPECT(loadBytes(sp, hosttest::compileVm("zz", v2ItemSrc)) == YK_OK && g_ticks == 1, "U01 precheck-only failure leaves no logical rep constraint: " + hosttest::lastError(sp));
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }

    // 2. 初始化失败（保活对象 / 释放并 GC）× VM、AOT 文件、AOT 字节与跨模式
    enum class Mode {
        Vm,
        AotFile,
        AotBytes,
        AotFailVmReload,
        VmFailAotReload
    };
    for (Mode m : {Mode::Vm, Mode::AotFile, Mode::AotBytes, Mode::AotFailVmReload, Mode::VmFailAotReload}) {
        for (bool releaseGc : {false, true}) {
            std::string label = "U01 logical reload mode=" + std::to_string(static_cast<int>(m)) + (releaseGc ? " gc" : " kept");
            bool firstAot = (m == Mode::AotFile || m == Mode::AotBytes || m == Mode::AotFailVmReload);
            bool nextAotFile = (m == Mode::AotFile || m == Mode::VmFailAotReload);
            bool nextAotBytes = (m == Mode::AotBytes);
            YkSpace* sp = (firstAot || nextAotFile || nextAotBytes) ? hosttest::newAotSpace() : hosttest::newVmSpace();
            if (m == Mode::AotFailVmReload || m == Mode::VmFailAotReload) {
                // 跨模式重装须先装入对应的 std：当前空间已具备 std.ykn
                yk_space_destroy(sp);
                sp = hosttest::newAotSpace();
            }
            g_ticks = 0;
            g_saved.clear();
            HOST_REQUIRE(yk_space_bind_native(sp, "zz.save", nativeSave, &saveSig) == YK_OK);
            HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
            auto loadOne = [&](const hosttest::BuiltModule& bm, bool useAotFile, bool useAotBytes) -> YkStatus {
                if (useAotFile) {
                    return yk_space_load_module_file(sp, bm.ykn.string().c_str(), nullptr, 0u);
                }
                if (useAotBytes) {
                    return loadBytes(sp, hosttest::readBytes(bm.ykn));
                }
                return loadBytes(sp, hosttest::readBytes(bm.ykb));
            };
            YkStatus st1 = loadOne(b1, m == Mode::AotFile || m == Mode::AotFailVmReload, m == Mode::AotBytes);
            HOST_EXPECT(st1 == YK_ERR_PANIC && g_ticks == 1 && g_saved.size() == 1u, label + " first load panics in init");
            if (releaseGc) {
                releaseAll(sp);
            }
            auto expectReject = [&](const hosttest::BuiltModule& bm, const char* what) {
                YkStatus st = loadOne(bm, nextAotFile, nextAotBytes);
                HOST_EXPECT(st == YK_ERR_BAD_MODULE && g_ticks == 1, label + " " + what + " rejected before init (st=" + std::to_string(static_cast<int>(st)) + " ticks=" + std::to_string(g_ticks) + ")");
                HOST_EXPECT(hosttest::lastError(sp).find("zz.T") != std::string::npos && hosttest::lastError(sp).find("representation") != std::string::npos, label + " " + what + " diagnostic: " + hosttest::lastError(sp));
            };
            expectReject(b2Item, "List<String> -> List<Item>");
            expectReject(b2Any, "List<String> -> List<AnyRef>");
            expectReject(b2Int, "List<String> -> List<Int>");
            expectReject(b2Null, "List<String> -> List<String>?");
            HOST_EXPECT(loadOne(b2Same, nextAotFile, nextAotBytes) == YK_OK && g_ticks == 2, label + " same List<String> reloads: " + hosttest::lastError(sp));
            if (!releaseGc && g_saved.size() == 1u) {
                void* val = nullptr;
                uint8_t isItem = 9u;
                uint8_t isStr = 9u;
                HOST_EXPECT(yk_space_call(sp, "zz", "observed", &readSig, &g_saved[0], &val) == YK_OK, label + " old object readable");
                HOST_EXPECT(yk_space_call(sp, "zz", "isItem", &testSig, &val, &isItem) == YK_OK && isItem == 0u, label + " old element is not Item");
                HOST_EXPECT(yk_space_call(sp, "zz", "isString", &testSig, &val, &isStr) == YK_OK && isStr == 1u, label + " old element stays String");
            }
            releaseAll(sp);
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }

    // 3. 新空间允许装载 List<Item>
    {
        YkSpace* sp = hosttest::newVmSpace();
        g_ticks = 0;
        HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
        HOST_EXPECT(loadBytes(sp, hosttest::compileVm("zz", v2ItemSrc)) == YK_OK && g_ticks == 1, "U01 new space accepts List<Item>: " + hosttest::lastError(sp));
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }

    // 4. 嵌套、可空、函数签名、枚举负载、实现接口、跨模块与泛型声明差异
    auto testPairReject = [&](const std::string& label, const std::string& decl1, const std::string& decl2, const char* expectedType) {
        YkSpace* sp = hosttest::newVmSpace();
        g_ticks = 0;
        HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
        std::string s1 = prefix + "@Native(\"zz.tick\")\ninternal fun tick(): Int\ninternal val started = tick()\n" + decl1 + "\ninternal val boom: Int = panic(\"fail\")\n";
        std::string s2 = prefix + "@Native(\"zz.tick\")\ninternal fun tick(): Int\ninternal val started = tick()\n" + decl2 + "\npublic fun ok(): Int = 1\n";
        HOST_EXPECT(loadBytes(sp, hosttest::compileVm("zz", s1)) == YK_ERR_PANIC && g_ticks == 1, "U01 " + label + " first init fails");
        HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
        YkStatus st = loadBytes(sp, hosttest::compileVm("zz", s2));
        HOST_EXPECT(st == YK_ERR_BAD_MODULE && g_ticks == 1, "U01 " + label + " rejected before init (st=" + std::to_string(static_cast<int>(st)) + ")");
        HOST_EXPECT(hosttest::lastError(sp).find(expectedType) != std::string::npos, "U01 " + label + " names type: " + hosttest::lastError(sp));
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    };
    testPairReject("nullable generic arg", "public class T(public val xs: List<String>?)", "public class T(public val xs: List<Item>?)", "zz.T");
    testPairReject("function param generic arg", "public class T(public val f: (List<String>) -> Unit)", "public class T(public val f: (List<Item>) -> Unit)", "zz.T");
    testPairReject("nullable function vs nullable result", "internal class T(internal val f: (() -> String)?)", "internal class T(internal val f: () -> String?)", "zz.T");
    testPairReject("generic nullable function vs nullable result", "internal class T<X>(internal val f: (() -> X)?)\ninternal class Holder(internal val t: T<String>)",
                   "internal class T<X>(internal val f: () -> X?)\ninternal class Holder(internal val t: T<String>)", "zz.T");
    testPairReject("generic interface second overload", "internal interface I<X> { internal fun get(x: Int): Int\n    internal fun get(x: String): List<String> }\ninternal class Holder(internal val i: I<String>)",
                   "internal interface I<X> { internal fun get(x: Int): Int\n    internal fun get(x: String): List<Item> }\ninternal class Holder(internal val i: I<String>)", "zz.I");
    testPairReject("nested InlineArray", "public class T(public val xs: InlineArray<List<String>, 2>)", "public class T(public val xs: InlineArray<List<Item>, 2>)", "zz.T");
    testPairReject("enum payload generic arg", "public enum E { None, Some(xs: List<String>) }", "public enum E { None, Some(xs: List<Item>) }", "zz.E");
    testPairReject("implemented generic interface", "public interface I<X> { internal fun take(x: X): Int }\npublic class T : I<String> { public override fun take(x: String): Int = 1 }",
                   "public interface I<X> { internal fun take(x: X): Int }\npublic class T : I<Item> { public override fun take(x: Item): Int = 1 }", "zz.T");
    testPairReject("generic type param swap", "public class PairBox<A, B>(public val a: A, public val b: B)\ninternal val p = PairBox<String, Item>(\"x\", Item(1))",
                   "public class PairBox<A, B>(public val a: B, public val b: A)\ninternal val p = PairBox<String, Item>(Item(1), \"x\")", "PairBox");
    testPairReject("generic field param to concrete", "public class ListBox<X>(public val xs: List<X>)\ninternal val p = ListBox<String>(listOf(\"x\"))",
                   "public class ListBox<X>(public val xs: List<String>)\ninternal val p = ListBox<Item>(listOf(\"x\"))", "ListBox");

    // 5. 跨模块 Box<String> 与 Box<Item> 共存不冲突，但存储位置改类型被拒绝
    {
        const std::string depSrc = "namespace u01dep\n\npublic class Box<T>(public val value: T)\n";
        const std::string appV1 = "namespace u01app\nimport u01dep.*\n\n"
                                  "public class Item(public val n: Int)\n"
                                  "public class Holder(public val b: Box<String>)\n"
                                  "public class Multi(public val bs: Box<String>, public val bi: Box<Item>)\n"
                                  "@Native(\"u01app.tick\")\ninternal fun tick(): Int\n"
                                  "internal val started = tick()\n"
                                  "internal val m = Multi(Box(\"a\"), Box(Item(7)))\n"
                                  "public fun readStr(): String = m.bs.value\n"
                                  "public fun readItem(): Int = m.bi.value.n\n"
                                  "internal val boom: Int = panic(\"fail\")\n";
        const std::string appV2Bad = "namespace u01app\nimport u01dep.*\n\n"
                                     "public class Item(public val n: Int)\n"
                                     "public class Holder(public val b: Box<Item>)\n"
                                     "@Native(\"u01app.tick\")\ninternal fun tick(): Int\n"
                                     "internal val started = tick()\n"
                                     "public fun ok(): Int = 1\n";
        const std::string appV2Good = "namespace u01app\nimport u01dep.*\n\n"
                                      "public class Item(public val n: Int)\n"
                                      "public class Holder(public val b: Box<String>)\n"
                                      "public class Multi(public val bs: Box<String>, public val bi: Box<Item>)\n"
                                      "@Native(\"u01app.tick\")\ninternal fun tick(): Int\n"
                                      "internal val started = tick()\n"
                                      "internal val m = Multi(Box(\"ok\"), Box(Item(9)))\n"
                                      "public fun readStr(): String = m.bs.value\n"
                                      "public fun readItem(): Int = m.bi.value.n\n";
        YkSpace* sp = hosttest::newVmSpace();
        g_ticks = 0;
        HOST_REQUIRE(yk_space_bind_native(sp, "u01app.tick", nativeTick, &tickSig) == YK_OK);
        HOST_REQUIRE(loadBytes(sp, hosttest::compileVm("u01dep", depSrc)) == YK_OK);
        HOST_EXPECT(loadBytes(sp, hosttest::compileVmWithDep("u01app", appV1, "u01dep", depSrc)) == YK_ERR_PANIC && g_ticks == 1, "U01 cross-module Box<String>/Box<Item> coexistence first init fails");
        HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
        YkStatus stBad = loadBytes(sp, hosttest::compileVmWithDep("u01app", appV2Bad, "u01dep", depSrc));
        HOST_EXPECT(stBad == YK_ERR_BAD_MODULE && g_ticks == 1, "U01 cross-module Holder(Box<String> -> Box<Item>) rejected before init");
        HOST_EXPECT(loadBytes(sp, hosttest::compileVmWithDep("u01app", appV2Good, "u01dep", depSrc)) == YK_OK && g_ticks == 2, "U01 cross-module Box<T>.value: T coexists with multiple ref args: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "u01app", "readItem") == 9, "U01 Box<Item> works");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void runLogicalHotSwapAndDev() {
    auto makeSrc = [](int kind, bool newer) {
        std::string t = newer ? "Item" : "String";
        std::string val = newer ? "Item(7)" : "\"abc\"";
        std::string x = "namespace hot\ninternal class Item(internal val id: Int)\ninternal var tag = 0\npublic fun readTag(): Int = tag\n";
        if (kind == 0) {
            x += "internal class State(internal val xs: List<" + t + ">)\ninternal val s = State(listOf(" + val + "))\npublic fun get(): AnyRef = s.xs[0]\n";
        } else if (kind == 1) {
            x += "internal val xs: List<" + t + "> = listOf(" + val + ")\npublic fun get(): AnyRef = xs[0]\n";
        } else if (kind == 2) {
            // 仅闭包捕获类型改变：旧闭包保留旧体（tag = 1）和旧捕获（String），新闭包使用新体（tag = 2）和新捕获（Item）
            x += std::string("internal fun maker(): () -> AnyRef {\n    val xs: List<") + t + "> = listOf(" + val + ")\n    return { tag = " + (newer ? "2" : "1") +
                 "; xs[0] }\n}\n"
                 "internal val c = maker()\n"
                 "internal var fresh: (() -> AnyRef)? = null\n"
                 "public fun get(): AnyRef = c()\n"
                 "public fun makeFresh(): AnyRef {\n    val f = maker()\n    fresh = f\n    return f()\n}\n";
        } else if (kind == 3) {
            // 捕获与签名兼容，仅函数体变化：存量闭包应进入新体（tag = 2）
            x += std::string("internal fun maker(): () -> AnyRef {\n    val xs: List<String> = listOf(\"abc\")\n    return { tag = ") + (newer ? "2" : "1") +
                 "; xs[0] }\n}\n"
                 "internal val c = maker()\n"
                 "public fun get(): AnyRef = c()\n";
        } else if (kind == 4) {
            // 可变 var 捕获（varbox）逻辑类型改变：旧闭包保留旧体和旧捕获，新闭包使用新体和新捕获
            x += std::string("internal fun maker(): () -> AnyRef {\n    var xs: List<") + t + "> = listOf(" + val + ")\n    return { tag = " + (newer ? "2" : "1") +
                 "; xs[0] }\n}\n"
                 "internal val c = maker()\n"
                 "public fun get(): AnyRef = c()\n"
                 "public fun makeFresh(): AnyRef = maker()()\n";
        }
        return x + "public fun isString(o: AnyRef): Boolean = o is String\npublic fun isItem(o: AnyRef): Boolean = o is Item\n";
    };

    const char* anyT = "AnyRef";
    const YkHostFuncSig readSig{0u, 0u, nullptr, "AnyRef"};
    const YkHostFuncSig testSig{0u, 1u, &anyT, "Boolean"};

    std::string directErr[5];
    std::string devErr[5];

    for (bool service : {false, true}) {
        for (int kind = 0; kind < 5; ++kind) {
            bool expectAllow = (kind == 3);
            std::string label = std::string(service ? "U01 dev kind=" : "U01 hot kind=") + std::to_string(kind);
            YkSpace* sp = hosttest::newVmSpace();
            YkDevSession* dev = nullptr;
            std::string a = makeSrc(kind, false);
            std::string b = makeSrc(kind, true);
            bool applied = false;
            std::string errMsg;
            uint64_t genBefore = 0u;
            uint64_t genAfter = 0u;
            if (service) {
                dev = yk_dev_session_create(sp, nullptr);
                YkSourceFile af{"hot.yk", a.c_str(), a.size()};
                YkSourceFile bf{"hot.yk", b.c_str(), b.size()};
                YkDevModuleSpec spec{};
                spec.module_name = "hot";
                spec.memory_files = &af;
                spec.memory_file_count = 1u;
                HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
                HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
                genBefore = yk_dev_generation(dev);
                HOST_REQUIRE(yk_dev_set_module_sources(dev, "hot", &bf, 1u) == YK_OK);
                YkDevStatus dst = yk_dev_wait_and_poll(dev, 60000, nullptr);
                genAfter = yk_dev_generation(dev);
                applied = (dst == YK_DEV_STATUS_APPLIED);
                errMsg = yk_dev_last_error(dev) != nullptr ? yk_dev_last_error(dev) : "";
                if (!expectAllow) {
                    HOST_EXPECT(dst == YK_DEV_STATUS_RESTART_REQUIRED, label + " requests restart: " + errMsg);
                    HOST_EXPECT(genAfter == genBefore, label + " generation unchanged on reject");
                } else {
                    HOST_EXPECT(dst == YK_DEV_STATUS_APPLIED, label + " allowed: " + errMsg);
                    HOST_EXPECT(genAfter == genBefore + 1u, label + " generation advances on apply");
                }
            } else {
                HOST_REQUIRE(hosttest::loadVm(sp, "hot", a) == YK_OK);
                YkStatus st = hosttest::hotReplace(sp, "hot", b);
                applied = (st == YK_OK);
                errMsg = hosttest::lastError(sp);
                if (!expectAllow) {
                    HOST_EXPECT(st == YK_ERR_BAD_MODULE, label + " rejected: " + errMsg);
                } else {
                    HOST_EXPECT(st == YK_OK, label + " allowed: " + errMsg);
                }
            }
            if (!expectAllow) {
                (service ? devErr[kind] : directErr[kind]) = errMsg;
            }
            void* val = nullptr;
            uint8_t isStr = 9u;
            uint8_t isItem = 9u;
            HOST_EXPECT(yk_space_call(sp, "hot", "get", &readSig, nullptr, &val) == YK_OK, label + " get succeeds");
            HOST_EXPECT(yk_space_call(sp, "hot", "isString", &testSig, &val, &isStr) == YK_OK, label + " isString succeeds");
            HOST_EXPECT(yk_space_call(sp, "hot", "isItem", &testSig, &val, &isItem) == YK_OK, label + " isItem succeeds");
            int32_t tag = hosttest::callInt(sp, "hot", "readTag");
            if (!expectAllow) {
                HOST_EXPECT(!applied && isStr == 1u && isItem == 0u, label + " keeps old String value");
                if (kind == 2 || kind == 4) {
                    HOST_EXPECT(tag == 1, label + " old closure stays on old version after reject");
                }
            } else {
                HOST_EXPECT(tag == 2 && isStr == 1u && isItem == 0u, label + " compatible closure enters new body (tag=2), got tag=" + std::to_string(tag));
            }
            if (dev != nullptr) {
                yk_dev_session_destroy(dev);
            }
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }
    for (int kind : {0, 1, 2, 4}) {
        HOST_EXPECT(!directErr[kind].empty() && devErr[kind] == directErr[kind], "U01 direct and ykdev reject reason match for kind=" + std::to_string(kind) + ": [" + directErr[kind] + "] vs [" + devErr[kind] + "]");
    }

    // 热替换 B：原 D3 调用函数 List<String> -> List<Item> 改为预检静态拒绝
    {
        const std::string v1 = "namespace d3l\ninternal class Item(internal val n: Int)\ninternal fun helper(xs: List<String>): Int = xs.size + 10\n"
                               "internal fun maker(): () -> Int {\n    val xs: List<String> = listOf(\"a\", \"b\")\n    return { helper(xs) }\n}\n"
                               "internal val c = maker()\npublic fun runOld(): Int = c()\n";
        const std::string v2 = "namespace d3l\ninternal class Item(internal val n: Int)\ninternal fun helper(xs: List<Item>): Int = xs[0].n\n"
                               "internal fun maker(): () -> Int {\n    val xs: List<Item> = listOf(Item(99))\n    return { helper(xs) }\n}\n"
                               "internal val c = maker()\npublic fun runOld(): Int = c()\npublic fun runNew(): Int = maker()()\n";
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "d3l", v1) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "d3l", "runOld") == 12, "U01 B initial old closure");
        HOST_EXPECT(hosttest::hotReplace(sp, "d3l", v2) == YK_ERR_BAD_MODULE, "U01 B List<String>->List<Item> rejected statically: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "d3l", "runOld") == 12, "U01 B old closure untouched");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

/* V01：泛型推断字段、含推断字段的拆分实例、深层类型别名链，以及 Carrier.t.x 直接读取与等价正例 */
void runGenericDeclEvidence() {
    const char* anyT = "AnyRef";
    const YkHostFuncSig readNoArgSig{0u, 0u, nullptr, "AnyRef"};
    const YkHostFuncSig readOneArgSig{0u, 1u, &anyT, "AnyRef"};
    const YkHostFuncSig testSig{0u, 1u, &anyT, "Boolean"};
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};

    // A1：普通共享泛型 T<A, B> 推断字段 val x = a -> val x = b（对照显式标注、只换初值、Carrier.t.x 直接读取、新空间、失败重装、直接热替换与 ykdev）
    {
        auto makeHotSrc = [](bool annot, bool newer, bool addReadMethod) {
            std::string x = "namespace hot\ninternal class Item(internal val id: Int)\ninternal class T<A, B>(internal val a: A, internal val b: B) {\n    internal val x";
            if (annot) {
                x += newer ? ": B" : ": A";
            }
            x += newer ? " = b\n" : " = a\n";
            if (addReadMethod) {
                x += newer ? "    internal fun read(): B = x\n" : "    internal fun read(): A = x\n";
            }
            x += "}\ninternal val t = T<String, Item>(\"x\", Item(1))\n";
            if (addReadMethod && newer) {
                x += "internal fun extract(): Item = t.read()\npublic fun get(): AnyRef = extract()\n";
            } else {
                x += "public fun get(): AnyRef = t.b\n";
            }
            return x + "public fun isString(o: AnyRef): Boolean = o is String\npublic fun isItem(o: AnyRef): Boolean = o is Item\n";
        };
        for (bool annot : {false, true}) {
            std::string tag = annot ? "A1 explicit" : "A1 inferred";
            // 新空间独立装载第二版应返回 Item
            {
                YkSpace* sp = hosttest::newVmSpace();
                HOST_EXPECT(hosttest::loadVm(sp, "hot", makeHotSrc(annot, true, true)) == YK_OK, tag + " fresh load v2");
                void* val = nullptr;
                uint8_t isStr = 9u;
                uint8_t isItem = 9u;
                HOST_EXPECT(yk_space_call(sp, "hot", "get", &readNoArgSig, nullptr, &val) == YK_OK, tag + " fresh get");
                HOST_EXPECT(yk_space_call(sp, "hot", "isString", &testSig, &val, &isStr) == YK_OK && isStr == 0u, tag + " fresh isString==0");
                HOST_EXPECT(yk_space_call(sp, "hot", "isItem", &testSig, &val, &isItem) == YK_OK && isItem == 1u, tag + " fresh isItem==1");
                HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
            }
            // 同空间直接热替换（含加方法与仅换初值）和 ykdev 均应拒绝且理由一致
            std::string hotReason;
            std::string devReason;
            for (bool addMethod : {true, false}) {
                std::string mtag = tag + (addMethod ? " +method" : " init-only");
                YkSpace* sp = hosttest::newVmSpace();
                std::string v1 = makeHotSrc(annot, false, false);
                std::string v2 = makeHotSrc(annot, true, addMethod);
                HOST_REQUIRE(hosttest::loadVm(sp, "hot", v1) == YK_OK);
                YkStatus hst = hosttest::hotReplace(sp, "hot", v2);
                std::string err = hosttest::lastError(sp);
                if (addMethod) {
                    hotReason = err;
                }
                HOST_EXPECT(hst == YK_ERR_BAD_MODULE, mtag + " direct hot-replace rejected (got " + std::to_string(static_cast<int>(hst)) + "): " + err);
                void* val = nullptr;
                uint8_t isStr = 9u;
                uint8_t isItem = 9u;
                HOST_EXPECT(yk_space_call(sp, "hot", "get", &readNoArgSig, nullptr, &val) == YK_OK, mtag + " old get works");
                HOST_EXPECT(yk_space_call(sp, "hot", "isString", &testSig, &val, &isStr) == YK_OK && isStr == 0u, mtag + " old isString==0");
                HOST_EXPECT(yk_space_call(sp, "hot", "isItem", &testSig, &val, &isItem) == YK_OK && isItem == 1u, mtag + " old isItem==1");
                HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
            }
            {
                YkSpace* sp = hosttest::newVmSpace();
                YkDevSession* dev = yk_dev_session_create(sp, nullptr);
                std::string a = makeHotSrc(annot, false, false);
                std::string b = makeHotSrc(annot, true, true);
                YkSourceFile af{"hot.yk", a.c_str(), a.size()};
                YkSourceFile bf{"hot.yk", b.c_str(), b.size()};
                YkDevModuleSpec spec{};
                spec.module_name = "hot";
                spec.memory_files = &af;
                spec.memory_file_count = 1u;
                HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
                HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
                uint64_t g0 = yk_dev_generation(dev);
                HOST_REQUIRE(yk_dev_set_module_sources(dev, "hot", &bf, 1u) == YK_OK);
                YkDevStatus dst = yk_dev_wait_and_poll(dev, 60000, nullptr);
                devReason = yk_dev_last_error(dev) != nullptr ? yk_dev_last_error(dev) : "";
                HOST_EXPECT(dst == YK_DEV_STATUS_RESTART_REQUIRED && yk_dev_generation(dev) == g0, tag + " ykdev rejected: " + devReason);
                void* val = nullptr;
                uint8_t isItem = 9u;
                HOST_EXPECT(yk_space_call(sp, "hot", "get", &readNoArgSig, nullptr, &val) == YK_OK && yk_space_call(sp, "hot", "isItem", &testSig, &val, &isItem) == YK_OK && isItem == 1u, tag + " ykdev keeps old value");
                yk_dev_session_destroy(dev);
                HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
            }
            HOST_EXPECT(!hotReason.empty() && hotReason == devReason, tag + " direct and ykdev reject reason match: [" + hotReason + "] vs [" + devReason + "]");
            // 同空间失败重装（初始化 panic + GC）
            {
                YkSpace* sp = repSpace(false);
                std::string p1 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class T<A, B>(internal val a: A, internal val b: B) {\n    internal val x" + std::string(annot ? ": A" : "") +
                                 " = a\n}\ninternal val t = T<String, Item>(\"x\", Item(1))\ninternal val boom: Int = panic(\"before\")\n";
                std::string p2 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class T<A, B>(internal val a: A, internal val b: B) {\n    internal val x" + std::string(annot ? ": B" : "") +
                                 " = b\n}\ninternal val t = T<String, Item>(\"x\", Item(1))\npublic fun ok(): Int = 42\n";
                HOST_EXPECT(loadBytes(sp, hosttest::compileVm("zz", p1)) == YK_ERR_PANIC, tag + " failed load v1");
                HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
                YkStatus st = loadBytes(sp, hosttest::compileVm("zz", p2));
                HOST_EXPECT(st == YK_ERR_BAD_MODULE, tag + " failed reload rejected (got " + std::to_string(static_cast<int>(st)) + "): " + hosttest::lastError(sp));
                HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
            }
        }
        // 复核通过 Carrier.t.x 直接读取推断字段（修复前报 invalid HIR）
        {
            const std::string directSrc = "namespace zz\n"
                                          "public class Item(public val id: Int)\n"
                                          "internal class T<A, B>(internal val a: A, internal val b: B) {\n"
                                          "    internal val x = b\n"
                                          "}\n"
                                          "internal class Carrier(internal val t: T<String, Item>)\n"
                                          "internal val c = Carrier(T<String, Item>(\"x\", Item(7)))\n"
                                          "internal fun extract(holder: Carrier): Item = holder.t.x\n"
                                          "public fun get(): AnyRef = extract(c)\n"
                                          "public fun isItem(o: AnyRef): Boolean = o is Item\n"
                                          "public fun isString(o: AnyRef): Boolean = o is String\n";
            YkSourceFile sf{"zz.yk", directSrc.c_str(), directSrc.size()};
            YkCompileModuleOptions mopts{};
            mopts.module_name = "zz";
            mopts.files = &sf;
            mopts.file_count = 1u;
            mopts.mode = YK_COMPILE_BYTECODE;
            mopts.arch = YK_ARCH_X64;
            YkCompileResult* cres = yk_compile_module(&mopts);
            HOST_REQUIRE(cres != nullptr);
            bool compiled = (yk_compile_succeeded(cres) != 0);
            std::string cdiag;
            for (size_t di = 0u; di < yk_compile_diag_count(cres); ++di) {
                const YkDiagnostic* d = yk_compile_diag_at(cres, di);
                if (d != nullptr && d->message != nullptr) {
                    cdiag += d->message;
                    cdiag += "; ";
                }
            }
            HOST_EXPECT(compiled, "V01 A1 Carrier.t.x direct read compiles: " + cdiag);
            if (compiled) {
                size_t bsz = 0u;
                const uint8_t* bptr = yk_compile_output_bytes(cres, &bsz);
                YkSpace* sp = hosttest::newVmSpace();
                YkStatus lst = yk_space_load_module(sp, bptr, bsz, nullptr, 0u);
                HOST_EXPECT(lst == YK_OK, "V01 A1 Carrier.t.x direct read loads: " + hosttest::lastError(sp));
                if (lst == YK_OK) {
                    void* val = nullptr;
                    uint8_t isItem = 9u;
                    uint8_t isStr = 9u;
                    HOST_EXPECT(yk_space_call(sp, "zz", "get", &readNoArgSig, nullptr, &val) == YK_OK, "V01 A1 Carrier.t.x get");
                    HOST_EXPECT(yk_space_call(sp, "zz", "isItem", &testSig, &val, &isItem) == YK_OK && isItem == 1u, "V01 A1 Carrier.t.x isItem==1");
                    HOST_EXPECT(yk_space_call(sp, "zz", "isString", &testSig, &val, &isStr) == YK_OK && isStr == 0u, "V01 A1 Carrier.t.x isString==0");
                }
                HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
            }
            yk_compile_result_destroy(cres);
        }
        // 正例：推断 val x = a 与显式 val x: A = a 等价，且允许同声明多实例共存与仅改方法体
        {
            const std::string v1 = "namespace zz\n"
                                   "public class Item(public val id: Int)\n"
                                   "internal class T<A, B>(internal val a: A, internal val b: B) {\n"
                                   "    internal val x = a\n"
                                   "    internal fun tag(): Int = 1\n"
                                   "}\n"
                                   "internal val t1 = T<String, Item>(\"x\", Item(1))\n"
                                   "internal val t2 = T<Item, String>(Item(2), \"y\")\n"
                                   "public fun readTag(): Int = t1.tag() + t2.tag()\n";
            const std::string v2 = "namespace zz\n"
                                   "public class Item(public val id: Int)\n"
                                   "internal class T<A, B>(internal val a: A, internal val b: B) {\n"
                                   "    internal val x: A = a\n"
                                   "    internal fun tag(): Int = 5\n"
                                   "}\n"
                                   "internal val t1 = T<String, Item>(\"x\", Item(1))\n"
                                   "internal val t2 = T<Item, String>(Item(2), \"y\")\n"
                                   "public fun readTag(): Int = t1.tag() + t2.tag()\n";
            YkSpace* sp = hosttest::newVmSpace();
            HOST_EXPECT(hosttest::loadVm(sp, "zz", v1) == YK_OK, "V01 A1 positive multi-instance v1: " + hosttest::lastError(sp));
            HOST_EXPECT(hosttest::callInt(sp, "zz", "readTag") == 2, "V01 A1 positive initial tag");
            HOST_EXPECT(hosttest::hotReplace(sp, "zz", v2) == YK_OK, "V01 A1 inferred==explicit and method body change allowed: " + hosttest::lastError(sp));
            HOST_EXPECT(hosttest::callInt(sp, "zz", "readTag") == 10, "V01 A1 positive updated tag");
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }

    // A2：因分派拆出的泛型实例含推断字段 val z = 2 时，改变另一字段 xs: List<String> -> List<Item> 必须在 VM、AOT 文件/字节与跨模式下拒绝
    {
        auto makeSplitSrc = [](bool newer, bool withPanic, bool explicitZ) {
            std::string listElem = newer ? "Item" : "String";
            std::string listVal = newer ? "Item(3)" : "\"a\"";
            std::string zDecl = explicitZ ? "    internal val z: Int = 2\n" : "    internal val z = 2\n";
            std::string s = "namespace zz\n"
                            "public class Item(public val n: Int)\n"
                            "internal fun kind(x: String): Int = 1\n"
                            "internal fun kind(x: AnyRef): Int = 2\n"
                            "internal class Split<T : AnyRef>(internal val v: T, internal val xs: List<" +
                            listElem + ">) {\n" + zDecl +
                            "    internal fun select(): Int = kind(v)\n"
                            "}\n"
                            "internal class Carrier(internal val t: Split<String>)\n"
                            "internal val force = Split<String>(\"x\", listOf(" +
                            listVal + ")).select()\n";
            if (withPanic) {
                s += "@Native(\"zz.save\")\ninternal fun keep(o: AnyRef)\n"
                     "internal val saved = keep(Carrier(Split<String>(\"x\", listOf(\"abc\"))))\n"
                     "internal val stop: Int = panic(\"no\")\n";
            } else {
                s += "internal fun extract(c: Carrier): Item = c.t.xs[0]\n"
                     "public fun observed(o: AnyRef): AnyRef = extract(o as Carrier)\n"
                     "public fun isItem(o: AnyRef): Boolean = o is Item\n"
                     "public fun isString(o: AnyRef): Boolean = o is String\n";
            }
            return s;
        };
        auto b1 = hosttest::buildModuleFiles("v01_split1", "zz", makeSplitSrc(false, true, false));
        auto b2 = hosttest::buildModuleFiles("v01_split2", "zz", makeSplitSrc(true, false, false));
        auto overloadExp = hosttest::compileVm("zz", makeSplitSrc(false, true, true));
        auto b2Exp = hosttest::compileVm("zz", makeSplitSrc(true, false, true));
        enum class LoadMode {
            Vm,
            AotFile,
            AotBytes
        };
        for (bool dropAndGc : {false, true}) {
            for (LoadMode m1 : {LoadMode::Vm, LoadMode::AotFile, LoadMode::AotBytes}) {
                for (LoadMode m2 : {LoadMode::Vm, LoadMode::AotFile, LoadMode::AotBytes}) {
                    if (dropAndGc && m1 != m2) {
                        continue;
                    }
                    std::string tag = std::string("V01 A2 split drop=") + (dropAndGc ? "1" : "0") + " m1=" + std::to_string(static_cast<int>(m1)) + " m2=" + std::to_string(static_cast<int>(m2));
                    YkSpace* sp = (m1 == LoadMode::Vm && m2 == LoadMode::Vm) ? hosttest::newVmSpace() : hosttest::newAotSpace();
                    HOST_REQUIRE(yk_space_bind_native(sp, "zz.save", nativeSave, &saveSig) == YK_OK);
                    g_saved.clear();
                    auto loadOne = [&](const hosttest::BuiltModule& bm, LoadMode m) {
                        if (m == LoadMode::Vm) {
                            return yk_space_load_module_file(sp, bm.ykb.string().c_str(), nullptr, 0u);
                        }
                        if (m == LoadMode::AotFile) {
                            return yk_space_load_module_file(sp, bm.ykn.string().c_str(), nullptr, 0u);
                        }
                        auto raw = hosttest::readBytes(bm.ykn);
                        return yk_space_load_module(sp, raw.data(), raw.size(), nullptr, 0u);
                    };
                    HOST_EXPECT(loadOne(b1, m1) == YK_ERR_PANIC && g_saved.size() == 1u, tag + " first load panics");
                    if (dropAndGc) {
                        releaseAll(sp);
                    } else {
                        HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
                    }
                    YkStatus st = loadOne(b2, m2);
                    HOST_EXPECT(st == YK_ERR_BAD_MODULE, tag + " incompatible split reload rejected (got " + std::to_string(static_cast<int>(st)) + "): " + hosttest::lastError(sp));
                    if (!dropAndGc && !g_saved.empty()) {
                        void* out = nullptr;
                        HOST_EXPECT(yk_space_call(sp, "zz", "observed", &readOneArgSig, &g_saved[0], &out) != YK_OK, tag + " rejected module not callable");
                    }
                    releaseAll(sp);
                    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
                }
            }
        }
        // 显式标注 z: Int 与推断 z 应给出一致拒绝，且同版本重试与 Split<String> / Split<Item> 共存均应通过
        {
            YkSpace* sp = hosttest::newVmSpace();
            HOST_REQUIRE(yk_space_bind_native(sp, "zz.save", nativeSave, &saveSig) == YK_OK);
            g_saved.clear();
            HOST_EXPECT(loadBytes(sp, overloadExp) == YK_ERR_PANIC, "V01 A2 explicit z first load panics");
            releaseAll(sp);
            HOST_EXPECT(loadBytes(sp, b2Exp) == YK_ERR_BAD_MODULE, "V01 A2 explicit z reload rejected");
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        {
            const std::string sameMulti = "namespace zz\n"
                                          "public class Item(public val n: Int)\n"
                                          "internal fun kind(x: String): Int = 1\n"
                                          "internal fun kind(x: AnyRef): Int = 2\n"
                                          "internal class Split<T : AnyRef>(internal val v: T, internal val xs: List<String>) {\n"
                                          "    internal val z = 2\n"
                                          "    internal fun select(): Int = kind(v)\n"
                                          "}\n"
                                          "internal val a = Split<String>(\"x\", listOf(\"a\"))\n"
                                          "internal val b = Split<Item>(Item(1), listOf(\"b\"))\n"
                                          "public fun ok(): Int = a.select() + b.select() + a.z\n";
            YkSpace* sp = hosttest::newVmSpace();
            HOST_EXPECT(hosttest::loadVm(sp, "zz", sameMulti) == YK_OK && hosttest::callInt(sp, "zz", "ok") == 5, "V01 A2 positive Split<String> and Split<Item> coexist: " + hosttest::lastError(sp));
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }

    // A3：深层类型别名链（1 层与 34 层及 40 层）不得被共同占位符 <depth> 掩盖；等价别名重构应通过
    {
        auto makeAliasSrc = [](int depth, const std::string& elemType, bool isSecond, bool extraAliasLayer) {
            int count = depth + (extraAliasLayer ? 1 : 0);
            std::string s = "namespace zz\ninternal class Item(internal val id: Int)\ninternal typealias A0 = List<" + elemType + ">\n";
            for (int i = 1; i < count; ++i) {
                s += "internal typealias A" + std::to_string(i) + " = A" + std::to_string(i - 1) + "\n";
            }
            s += "internal class T<X>(internal val xs: A" + std::to_string(count - 1) + ")\ninternal class Hold(internal val a: T<String>)\n";
            s += isSecond ? "public fun ok(): Int = 42\n" : "internal val boom: Int = panic(\"before\")\n";
            return s;
        };
        for (int depth : {1, 34, 40}) {
            std::string tag = "V01 A3 alias depth=" + std::to_string(depth);
            YkSpace* sp = repSpace(false);
            HOST_EXPECT(loadBytes(sp, hosttest::compileVm("zz", makeAliasSrc(depth, "String", false, false))) == YK_ERR_PANIC, tag + " first load panics");
            HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
            YkStatus st = loadBytes(sp, hosttest::compileVm("zz", makeAliasSrc(depth, "Item", true, false)));
            HOST_EXPECT(st == YK_ERR_BAD_MODULE, tag + " alias change rejected (got " + std::to_string(static_cast<int>(st)) + "): " + hosttest::lastError(sp));
            // 正例：增加等价别名层但底层仍为 List<String> 应允许重装
            YkStatus stOk = loadBytes(sp, hosttest::compileVm("zz", makeAliasSrc(depth, "String", true, true)));
            HOST_EXPECT(stOk == YK_OK, tag + " equivalent deeper alias allowed: " + hosttest::lastError(sp));
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        // 循环别名必须明确编译报错
        {
            const std::string cyc = "namespace zz\ninternal typealias C0 = C1\ninternal typealias C1 = C0\ninternal class T<X>(internal val xs: C0)\ninternal val hold = T<Int>(panic(\"x\"))\n";
            YkSourceFile sf{"cyc.yk", cyc.c_str(), cyc.size()};
            YkCompileModuleOptions mopts{};
            mopts.module_name = "zz";
            mopts.files = &sf;
            mopts.file_count = 1u;
            mopts.mode = YK_COMPILE_BYTECODE;
            mopts.arch = YK_ARCH_X64;
            YkCompileResult* res = yk_compile_module(&mopts);
            HOST_REQUIRE(res != nullptr);
            HOST_EXPECT(!yk_compile_succeeded(res), "V01 A3 cyclic typealias fails compilation");
            std::string allDiags;
            for (size_t di = 0u; di < yk_compile_diag_count(res); ++di) {
                const YkDiagnostic* d = yk_compile_diag_at(res, di);
                if (d != nullptr && d->message != nullptr) {
                    allDiags += d->message;
                    allDiags += "\n";
                }
            }
            HOST_EXPECT(allDiags.find("cyclic") != std::string::npos, "V01 A3 cyclic typealias diagnostic: " + allDiags);
            yk_compile_result_destroy(res);
        }
    }
}

/* W01：全特化泛型声明内固定写出的引用实参不得被擦除（含字段、嵌套值类型、枚举载荷、接口、函数类型、可空性、别名及跨模式失败重装） */
void runSpecializedFixedRefArgs() {
    const std::string prefix = "namespace zz\npublic class Item(public val n: Int)\n";
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
    const YkHostFuncSig readSig{0u, 1u, &anyT, "AnyRef"};
    const YkHostFuncSig testSig{0u, 1u, &anyT, "Boolean"};

    // 1. 六审原反例：class Split<T>(val v: T, val xs: List<String>) + class Carrier(val t: Split<Int>)，覆盖 VM / AOT 文件 / AOT 字节 / 跨模式 × 保活 / 解根 GC
    const std::string v1Src = prefix + "internal class Split<T>(internal val v: T, internal val xs: List<String>)\n"
                                       "internal class Carrier(internal val t: Split<Int>)\n"
                                       "@Native(\"zz.save\")\ninternal fun keep(o: AnyRef)\n"
                                       "@Native(\"zz.tick\")\ninternal fun tick(): Int\n"
                                       "internal val started = tick()\n"
                                       "internal val saved = keep(Carrier(Split<Int>(1, listOf(\"abc\"))))\n"
                                       "internal val stop: Int = panic(\"no\")\n";
    const std::string v2BadSrc = prefix + "internal class Split<T>(internal val v: T, internal val xs: List<Item>)\n"
                                          "internal class Carrier(internal val t: Split<Int>)\n"
                                          "@Native(\"zz.tick\")\ninternal fun tick(): Int\n"
                                          "internal val started = tick()\n"
                                          "internal fun extract(c: Carrier): Item = c.t.xs[0]\n"
                                          "public fun observed(o: AnyRef): AnyRef = extract(o as Carrier)\n"
                                          "public fun isItem(o: AnyRef): Boolean = o is Item\n"
                                          "public fun isString(o: AnyRef): Boolean = o is String\n";
    const std::string v2SameSrc = prefix + "internal class Split<T>(internal val v: T, internal val xs: List<String>)\n"
                                           "internal class Carrier(internal val t: Split<Int>)\n"
                                           "@Native(\"zz.tick\")\ninternal fun tick(): Int\n"
                                           "internal val started = tick()\n"
                                           "internal fun extract(c: Carrier): String = c.t.xs[0]\n"
                                           "public fun observed(o: AnyRef): AnyRef = extract(o as Carrier)\n"
                                           "public fun isItem(o: AnyRef): Boolean = o is Item\n"
                                           "public fun isString(o: AnyRef): Boolean = o is String\n";
    hosttest::BuiltModule b1 = hosttest::buildModuleFiles("fixture_w01_v1", "zz", v1Src);
    hosttest::BuiltModule b2Bad = hosttest::buildModuleFiles("fixture_w01_v2_bad", "zz", v2BadSrc);
    hosttest::BuiltModule b2Same = hosttest::buildModuleFiles("fixture_w01_v2_same", "zz", v2SameSrc);

    enum class Mode {
        Vm,
        AotFile,
        AotBytes,
        AotFailVmReload,
        VmFailAotReload
    };
    for (Mode m : {Mode::Vm, Mode::AotFile, Mode::AotBytes, Mode::AotFailVmReload, Mode::VmFailAotReload}) {
        for (bool releaseGc : {false, true}) {
            std::string label = "W01 specialized fixed ref mode=" + std::to_string(static_cast<int>(m)) + (releaseGc ? " gc" : " kept");
            bool firstAotFile = (m == Mode::AotFile || m == Mode::AotFailVmReload);
            bool firstAotBytes = (m == Mode::AotBytes);
            bool nextAotFile = (m == Mode::AotFile || m == Mode::VmFailAotReload);
            bool nextAotBytes = (m == Mode::AotBytes);
            YkSpace* sp = (firstAotFile || firstAotBytes || nextAotFile || nextAotBytes) ? hosttest::newAotSpace() : hosttest::newVmSpace();
            g_ticks = 0;
            g_saved.clear();
            HOST_REQUIRE(yk_space_bind_native(sp, "zz.save", nativeSave, &saveSig) == YK_OK);
            HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
            auto loadOne = [&](const hosttest::BuiltModule& bm, bool useFile, bool useBytes) -> YkStatus {
                if (useFile) {
                    return yk_space_load_module_file(sp, bm.ykn.string().c_str(), nullptr, 0u);
                }
                if (useBytes) {
                    return loadBytes(sp, hosttest::readBytes(bm.ykn));
                }
                return loadBytes(sp, hosttest::readBytes(bm.ykb));
            };
            HOST_EXPECT(loadOne(b1, firstAotFile, firstAotBytes) == YK_ERR_PANIC && g_ticks == 1 && g_saved.size() == 1u, label + " first init fails");
            if (releaseGc) {
                releaseAll(sp);
            }
            YkStatus badSt = loadOne(b2Bad, nextAotFile, nextAotBytes);
            HOST_EXPECT(badSt == YK_ERR_BAD_MODULE && g_ticks == 1, label + " List<String>->List<Item> rejected before init (st=" + std::to_string(static_cast<int>(badSt)) + "): " + hosttest::lastError(sp));
            HOST_EXPECT(hosttest::lastError(sp).find("Split") != std::string::npos && hosttest::lastError(sp).find("representation") != std::string::npos, label + " diagnostic names Split: " + hosttest::lastError(sp));
            YkStatus okSt = loadOne(b2Same, nextAotFile, nextAotBytes);
            HOST_EXPECT(okSt == YK_OK && g_ticks == 2, label + " same List<String> reloads: " + hosttest::lastError(sp));
            if (!releaseGc && g_saved.size() == 1u) {
                void* val = nullptr;
                uint8_t isItem = 9u;
                uint8_t isStr = 9u;
                HOST_EXPECT(yk_space_call(sp, "zz", "observed", &readSig, &g_saved[0], &val) == YK_OK, label + " read old value");
                HOST_EXPECT(yk_space_call(sp, "zz", "isItem", &testSig, &val, &isItem) == YK_OK && isItem == 0u, label + " old element not Item");
                HOST_EXPECT(yk_space_call(sp, "zz", "isString", &testSig, &val, &isStr) == YK_OK && isStr == 1u, label + " old element stays String");
            }
            releaseAll(sp);
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }
    // 新空间可直接装载 List<Item> 并读出 Item
    {
        YkSpace* fresh = hosttest::newVmSpace();
        g_ticks = 0;
        HOST_REQUIRE(yk_space_bind_native(fresh, "zz.tick", nativeTick, &tickSig) == YK_OK);
        const std::string freshSrc = v2BadSrc + "internal val c = Carrier(Split<Int>(1, listOf(Item(9))))\npublic fun readFresh(): AnyRef = observed(c)\n";
        HOST_EXPECT(loadBytes(fresh, hosttest::compileVm("zz", freshSrc)) == YK_OK && g_ticks == 1, "W01 fresh space loads List<Item>");
        const YkHostFuncSig readFreshSig{0u, 0u, nullptr, "AnyRef"};
        void* val = nullptr;
        uint8_t isItem = 9u;
        HOST_EXPECT(yk_space_call(fresh, "zz", "readFresh", &readFreshSig, nullptr, &val) == YK_OK && yk_space_call(fresh, "zz", "isItem", &testSig, &val, &isItem) == YK_OK && isItem == 1u, "W01 fresh reads Item");
        HOST_REQUIRE(yk_space_destroy(fresh) == YK_OK);
    }

    // 2. 全特化泛型各种组合中的固定引用泛型实参（值结构体嵌套、枚举载荷、接口父类型/方法、函数类型、InlineArray、可空、别名）
    auto expectPairReject = [&](const std::string& label, const std::string& d1, const std::string& d2, const char* expectedName) {
        YkSpace* sp = hosttest::newVmSpace();
        g_ticks = 0;
        HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
        std::string s1 = prefix + "@Native(\"zz.tick\")\ninternal fun tick(): Int\ninternal val started = tick()\n" + d1 + "\ninternal val boom: Int = panic(\"fail\")\n";
        std::string s2 = prefix + "@Native(\"zz.tick\")\ninternal fun tick(): Int\ninternal val started = tick()\n" + d2 + "\npublic fun ok(): Int = 1\n";
        HOST_EXPECT(loadBytes(sp, hosttest::compileVm("zz", s1)) == YK_ERR_PANIC && g_ticks == 1, "W01 " + label + " first init fails");
        HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
        YkStatus st = loadBytes(sp, hosttest::compileVm("zz", s2));
        HOST_EXPECT(st == YK_ERR_BAD_MODULE && g_ticks == 1, "W01 " + label + " rejected before init (st=" + std::to_string(static_cast<int>(st)) + "): " + hosttest::lastError(sp));
        std::string err = hosttest::lastError(sp);
        HOST_EXPECT(err.find("representation") != std::string::npos && (err.find(expectedName) != std::string::npos || err.find("Holder") != std::string::npos), "W01 " + label + " names type: " + err);
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    };
    expectPairReject("specialized value struct fixed Pair<Int, List<String>>", "internal struct Wrap<T>(internal val v: T, internal val p: Pair<Int, List<String>>)\ninternal class Holder(internal val w: Wrap<Int>)",
                     "internal struct Wrap<T>(internal val v: T, internal val p: Pair<Int, List<Item>>)\ninternal class Holder(internal val w: Wrap<Int>)", "Wrap");
    expectPairReject("specialized enum payload fixed List<String>", "internal enum Payload<T> { Empty, Data(v: T, xs: List<String>) }\ninternal class Holder(internal val p: Payload<Int>)",
                     "internal enum Payload<T> { Empty, Data(v: T, xs: List<Item>) }\ninternal class Holder(internal val p: Payload<Int>)", "Payload");
    expectPairReject("specialized super interface fixed List<String>",
                     "internal interface Base { internal fun tag(): Int }\ninternal interface IF<T> : Base { internal fun get(): List<String> }\ninternal class Holder(internal val i: IF<Int>)",
                     "internal interface Base { internal fun tag(): Int }\ninternal interface IF<T> : Base { internal fun get(): List<Item> }\ninternal class Holder(internal val i: IF<Int>)", "IF");
    expectPairReject("specialized func field fixed (List<String>)->Unit", "internal class FnHold<T>(internal val v: T, internal val f: (List<String>) -> Unit)\ninternal class Holder(internal val h: FnHold<Int>)",
                     "internal class FnHold<T>(internal val v: T, internal val f: (List<Item>) -> Unit)\ninternal class Holder(internal val h: FnHold<Int>)", "FnHold");
    expectPairReject("specialized InlineArray fixed List<String>", "internal class ArrHold<T>(internal val v: T, internal val a: InlineArray<List<String>, 2>)\ninternal class Holder(internal val h: ArrHold<Int>)",
                     "internal class ArrHold<T>(internal val v: T, internal val a: InlineArray<List<Item>, 2>)\ninternal class Holder(internal val h: ArrHold<Int>)", "ArrHold");
    expectPairReject("specialized nullable fixed List<String>?", "internal class OptHold<T>(internal val v: T, internal val xs: List<String>?)\ninternal class Holder(internal val h: OptHold<Int>)",
                     "internal class OptHold<T>(internal val v: T, internal val xs: List<Item>?)\ninternal class Holder(internal val h: OptHold<Int>)", "OptHold");
    expectPairReject("specialized typealias fixed List<String>", "internal typealias Strs = List<String>\ninternal class AliasHold<T>(internal val v: T, internal val xs: Strs)\ninternal class Holder(internal val h: AliasHold<Int>)",
                     "internal typealias Strs = List<Item>\ninternal class AliasHold<T>(internal val v: T, internal val xs: Strs)\ninternal class Holder(internal val h: AliasHold<Int>)", "AliasHold");
    expectPairReject("shared generic with nested fixed List<String>", "internal class Split<T>(internal val v: T, internal val xs: List<String>)\ninternal class Holder(internal val s: Split<String>)",
                     "internal class Split<T>(internal val v: T, internal val xs: List<Item>)\ninternal class Holder(internal val s: Split<String>)", "Split");
    expectPairReject("value generic arg containing fixed List<String>", "internal class Seq<E>(internal val e: E, internal val fixed: List<String>)\ninternal class Holder(internal val s: Seq<Pair<Int, String>>)",
                     "internal class Seq<E>(internal val e: E, internal val fixed: List<Item>)\ninternal class Holder(internal val s: Seq<Pair<Int, String>>)", "Seq");
    // 正例：含嵌套引用泛型实参的值泛型参数（Pair<Int, String> / Pair<Int, Item>）仍可在同一泛型声明下合法共存
    {
        YkSpace* sp = hosttest::newVmSpace();
        g_ticks = 0;
        HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
        const std::string coexistSrc = prefix + "@Native(\"zz.tick\")\ninternal fun tick(): Int\ninternal val started = tick()\n"
                                                "internal class Seq<E>(internal val e: E, internal val fixed: List<String>)\n"
                                                "internal val s1 = Seq<Pair<Int, String>>(Pair(1, \"a\"), listOf(\"k\"))\n"
                                                "internal val s2 = Seq<Pair<Int, Item>>(Pair(2, Item(3)), listOf(\"k\"))\n"
                                                "public fun ok(): Int = s1.e.first + s2.e.first\n";
        HOST_EXPECT(loadBytes(sp, hosttest::compileVm("zz", coexistSrc)) == YK_OK && hosttest::callInt(sp, "zz", "ok") == 3, "W01 Seq<Pair<Int, String>> and Seq<Pair<Int, Item>> coexist: " + hosttest::lastError(sp));
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    // 正例：全特化 Split<Int> 兼容方法体更新在失败重装后仍允许
    {
        YkSpace* sp = hosttest::newVmSpace();
        g_ticks = 0;
        HOST_REQUIRE(yk_space_bind_native(sp, "zz.save", nativeSave, &saveSig) == YK_OK);
        HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
        const std::string okMethod = prefix + "internal class Split<T>(internal val v: T, internal val xs: List<String>) {\n    internal fun count(): Int = xs.size + 10\n}\n"
                                              "internal class Carrier(internal val t: Split<Int>)\n"
                                              "@Native(\"zz.tick\")\ninternal fun tick(): Int\ninternal val started = tick()\n"
                                              "public fun ok(): Int = Carrier(Split<Int>(1, listOf(\"a\"))).t.count()\n";
        HOST_EXPECT(loadBytes(sp, hosttest::readBytes(b1.ykb)) == YK_ERR_PANIC, "W01 method retry first fail");
        HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
        HOST_EXPECT(loadBytes(sp, hosttest::compileVm("zz", okMethod)) == YK_OK && hosttest::callInt(sp, "zz", "ok") == 11, "W01 method-body change allowed: " + hosttest::lastError(sp));
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

/* X01：重载推断字段在正式类型检查阶段保留实例依赖证据（覆盖四重载隔离、extract、双实例换序、七审双依赖、兼容改体及 VM/AOT/跨模式失败重装与 ykdev） */
void runOverloadInferredFieldMatrix() {
    const std::string baseOverloads = "internal class Item(internal val id: Int)\n"
                                      "internal fun pick(x: String): String = x\n"
                                      "internal fun pick(x: AnyRef): Item = Item(9)\n"
                                      "internal fun other(x: String): Item = Item(5)\n"
                                      "internal fun other(x: AnyRef): Item = Item(9)\n";
    const std::string bothOverloads = baseOverloads + "internal fun other(x: Item): String = \"item\"\n";
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
    const YkHostFuncSig readSig{0u, 1u, &anyT, "AnyRef"};
    const YkHostFuncSig testSig{0u, 1u, &anyT, "Boolean"};

    // 1. 直接热替换与 ykdev：覆盖原始 isolated、显式 extract、双实例换序、双依赖 both 与兼容正例
    auto runHotCase = [&](const std::string& label, const std::string& overloads, bool addExtract, bool bothInsts, bool itemFirst, bool compatSameType) {
        auto makeSrc = [&](bool newer) {
            std::string body = "namespace zz\n" + overloads + "internal class T<A: AnyRef>(internal val a: A) {\n";
            if (compatSameType) {
                body += newer ? "    internal val x = pick(a)\n    internal fun tag(): Int = 7\n" : "    internal val x = pick(a)\n    internal fun tag(): Int = 1\n";
            } else {
                body += newer ? "    internal val x = other(a)\n" : "    internal val x = pick(a)\n";
            }
            body += "}\n";
            if (bothInsts) {
                if (itemFirst) {
                    body += "internal val ti = T<Item>(Item(1))\ninternal val t = T<String>(\"x\")\n";
                } else {
                    body += "internal val t = T<String>(\"x\")\ninternal val ti = T<Item>(Item(1))\n";
                }
            } else {
                body += "internal val t = T<String>(\"x\")\n";
            }
            if (addExtract && newer) {
                body += "internal fun extract(): Item = t.x\n";
            }
            body += "@Native(\"zz.tick\")\ninternal fun tick(): Int\n";
            if (newer && !compatSameType) {
                body += "internal val neverRun = tick()\n";
            }
            if (compatSameType) {
                body += "public fun probe(): Int = t.tag()\n";
            } else {
                body += "public fun probe(): Int = if ((t.x as AnyRef) is String) 99 else 2\n";
            }
            return body;
        };
        std::string v1 = makeSrc(false);
        std::string v2 = makeSrc(true);
        std::string vmReason;
        std::string devReason;
        for (bool viaDev : {false, true}) {
            YkSpace* sp = hosttest::newVmSpace();
            g_ticks = 0;
            HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
            YkDevSession* dev = nullptr;
            if (viaDev) {
                YkDevSessionOptions opts{};
                opts.enable_file_watcher = 0;
                dev = yk_dev_session_create(sp, &opts);
                HOST_REQUIRE(dev != nullptr);
                YkSourceFile sf1{"zz.yk", v1.data(), v1.size()};
                YkDevModuleSpec spec{};
                spec.module_name = "zz";
                spec.memory_files = &sf1;
                spec.memory_file_count = 1u;
                HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
                HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
                uint64_t g0 = yk_dev_generation(dev);
                int32_t beforeVal = hosttest::callInt(sp, "zz", "probe");
                HOST_EXPECT(beforeVal == (compatSameType ? 1 : 99), label + " dev before");
                g_ticks = 0;
                YkSourceFile sf2{"zz.yk", v2.data(), v2.size()};
                HOST_REQUIRE(yk_dev_set_module_sources(dev, "zz", &sf2, 1u) == YK_OK);
                const YkDevEvent* ev = nullptr;
                YkDevStatus dst = yk_dev_wait_and_poll(dev, 60000u, &ev);
                devReason = (ev != nullptr && ev->message != nullptr) ? std::string(ev->message) : std::string();
                if (compatSameType) {
                    HOST_EXPECT(dst == YK_DEV_STATUS_APPLIED && yk_dev_generation(dev) == g0 + 1u, label + " dev compat allowed: " + devReason);
                    HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 7, label + " dev compat updated");
                } else {
                    HOST_EXPECT(dst == YK_DEV_STATUS_RESTART_REQUIRED && yk_dev_generation(dev) == g0 && g_ticks == 0, label + " dev rejected before init: " + devReason);
                    HOST_EXPECT(devReason.find("T<*>") != std::string::npos || devReason.find("rep-inst:zz.T<String>") != std::string::npos, label + " dev names T<*> or rep-inst:zz.T<String>: " + devReason);
                    HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 99, label + " dev old version intact");
                }
                yk_dev_session_destroy(dev);
            } else {
                HOST_REQUIRE(hosttest::loadVm(sp, "zz", v1) == YK_OK);
                int32_t beforeVal = hosttest::callInt(sp, "zz", "probe");
                HOST_EXPECT(beforeVal == (compatSameType ? 1 : 99), label + " vm before");
                g_ticks = 0;
                YkStatus st = hosttest::hotReplace(sp, "zz", v2);
                vmReason = hosttest::lastError(sp);
                if (compatSameType) {
                    HOST_EXPECT(st == YK_OK, label + " vm compat allowed: " + vmReason);
                    HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 7, label + " vm compat updated");
                } else {
                    HOST_EXPECT(st == YK_ERR_BAD_MODULE && g_ticks == 0, label + " vm rejected before init: " + vmReason);
                    HOST_EXPECT(vmReason.find("T<*>") != std::string::npos || vmReason.find("rep-inst:zz.T<String>") != std::string::npos, label + " vm names T<*> or rep-inst:zz.T<String>: " + vmReason);
                    HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 99, label + " vm old version intact");
                }
            }
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        if (!compatSameType) {
            HOST_EXPECT(!devReason.empty() && vmReason.find(devReason) != std::string::npos, label + " vm/dev parity: vm=[" + vmReason + "] dev=[" + devReason + "]");
        }
    };
    runHotCase("X01 isolated", baseOverloads, false, false, false, false);
    runHotCase("X01 typedpick extract", baseOverloads, true, false, false, false);
    runHotCase("X01 twopick str-first", baseOverloads, false, true, false, false);
    runHotCase("X01 twopick item-first", baseOverloads, false, true, true, false);
    runHotCase("X01 dual-dep both", bothOverloads, false, false, false, false);
    runHotCase("X01 compat body change", baseOverloads, false, true, false, true);

    // 2. 失败重装矩阵：VM / AOT 文件 / AOT 字节 / 跨模式 × 保活 / 解根 GC，另含双依赖重装显式校验 rep-inst:zz.T<String>
    auto makeReloadV1 = [](const std::string& overloads) {
        return "namespace zz\npublic class Item(public val n: Int)\n" + overloads +
               "internal class T<A: AnyRef>(internal val a: A) {\n    internal val x = pick(a)\n}\n"
               "internal class Carrier(internal val t: T<String>)\n"
               "@Native(\"zz.save\")\ninternal fun keep(o: AnyRef)\n"
               "@Native(\"zz.tick\")\ninternal fun tick(): Int\n"
               "internal val started = tick()\n"
               "internal val saved = keep(Carrier(T<String>(\"x\")))\n"
               "internal val stop: Int = panic(\"no\")\n";
    };
    auto makeReloadV2 = [](const std::string& overloads, bool compatSame) {
        return "namespace zz\npublic class Item(public val n: Int)\n" + overloads + "internal class T<A: AnyRef>(internal val a: A) {\n    internal val x = " + std::string(compatSame ? "pick" : "other") +
               "(a)\n}\n"
               "internal class Carrier(internal val t: T<String>)\n"
               "@Native(\"zz.tick\")\ninternal fun tick(): Int\n"
               "internal val started = tick()\n" +
               std::string(compatSame ? "internal fun extract(c: Carrier): String = c.t.x\n" : "internal fun extract(c: Carrier): Item = c.t.x\n") +
               "public fun observed(o: AnyRef): AnyRef = extract(o as Carrier)\n"
               "public fun isItem(o: AnyRef): Boolean = o is Item\n"
               "public fun isString(o: AnyRef): Boolean = o is String\n";
    };
    const std::string pubBaseOverloads = "internal fun pick(x: String): String = x\n"
                                         "internal fun pick(x: AnyRef): Item = Item(9)\n"
                                         "internal fun other(x: String): Item = Item(5)\n"
                                         "internal fun other(x: AnyRef): Item = Item(9)\n";
    const std::string pubBothOverloads = pubBaseOverloads + "internal fun other(x: Item): String = \"item\"\n";
    hosttest::BuiltModule b1 = hosttest::buildModuleFiles("fixture_x01_v1", "zz", makeReloadV1(pubBaseOverloads));
    hosttest::BuiltModule b2Bad = hosttest::buildModuleFiles("fixture_x01_v2_bad", "zz", makeReloadV2(pubBaseOverloads, false));
    hosttest::BuiltModule b2Same = hosttest::buildModuleFiles("fixture_x01_v2_same", "zz", makeReloadV2(pubBaseOverloads, true));
    enum class Mode {
        Vm,
        AotFile,
        AotBytes,
        AotFailVmReload,
        VmFailAotReload
    };
    for (Mode m : {Mode::Vm, Mode::AotFile, Mode::AotBytes, Mode::AotFailVmReload, Mode::VmFailAotReload}) {
        for (bool releaseGc : {false, true}) {
            std::string label = "X01 reload mode=" + std::to_string(static_cast<int>(m)) + (releaseGc ? " gc" : " kept");
            bool firstAotFile = (m == Mode::AotFile || m == Mode::AotFailVmReload);
            bool firstAotBytes = (m == Mode::AotBytes);
            bool nextAotFile = (m == Mode::AotFile || m == Mode::VmFailAotReload);
            bool nextAotBytes = (m == Mode::AotBytes);
            YkSpace* sp = (firstAotFile || firstAotBytes || nextAotFile || nextAotBytes) ? hosttest::newAotSpace() : hosttest::newVmSpace();
            g_ticks = 0;
            g_saved.clear();
            HOST_REQUIRE(yk_space_bind_native(sp, "zz.save", nativeSave, &saveSig) == YK_OK);
            HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
            auto loadOne = [&](const hosttest::BuiltModule& bm, bool useFile, bool useBytes) -> YkStatus {
                if (useFile) {
                    return yk_space_load_module_file(sp, bm.ykn.string().c_str(), nullptr, 0u);
                }
                if (useBytes) {
                    return loadBytes(sp, hosttest::readBytes(bm.ykn));
                }
                return loadBytes(sp, hosttest::readBytes(bm.ykb));
            };
            HOST_EXPECT(loadOne(b1, firstAotFile, firstAotBytes) == YK_ERR_PANIC && g_ticks == 1 && g_saved.size() == 1u, label + " first load panics");
            if (releaseGc) {
                releaseAll(sp);
            }
            YkStatus badSt = loadOne(b2Bad, nextAotFile, nextAotBytes);
            std::string badErr = hosttest::lastError(sp);
            HOST_EXPECT(badSt == YK_ERR_BAD_MODULE && g_ticks == 1, label + " incompatible reload rejected before init: " + badErr);
            HOST_EXPECT(badErr.find("rep-inst:zz.T<String>") != std::string::npos || badErr.find("zz.T$String") != std::string::npos, label + " names zz.T$String or rep-inst:zz.T<String>: " + badErr);
            YkStatus okSt = loadOne(b2Same, nextAotFile, nextAotBytes);
            HOST_EXPECT(okSt == YK_OK && g_ticks == 2, label + " same field type reloads: " + hosttest::lastError(sp));
            if (!releaseGc && g_saved.size() == 1u) {
                void* val = nullptr;
                uint8_t isItem = 9u;
                uint8_t isStr = 9u;
                HOST_EXPECT(yk_space_call(sp, "zz", "observed", &readSig, &g_saved[0], &val) == YK_OK, label + " old value readable");
                HOST_EXPECT(yk_space_call(sp, "zz", "isItem", &testSig, &val, &isItem) == YK_OK && isItem == 0u, label + " old value not Item");
                HOST_EXPECT(yk_space_call(sp, "zz", "isString", &testSig, &val, &isStr) == YK_OK && isStr == 1u, label + " old value stays String");
            }
            releaseAll(sp);
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }
    // 双依赖重装对照：两个重载组返回类型均可能随实参变化，仍精确拒绝 rep-inst:zz.T<String>
    {
        YkSpace* sp = hosttest::newVmSpace();
        g_ticks = 0;
        g_saved.clear();
        HOST_REQUIRE(yk_space_bind_native(sp, "zz.save", nativeSave, &saveSig) == YK_OK);
        HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
        HOST_EXPECT(loadBytes(sp, hosttest::compileVm("zz", makeReloadV1(pubBothOverloads))) == YK_ERR_PANIC && g_ticks == 1, "X01 dual-dep reload first fail");
        HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
        YkStatus badSt = loadBytes(sp, hosttest::compileVm("zz", makeReloadV2(pubBothOverloads, false)));
        std::string err = hosttest::lastError(sp);
        HOST_EXPECT(badSt == YK_ERR_BAD_MODULE && g_ticks == 1 && err.find("rep-inst:zz.T<String>") != std::string::npos, "X01 dual-dep reload rejects rep-inst:zz.T<String>: " + err);
        releaseAll(sp);
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

/* X03：全特化与共享泛型统一保留声明形参位置（#param:<i> / #tp:O<i> / #tp:F<i>），不因实参同型或全特化而丢失 */
void runSpecializedParamOriginMatrix() {
    const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
    auto expectRejectBoth = [&](const std::string& label, const std::string& v1, const std::string& v2, int32_t freshExpected, int32_t oldExpected, const std::string& mustContain) {
        {
            YkSpace* sp = hosttest::newVmSpace();
            HOST_EXPECT(hosttest::loadVm(sp, "zz", v2) == YK_OK, label + " fresh v2 compiles and loads: " + hosttest::lastError(sp));
            HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == freshExpected, label + " fresh v2 value");
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        std::string v2Guarded = v2 + "\n@Native(\"zz.tick\")\ninternal fun tick(): Int\ninternal val neverRun = tick()\n";
        std::string vmReason;
        std::string devReason;
        for (bool viaDev : {false, true}) {
            YkSpace* sp = hosttest::newVmSpace();
            g_ticks = 0;
            HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
            if (viaDev) {
                YkDevSessionOptions opts{};
                opts.enable_file_watcher = 0;
                YkDevSession* dev = yk_dev_session_create(sp, &opts);
                HOST_REQUIRE(dev != nullptr);
                YkSourceFile sf1{"zz.yk", v1.data(), v1.size()};
                YkDevModuleSpec spec{};
                spec.module_name = "zz";
                spec.memory_files = &sf1;
                spec.memory_file_count = 1u;
                HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
                HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
                uint64_t g0 = yk_dev_generation(dev);
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == oldExpected, label + " dev before");
                g_ticks = 0;
                YkSourceFile sf2{"zz.yk", v2Guarded.data(), v2Guarded.size()};
                HOST_REQUIRE(yk_dev_set_module_sources(dev, "zz", &sf2, 1u) == YK_OK);
                const YkDevEvent* ev = nullptr;
                YkDevStatus dst = yk_dev_wait_and_poll(dev, 60000u, &ev);
                devReason = (ev != nullptr && ev->message != nullptr) ? std::string(ev->message) : std::string();
                HOST_EXPECT(dst == YK_DEV_STATUS_RESTART_REQUIRED && yk_dev_generation(dev) == g0 && g_ticks == 0, label + " dev rejected before init: " + devReason);
                HOST_EXPECT(devReason.find(mustContain) != std::string::npos, label + " dev reason contains '" + mustContain + "': " + devReason);
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == oldExpected, label + " dev old version intact");
                yk_dev_session_destroy(dev);
            } else {
                HOST_REQUIRE(hosttest::loadVm(sp, "zz", v1) == YK_OK);
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == oldExpected, label + " vm before");
                g_ticks = 0;
                YkStatus st = hosttest::hotReplace(sp, "zz", v2Guarded);
                vmReason = hosttest::lastError(sp);
                HOST_EXPECT(st == YK_ERR_BAD_MODULE && g_ticks == 0, label + " vm rejected before init: " + vmReason);
                HOST_EXPECT(vmReason.find(mustContain) != std::string::npos, label + " vm reason contains '" + mustContain + "': " + vmReason);
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == oldExpected, label + " vm old version intact");
            }
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        HOST_EXPECT(!devReason.empty() && vmReason.find(devReason) != std::string::npos, label + " vm/dev reason parity");
    };
    auto expectAllow = [&](const std::string& label, const std::string& v1, const std::string& v2, int32_t beforeVal, int32_t afterVal) {
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "zz", v1) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == beforeVal, label + " before");
        YkStatus st = hosttest::hotReplace(sp, "zz", v2);
        HOST_EXPECT(st == YK_OK, label + " allowed: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == afterVal, label + " after");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    };

    // 1. get<Int, Int> A -> B
    expectRejectBoth("X03 get<Int,Int> A->B", "namespace zz\ninternal fun <A, B> get(a: A, b: B): A = a\npublic fun probe(): Int = get<Int, Int>(1, 2)\n",
                     "namespace zz\ninternal fun <A, B> get(a: A, b: B): B = b\npublic fun probe(): Int = get<Int, Int>(1, 2)\n", 2, 1, "get$Int_Int");
    // 2. get<Item, Item> A -> B
    expectRejectBoth("X03 get<Item,Item> A->B", "namespace zz\ninternal class Item(internal val id: Int)\ninternal fun <A: AnyRef, B: AnyRef> get(a: A, b: B): A = a\npublic fun probe(): Int = get<Item, Item>(Item(1), Item(2)).id\n",
                     "namespace zz\ninternal class Item(internal val id: Int)\ninternal fun <A: AnyRef, B: AnyRef> get(a: A, b: B): B = b\npublic fun probe(): Int = get<Item, Item>(Item(1), Item(2)).id\n", 2, 1, "get$AnyRef_AnyRef");
    // 3. T<Int, Int>.x 显式 A -> B
    expectRejectBoth("X03 T<Int,Int>.x explicit A->B", "namespace zz\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal val x: A = a }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.x\n",
                     "namespace zz\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal val x: B = b }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.x\n", 2, 1, "T<Int, Int>");
    // 4. T<Int, Int>.x 推断 val x = a -> val x = b
    expectRejectBoth("X03 T<Int,Int>.x inferred a->b", "namespace zz\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal val x = a }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.x\n",
                     "namespace zz\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal val x = b }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.x\n", 2, 1, "T<Int, Int>");
    // 5. 所有者形参与方法形参同型来源变化（Outer<Int>.pick<Int> A -> B）
    expectRejectBoth("X03 owner vs method param O0->F0", "namespace zz\ninternal class Outer<A>(internal val a: A) { internal fun <B> pick(b: B): A = a }\ninternal val o = Outer<Int>(1)\npublic fun probe(): Int = o.pick<Int>(2)\n",
                     "namespace zz\ninternal class Outer<A>(internal val a: A) { internal fun <B> pick(b: B): B = b }\ninternal val o = Outer<Int>(1)\npublic fun probe(): Int = o.pick<Int>(2)\n", 2, 1, "pick$Int");
    // 6. 固定类型实参 Int 与形参来源 A 的区分
    expectRejectBoth("X03 param A vs concrete Int", "namespace zz\ninternal class T<A>(internal val a: A) { internal val x: A = a }\ninternal val t = T<Int>(1)\npublic fun probe(): Int = t.x\n",
                     "namespace zz\ninternal class T<A>(internal val a: A) { internal val x: Int = 2 }\ninternal val t = T<Int>(1)\npublic fun probe(): Int = t.x\n", 2, 1, "T<Int>");
    // 7. 嵌套泛型字段 List<A> -> List<B> on T<Int, Int>
    expectRejectBoth("X03 nested List<A>->List<B> on T<Int,Int>",
                     "namespace zz\ninternal class T<A, B>(internal val a: List<A>, internal val b: List<B>) { internal val xs: List<A> = a }\ninternal val t = T<Int, Int>(listOf(1), listOf(2))\npublic fun probe(): Int = t.xs[0]\n",
                     "namespace zz\ninternal class T<A, B>(internal val a: List<A>, internal val b: List<B>) { internal val xs: List<B> = b }\ninternal val t = T<Int, Int>(listOf(1), listOf(2))\npublic fun probe(): Int = t.xs[0]\n", 2, 1,
                     "T<Int, Int>");
    // 8. 闭包签名参数来源变化（(A) -> Int vs (B) -> Int on T<Int, Int>）
    expectRejectBoth("X03 closure param A->B on T<Int,Int>",
                     "namespace zz\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal fun mk(): (A) -> Int = { x: A -> 1 } }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.mk()(9)\n",
                     "namespace zz\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal fun mk(): (B) -> Int = { x: B -> 2 } }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.mk()(9)\n", 2, 1, "mk");
    // 9. 正例：保持形参位置仅改函数体（get<Int, Int> 与 T<Int, Int>）
    expectAllow("X03 compat body edit",
                "namespace zz\ninternal fun <A, B> get(a: A, b: B): A = a\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal val x: A = a\n internal fun tag(): Int = 1 }\ninternal val t = T<Int, Int>(10, 20)\npublic "
                "fun probe(): Int = get<Int, Int>(1, 2) + t.tag()\n",
                "namespace zz\ninternal fun <A, B> get(a: A, b: B): A { val tmp = a; return tmp }\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal val x: A = a\n internal fun tag(): Int = 5 }\ninternal val t = "
                "T<Int, Int>(10, 20)\npublic fun probe(): Int = get<Int, Int>(1, 2) "
                "+ t.tag() + 10\n",
                2, 16);
    // 10. 正例：等价类型别名 Id<A> 与推断/显式等价
    expectAllow("X03 equivalent typealias & inferred==explicit",
                "namespace zz\ninternal typealias Id<X> = X\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal val x = a\n internal fun read(): A = x }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = "
                "t.read()\n",
                "namespace zz\ninternal typealias Id<X> = X\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal val x: Id<A> = a\n internal fun read(): Id<A> = x }\ninternal val t = T<Int, Int>(1, 2)\npublic fun "
                "probe(): Int = t.read() + 10\n",
                1, 11);
}

/* Y02：推断字段保留声明形参位置（ident、when、Boxed(a).value、嵌套复合类型、引用实参失败重装与等价改体正例） */
void runInferredFieldOriginMatrix() {
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
    const YkHostFuncSig readSig{0u, 1u, &anyT, "AnyRef"};
    const YkHostFuncSig testSig{0u, 1u, &anyT, "Boolean"};

    auto expectRejectHot = [&](const std::string& label, const std::string& v1, const std::string& v2, int32_t freshExpected, int32_t oldExpected, const std::string& mustContain) {
        {
            YkSpace* sp = hosttest::newVmSpace();
            HOST_EXPECT(hosttest::loadVm(sp, "zz", v2) == YK_OK, label + " fresh v2 loads: " + hosttest::lastError(sp));
            HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == freshExpected, label + " fresh v2 value");
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        std::string v2Guarded = v2 + "\n@Native(\"zz.tick\")\ninternal fun tick(): Int\ninternal val neverRun = tick()\n";
        std::string vmReason;
        std::string devReason;
        for (bool viaDev : {false, true}) {
            YkSpace* sp = hosttest::newVmSpace();
            g_ticks = 0;
            HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
            if (viaDev) {
                YkDevSessionOptions opts{};
                opts.enable_file_watcher = 0;
                YkDevSession* dev = yk_dev_session_create(sp, &opts);
                HOST_REQUIRE(dev != nullptr);
                YkSourceFile sf1{"zz.yk", v1.data(), v1.size()};
                YkDevModuleSpec spec{};
                spec.module_name = "zz";
                spec.memory_files = &sf1;
                spec.memory_file_count = 1u;
                HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
                HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
                uint64_t g0 = yk_dev_generation(dev);
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == oldExpected, label + " dev before");
                g_ticks = 0;
                YkSourceFile sf2{"zz.yk", v2Guarded.data(), v2Guarded.size()};
                HOST_REQUIRE(yk_dev_set_module_sources(dev, "zz", &sf2, 1u) == YK_OK);
                const YkDevEvent* ev = nullptr;
                YkDevStatus dst = yk_dev_wait_and_poll(dev, 60000u, &ev);
                devReason = (ev != nullptr && ev->message != nullptr) ? std::string(ev->message) : std::string();
                HOST_EXPECT(dst == YK_DEV_STATUS_RESTART_REQUIRED && yk_dev_generation(dev) == g0 && g_ticks == 0, label + " dev rejected: " + devReason);
                HOST_EXPECT(devReason.find(mustContain) != std::string::npos, label + " dev reason contains '" + mustContain + "': " + devReason);
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == oldExpected, label + " dev old intact");
                yk_dev_session_destroy(dev);
            } else {
                HOST_REQUIRE(hosttest::loadVm(sp, "zz", v1) == YK_OK);
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == oldExpected, label + " vm before");
                g_ticks = 0;
                YkStatus st = hosttest::hotReplace(sp, "zz", v2Guarded);
                vmReason = hosttest::lastError(sp);
                HOST_EXPECT(st == YK_ERR_BAD_MODULE && g_ticks == 0, label + " vm rejected: " + vmReason);
                HOST_EXPECT(vmReason.find(mustContain) != std::string::npos, label + " vm reason contains '" + mustContain + "': " + vmReason);
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == oldExpected, label + " vm old intact");
            }
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        HOST_EXPECT(!devReason.empty() && vmReason.find(devReason) != std::string::npos, label + " vm/dev reason parity");
    };
    auto expectAllowHot = [&](const std::string& label, const std::string& v1, const std::string& v2, int32_t beforeVal, int32_t afterVal) {
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "zz", v1) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == beforeVal, label + " before");
        YkStatus st = hosttest::hotReplace(sp, "zz", v2);
        HOST_EXPECT(st == YK_OK, label + " allowed: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == afterVal, label + " after");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    };

    const std::string identDecl = "internal fun <Z> ident(z: Z): Z = z\n";
    // 1. T<Int, Int> 推断泛型调用 ident(a) -> ident(b)
    expectRejectHot("Y02 T<Int,Int> ident(a)->ident(b)",
                    "namespace zz\n" + identDecl + "internal class T<A, B>(internal val a: A, internal val b: B) { internal val x = ident(a) }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.x\n",
                    "namespace zz\n" + identDecl + "internal class T<A, B>(internal val a: A, internal val b: B) { internal val x = ident(b) }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.x\n", 2, 1, "T<Int, Int>");
    // 2. T<Int, Int> 显式泛型调用 ident<A>(a) -> ident<B>(b)
    expectRejectHot("Y02 T<Int,Int> ident<A>(a)->ident<B>(b)",
                    "namespace zz\n" + identDecl + "internal class T<A, B>(internal val a: A, internal val b: B) { internal val x = ident<A>(a) }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.x\n",
                    "namespace zz\n" + identDecl + "internal class T<A, B>(internal val a: A, internal val b: B) { internal val x = ident<B>(b) }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.x\n", 2, 1, "T<Int, Int>");
    // 3. T<Int, Int> when 共同来源 a -> b
    expectRejectHot("Y02 T<Int,Int> when a->b",
                    "namespace zz\ninternal class T<A, B>(internal val a: A, internal val b: B, internal val flag: Boolean) { internal val x = when (flag) { true -> a; else -> a } }\ninternal val t = T<Int, Int>(1, 2, true)\npublic fun "
                    "probe(): Int = t.x\n",
                    "namespace zz\ninternal class T<A, B>(internal val a: A, internal val b: B, internal val flag: Boolean) { internal val x = when (flag) { true -> b; else -> b } }\ninternal val t = T<Int, Int>(1, 2, true)\npublic fun "
                    "probe(): Int = t.x\n",
                    2, 1, "T<Int, Int>");
    // 4. T<Int, Int> Boxed(a).value -> Boxed(b).value（泛型构造 + 接收者 O0 替换）
    expectRejectHot("Y02 T<Int,Int> Boxed(a).value->Boxed(b).value",
                    "namespace zz\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal val x = Boxed(a).value }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.x\n",
                    "namespace zz\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal val x = Boxed(b).value }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.x\n", 2, 1, "T<Int, Int>");
    // 5. 同型引用实参 T<Item, Item> 形参位置变化
    expectRejectHot("Y02 T<Item,Item> ident(a)->ident(b)",
                    "namespace zz\ninternal class Item(internal val id: Int)\n" + identDecl +
                        "internal class T<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B) { internal val x = ident(a) }\ninternal val t = T<Item, Item>(Item(1), Item(2))\npublic fun probe(): Int = t.x.id\n",
                    "namespace zz\ninternal class Item(internal val id: Int)\n" + identDecl +
                        "internal class T<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B) { internal val x = ident(b) }\ninternal val t = T<Item, Item>(Item(1), Item(2))\npublic fun probe(): Int = t.x.id\n",
                    2, 1, "T<*, *>");
    // 6. 嵌套复合类型（List<A> -> List<B>、A? -> B?、函数 (A) -> A -> (B) -> B）
    expectRejectHot(
        "Y02 nested List<A>->List<B> via wrap",
        "namespace zz\ninternal fun <Z> wrap(z: Z): List<Z> = listOf(z)\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal val xs = wrap(a) }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.xs[0]\n",
        "namespace zz\ninternal fun <Z> wrap(z: Z): List<Z> = listOf(z)\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal val xs = wrap(b) }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.xs[0]\n",
        2, 1, "T<Int, Int>");
    expectRejectHot("Y02 nullable A?->B? via when",
                    "namespace zz\ninternal class T<A, B>(internal val a: A, internal val b: B, internal val flag: Boolean) { internal val x = when (flag) { true -> a; else -> null } }\ninternal val t = T<Int, Int>(1, 2, true)\npublic fun "
                    "probe(): Int = t.x ?: 0\n",
                    "namespace zz\ninternal class T<A, B>(internal val a: A, internal val b: B, internal val flag: Boolean) { internal val x = when (flag) { true -> b; else -> null } }\ninternal val t = T<Int, Int>(1, 2, true)\npublic fun "
                    "probe(): Int = t.x ?: 0\n",
                    2, 1, "T<Int, Int>");
    expectRejectHot(
        "Y02 func (A)->A -> (B)->B via mkFn",
        "namespace zz\ninternal fun <Z> mkFn(z: Z): (Z) -> Z = { it }\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal val f = mkFn(a) }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.f(9)\n",
        "namespace zz\ninternal fun <Z> mkFn(z: Z): (Z) -> Z = { it }\ninternal class T<A, B>(internal val a: A, internal val b: B) { internal val f = mkFn(b) }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.f(9)\n", 9, 9,
        "T<Int, Int>");
    // 7. 实际引用实参不同 T<String, Item> 在 VM / AOT 文件与字节上的同空间失败重装（须拒于 T<*, *> 而非仅靠 rep-inst:）
    {
        const std::string reloadV1 = "namespace zz\ninternal class Item(internal val id: Int)\n" + identDecl +
                                     "internal class T<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B) { internal val x = ident(a) }\n"
                                     "internal class Carrier(internal val t: T<String, Item>)\n"
                                     "@Native(\"zz.save\")\ninternal fun save(o: AnyRef)\n"
                                     "@Native(\"zz.tick\")\ninternal fun tick(): Int\n"
                                     "internal val saved = save(Carrier(T<String, Item>(\"abc\", Item(1))))\n"
                                     "internal val failInit: Unit = panic(\"boom\")\n"
                                     "public fun readItem(o: AnyRef): AnyRef = (o as Carrier).t.x\n"
                                     "public fun isItemVal(o: AnyRef): Boolean = o is Item\n";
        const std::string reloadV2 = "namespace zz\ninternal class Item(internal val id: Int)\n" + identDecl +
                                     "internal class T<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B) { internal val x = ident(b) }\n"
                                     "internal class Carrier(internal val t: T<String, Item>)\n"
                                     "@Native(\"zz.save\")\ninternal fun save(o: AnyRef)\n"
                                     "@Native(\"zz.tick\")\ninternal fun tick(): Int\n"
                                     "internal val started = tick()\n"
                                     "public fun readItem(o: AnyRef): AnyRef = (o as Carrier).t.x\n"
                                     "public fun isItemVal(o: AnyRef): Boolean = o is Item\n";
        hosttest::BuiltModule b1 = hosttest::buildModuleFiles("fixture_y02_v1", "zz", reloadV1);
        hosttest::BuiltModule b2 = hosttest::buildModuleFiles("fixture_y02_v2", "zz", reloadV2);
        for (int mode = 0; mode < 3; ++mode) {
            YkSpace* sp = (mode == 0) ? hosttest::newVmSpace() : hosttest::newAotSpace();
            g_saved.clear();
            g_ticks = 0;
            HOST_REQUIRE(yk_space_bind_native(sp, "zz.save", nativeSave, &saveSig) == YK_OK);
            HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
            auto loadArtifact = [&](const hosttest::BuiltModule& b) {
                if (mode == 0) {
                    return loadBytes(sp, hosttest::readBytes(b.ykb));
                }
                if (mode == 1) {
                    return yk_space_load_module_file(sp, b.ykn.string().c_str(), nullptr, 0u);
                }
                return loadBytes(sp, hosttest::readBytes(b.ykn));
            };
            HOST_EXPECT(loadArtifact(b1) == YK_ERR_PANIC, "Y02 reload v1 panic mode=" + std::to_string(mode));
            releaseAll(sp);
            HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
            g_ticks = 0;
            YkStatus st = loadArtifact(b2);
            std::string err = hosttest::lastError(sp);
            HOST_EXPECT(st == YK_ERR_BAD_MODULE && g_ticks == 0, "Y02 reload v2 rejected before init mode=" + std::to_string(mode) + ": " + err);
            HOST_EXPECT(err.find("T$AnyRef_AnyRef") != std::string::npos || err.find("T<*, *>") != std::string::npos, "Y02 reload v2 rejects on T<*, *> mode=" + std::to_string(mode) + ": " + err);
            HOST_EXPECT(err.find("rep-inst:") == std::string::npos, "Y02 reload v2 does not rely only on rep-inst mode=" + std::to_string(mode) + ": " + err);
            (void)readSig;
            (void)testSig;
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        // 同时验证 T<Int, Int> 失败重装（全特化同样按 #param:0 vs #param:1 拒绝）
        const std::string intReloadV1 = "namespace zz\n" + identDecl +
                                        "internal class T<A, B>(internal val a: A, internal val b: B) { internal val x = ident(a) }\n"
                                        "@Native(\"zz.tick\")\ninternal fun tick(): Int\n"
                                        "internal val t = T<Int, Int>(1, 2)\n"
                                        "internal val boom: Unit = panic(\"boom\")\n"
                                        "public fun probe(): Int = t.x\n";
        const std::string intReloadV2 = "namespace zz\n" + identDecl +
                                        "internal class T<A, B>(internal val a: A, internal val b: B) { internal val x = ident(b) }\n"
                                        "@Native(\"zz.tick\")\ninternal fun tick(): Int\n"
                                        "internal val t2 = T<Int, Int>(1, 2)\n"
                                        "internal val started = tick()\n"
                                        "public fun probe(): Int = t2.x\n";
        hosttest::BuiltModule ib1 = hosttest::buildModuleFiles("fixture_y02_iv1", "zz", intReloadV1);
        hosttest::BuiltModule ib2 = hosttest::buildModuleFiles("fixture_y02_iv2", "zz", intReloadV2);
        for (int mode = 0; mode < 2; ++mode) {
            YkSpace* sp = (mode == 0) ? hosttest::newVmSpace() : hosttest::newAotSpace();
            g_ticks = 0;
            HOST_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
            YkStatus st1 = (mode == 0) ? loadBytes(sp, hosttest::readBytes(ib1.ykb)) : yk_space_load_module_file(sp, ib1.ykn.string().c_str(), nullptr, 0u);
            HOST_EXPECT(st1 == YK_ERR_PANIC, "Y02 int reload v1 panic");
            HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
            g_ticks = 0;
            YkStatus st2 = (mode == 0) ? loadBytes(sp, hosttest::readBytes(ib2.ykb)) : yk_space_load_module_file(sp, ib2.ykn.string().c_str(), nullptr, 0u);
            std::string err = hosttest::lastError(sp);
            HOST_EXPECT(st2 == YK_ERR_BAD_MODULE && g_ticks == 0 && (err.find("T$Int_Int") != std::string::npos || err.find("T<Int, Int>") != std::string::npos), "Y02 int reload v2 rejected mode=" + std::to_string(mode) + ": " + err);
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }
    // 8. 正例：显式与推断等价、when 与 if 等价及保持来源改体
    expectAllowHot("Y02 inferred==explicit & body edit",
                   "namespace zz\n" + identDecl +
                       "internal class T<A, B>(internal val a: A, internal val b: B, internal val flag: Boolean) { internal val x = ident(a)\n internal val y = when (flag) { true -> b; else -> b }\n internal fun tag(): Int = 1 }\ninternal "
                       "val t = T<Int, Int>(10, 20, true)\npublic fun probe(): Int = t.x + t.y + t.tag()\n",
                   "namespace zz\n" + identDecl +
                       "internal class T<A, B>(internal val a: A, internal val b: B, internal val flag: Boolean) { internal val x: A = ident<A>(a)\n internal val y: B = if (flag) b else b\n internal fun tag(): Int = 5 }\ninternal val t = "
                       "T<Int, Int>(10, 20, true)\npublic fun probe(): Int = t.x + t.y + t.tag()\n",
                   31, 35);
    // 9. Z01：字段来源须穿过 when 主体接收者的泛型方法、属性委托与继承的接口属性，且不受被调声明同编号形参影响
    const std::string z01Decls = "namespace zz\n"
                                 "internal class Hold<V>(internal val value: V) { internal fun <Z> get(z: Z): V = value }\n"
                                 "internal class Ref<R>(internal val r: R) { internal operator fun getValue(): R = r }\n"
                                 "internal interface Src<E> { internal fun one(): E\n internal val own: E }\n"
                                 "internal class Sub<J, K>(internal val j: J, internal val k: K) : Src<K> { internal override fun one(): K = k\n internal override val own: K get() = k }\n";
    auto z01Field = [&](const std::string& field, int tag) {
        return z01Decls + "internal class T<A, B>(internal val a: A, internal val b: B) { " + field + "\n internal fun tag(): Int = " + std::to_string(tag) +
               " }\ninternal val t = T<Int, Int>(1, 2)\npublic fun probe(): Int = t.x + t.tag()\n";
    };
    const std::vector<std::pair<std::string, std::string>> z01Fields = {
        {"internal val x = when (val h = Hold(a)) { else -> h.get(1) }", "internal val x = when (val h = Hold(b)) { else -> h.get(1) }"},
        {"internal val x by Ref(a)", "internal val x by Ref(b)"},
        {"internal val x = Sub(b, a).own", "internal val x = Sub(a, b).own"},
        {"internal val x = Sub(b, a).one()", "internal val x = Sub(a, b).one()"},
    };
    for (const auto& [fromA, fromB] : z01Fields) {
        expectRejectHot("Z01 field " + fromA, z01Field(fromA, 10), z01Field(fromB, 10), 12, 11, "T<Int, Int>");
        expectAllowHot("Z01 field body edit " + fromA, z01Field(fromA, 10), z01Field(fromA, 20), 11, 21);
    }
    expectAllowHot("Z01 delegated field inferred==explicit", z01Field("internal val x by Ref(a)", 10), z01Field("internal val x: A by Ref<A>(a)", 20), 11, 21);
}

} // namespace

int runRepresentationTests() {
    int before = hosttest::failures();
    runPrecheckOnly();
    runInitFailure(false);
    runInitFailure(true);
    runAotForms();
    runCandidateNewType();
    runLogicalReload();
    runLogicalHotSwapAndDev();
    runGenericDeclEvidence();
    runSpecializedFixedRefArgs();
    runOverloadInferredFieldMatrix();
    runSpecializedParamOriginMatrix();
    runInferredFieldOriginMatrix();
    int n = hosttest::failures() - before;
    std::cerr << "[host] representation failures: " << n << "\n";
    return n;
}
