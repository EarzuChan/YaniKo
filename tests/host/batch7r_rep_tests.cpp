#include "batch7_common.hpp"
#include "batch7r_tests.h"

#include "yaniko/dev.h"

/*
 * D11：同一空间内同一名义类型的表示一经确定（整批预检通过、进入初始化前），后续冷装载、失败后重装与热替换都不得赋予不兼容的表示；
 * 仅预检失败不留记录，初始化回滚与 GC 都不解除约束，普通方法体不属于表示，新空间不受影响
 */

namespace {

std::string repSrc(const std::string& typeDecl, const std::string& extra, const std::string& make = "T(1)") {
    return "namespace b7rep\n\n@Native(\"b7rep.fail\")\nval FAIL: Boolean\n\n@Native(\"b7rep.tick\")\nfun tick(): Int\n\n@Native(\"b7rep.save\")\nfun save(o: AnyRef)\n\n" + typeDecl + extra +
           "\nval started = tick()\nval ready = setup()\n\nfun setup(): Int {\n    if (FAIL) {\n        save(" + make + ")\n        panic(\"init failed\")\n    }\n    return 0\n}\n\npublic fun probe(): Int = 1\n";
}

const std::string kBaseT = "public class T(public val a: Int) {\n    public fun m(): Int = a\n}\n";
const std::string kChangedT = "public class T(public val a: String, public val b: Int) {\n    public fun m(): Int = b\n}\n";
const std::string kMethodT = "public class T(public val a: Int) {\n    public fun m(): Int = a + 1\n}\n";
const std::string kIfaceT = "public interface I {\n    fun f(): Int\n}\n\npublic class T(public val a: Int) : I {\n    public fun m(): Int = a\n    public override fun f(): Int = a\n}\n";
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
    B7_REQUIRE(yk_root_add(sp, obj) == YK_OK);
    g_saved.push_back(obj);
}

YkSpace* repSpace(bool aot) {
    YkSpace* sp = aot ? b7::newAotSpace() : b7::newVmSpace();
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
    B7_REQUIRE(yk_space_bind_native(sp, "b7rep.save", nativeSave, &saveSig) == YK_OK);
    B7_REQUIRE(yk_space_bind_native(sp, "b7rep.tick", nativeTick, &tickSig) == YK_OK);
    g_ticks = 0;
    g_saved.clear();
    return sp;
}

void setFail(YkSpace* sp, bool fail) {
    uint8_t v = fail ? 1u : 0u;
    B7_REQUIRE(yk_space_provide_val(sp, "b7rep.fail", "Boolean", &v, 1u) == YK_OK);
}

YkStatus loadBytes(YkSpace* sp, const std::vector<uint8_t>& bytes) {
    return yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
}

void releaseAll(YkSpace* sp) {
    for (void* o : g_saved) {
        B7_REQUIRE(yk_root_remove(sp, o) == YK_OK);
    }
    g_saved.clear();
    B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
}

void expectRejectedBeforeInit(YkSpace* sp, YkStatus st, int ticksBefore, const std::string& label) {
    B7_EXPECT(st == YK_ERR_BAD_MODULE, label + " incompatible representation rejected (status " + std::to_string(static_cast<int>(st)) + ")");
    B7_EXPECT(g_ticks == ticksBefore, label + " rejected before initialization");
    B7_EXPECT(b7::lastError(sp).find("b7rep.T") != std::string::npos && b7::lastError(sp).find("representation") != std::string::npos, label + " diagnostic names the type: " + b7::lastError(sp));
}

void runPrecheckOnly() {
    std::string label = "D11 precheck-only failure";
    YkSpace* sp = repSpace(false);
    setFail(sp, false);
    auto bad = b7::compileVm("b7rep", repSrc(kBaseT, "\n@Native(\"b7rep.missing\")\nfun missing(): Int\n"));
    YkStatus st = loadBytes(sp, bad);
    B7_EXPECT(st != YK_OK && st != YK_ERR_PANIC && g_ticks == 0, label + " fails during precheck");
    auto changed = b7::compileVm("b7rep", repSrc(kChangedT, "", "T(\"x\", 1)"));
    B7_EXPECT(loadBytes(sp, changed) == YK_OK && g_ticks == 1, label + " leaves no representation record: " + b7::lastError(sp));
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

void runInitFailure(bool releaseAndCollect) {
    std::string label = std::string("D11 init failure") + (releaseAndCollect ? " (roots released, GC)" : " (object kept)");
    YkSpace* sp = repSpace(false);
    setFail(sp, true);
    auto base = b7::compileVm("b7rep", repSrc(kBaseT, kReadA));
    B7_EXPECT(loadBytes(sp, base) == YK_ERR_PANIC && g_ticks == 1, label + " first load fails in init");
    if (releaseAndCollect) {
        releaseAll(sp);
    }
    setFail(sp, false);
    expectRejectedBeforeInit(sp, loadBytes(sp, b7::compileVm("b7rep", repSrc(kChangedT, "", "T(\"x\", 1)"))), 1, label + " changed fields");
    expectRejectedBeforeInit(sp, loadBytes(sp, b7::compileVm("b7rep", repSrc(kIfaceT, ""))), 1, label + " changed interface set");
    B7_EXPECT(loadBytes(sp, b7::compileVm("b7rep", repSrc(kMethodT, kReadA))) == YK_OK && g_ticks == 2, label + " method-body change reloads: " + b7::lastError(sp));
    if (!releaseAndCollect && g_saved.size() == 1u) {
        const char* anyT = "AnyRef";
        const YkHostFuncSig sig{0u, 1u, &anyT, "Int"};
        int32_t r = -1;
        B7_EXPECT(yk_space_call(sp, "b7rep", "readA", &sig, &g_saved[0], &r) == YK_OK && r == 1, label + " old object field stays readable under the same representation");
    }
    releaseAll(sp);
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);

    YkSpace* fresh = repSpace(false);
    setFail(fresh, false);
    B7_EXPECT(loadBytes(fresh, b7::compileVm("b7rep", repSrc(kChangedT, "", "T(\"x\", 1)"))) == YK_OK, label + " new space accepts the other representation");
    B7_REQUIRE(yk_space_destroy(fresh) == YK_OK);
}

void runAotForms() {
    std::string label = "D11 aot";
    b7::BuiltModule base = b7::buildModuleFiles("b7r_rep_base", "b7rep", repSrc(kBaseT, ""));
    b7::BuiltModule changed = b7::buildModuleFiles("b7r_rep_changed", "b7rep", repSrc(kChangedT, "", "T(\"x\", 1)"));
    b7::BuiltModule method = b7::buildModuleFiles("b7r_rep_method", "b7rep", repSrc(kMethodT, ""));
    for (bool fromFile : {true, false}) {
        std::string l = label + (fromFile ? " file" : " bytes");
        YkSpace* sp = repSpace(true);
        setFail(sp, true);
        YkStatus st = fromFile ? yk_space_load_module_file(sp, base.ykn.string().c_str(), nullptr, 0u) : loadBytes(sp, b7::readBytes(base.ykn));
        B7_EXPECT(st == YK_ERR_PANIC, l + " first load fails in init");
        releaseAll(sp);
        setFail(sp, false);
        st = fromFile ? yk_space_load_module_file(sp, changed.ykn.string().c_str(), nullptr, 0u) : loadBytes(sp, b7::readBytes(changed.ykn));
        expectRejectedBeforeInit(sp, st, 1, l + " changed image");
        expectRejectedBeforeInit(sp, loadBytes(sp, b7::readBytes(changed.ykb)), 1, l + " changed bytecode after a failed image");
        st = fromFile ? yk_space_load_module_file(sp, method.ykn.string().c_str(), nullptr, 0u) : loadBytes(sp, b7::readBytes(method.ykn));
        B7_EXPECT(st == YK_OK, l + " method-body change reloads: " + b7::lastError(sp));
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

/* 热替换候选新增的类型：进入候选初始化即确定表示，回滚后不解除 */
void runCandidateNewType() {
    std::string label = "D11 candidate new type";
    YkSpace* sp = repSpace(false);
    setFail(sp, false);
    const std::string v1 = repSrc(kBaseT, "");
    B7_REQUIRE(loadBytes(sp, b7::compileVm("b7rep", v1)) == YK_OK);
    int ticks = g_ticks;
    const std::string n1 = "public class N(public val a: Int) {\n    public fun g(): Int = a\n}\n";
    const std::string n2 = "public class N(public val a: String) {\n    public fun g(): Int = 2\n}\n";
    const std::string n3 = "public class N(public val a: Int) {\n    public fun g(): Int = a + 10\n}\n";
    B7_EXPECT(b7::hotReplace(sp, "b7rep", repSrc(kBaseT, n1 + "val made = save(N(1))\nval later = tick()\nval bad: Int = panic(\"candidate failed\")\n")) == YK_ERR_PANIC, label + " candidate fails in init");
    ticks = g_ticks;
    releaseAll(sp);
    YkStatus st = b7::hotReplace(sp, "b7rep", repSrc(kBaseT, n2 + "val later = tick()\n"));
    B7_EXPECT(st == YK_ERR_BAD_MODULE && g_ticks == ticks, label + " incompatible representation rejected before init");
    B7_EXPECT(b7::lastError(sp).find("b7rep.N") != std::string::npos, label + " diagnostic names the candidate type: " + b7::lastError(sp));
    B7_EXPECT(b7::hotReplace(sp, "b7rep", repSrc(kBaseT, n3 + "val later = tick()\n")) == YK_OK && g_ticks == ticks + 1, label + " same representation accepted: " + b7::lastError(sp));
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* U01 / D11 / D3：跨版本逻辑类型契约（共享表示不得消除逻辑实参、可空性、函数签名、嵌套值、枚举负载、实现接口与泛型声明差异） */
void runLogicalReloadU01() {
    const std::string prefix = "namespace zz\n\npublic class Item(public val n: Int)\n";
    auto makeV1 = [&](const std::string& extra) {
        return prefix +
               "public class T(public val xs: List<String>)\n"
               "@Native(\"zz.save\")\nfun keep(o: AnyRef)\n"
               "@Native(\"zz.tick\")\nfun tick(): Int\n"
               "val started = tick()\n"
               "val saved = keep(T(listOf(\"abc\")))\n" +
               extra + "val stop: Int = panic(\"no\")\n";
    };
    auto makeV2 = [&](const std::string& decl, const std::string& bodyExtra) {
        return prefix + decl +
               "\n@Native(\"zz.tick\")\nfun tick(): Int\n"
               "val started = tick()\n" +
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

    b7::BuiltModule b1 = b7::buildModuleFiles("b7r_u01_v1", "zz", v1Src);
    b7::BuiltModule b2Item = b7::buildModuleFiles("b7r_u01_v2_item", "zz", v2ItemSrc);
    b7::BuiltModule b2Same = b7::buildModuleFiles("b7r_u01_v2_same", "zz", v2SameSrc);
    b7::BuiltModule b2Any = b7::buildModuleFiles("b7r_u01_v2_any", "zz", v2AnyRefSrc);
    b7::BuiltModule b2Int = b7::buildModuleFiles("b7r_u01_v2_int", "zz", v2IntSrc);
    b7::BuiltModule b2Null = b7::buildModuleFiles("b7r_u01_v2_null", "zz", v2NullSrc);

    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
    const YkHostFuncSig readSig{0u, 1u, &anyT, "AnyRef"};
    const YkHostFuncSig testSig{0u, 1u, &anyT, "Boolean"};

    // 1. 预检失败不留表示约束
    {
        YkSpace* sp = b7::newVmSpace();
        g_ticks = 0;
        g_saved.clear();
        B7_REQUIRE(yk_space_bind_native(sp, "zz.save", nativeSave, &saveSig) == YK_OK);
        B7_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
        auto bad = b7::compileVm("zz", makeV1("@Native(\"zz.missing\")\nfun missing(): Int\n"));
        YkStatus st = loadBytes(sp, bad);
        B7_EXPECT(st != YK_OK && st != YK_ERR_PANIC && g_ticks == 0, "U01 precheck-only failure does not run init");
        B7_EXPECT(loadBytes(sp, b7::compileVm("zz", v2ItemSrc)) == YK_OK && g_ticks == 1, "U01 precheck-only failure leaves no logical rep constraint: " + b7::lastError(sp));
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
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
            YkSpace* sp = (firstAot || nextAotFile || nextAotBytes) ? b7::newAotSpace() : b7::newVmSpace();
            if (m == Mode::AotFailVmReload || m == Mode::VmFailAotReload) {
                // 跨模式重装须先装入对应的 std：当前空间已具备 std.ykn
                yk_space_destroy(sp);
                sp = b7::newAotSpace();
            }
            g_ticks = 0;
            g_saved.clear();
            B7_REQUIRE(yk_space_bind_native(sp, "zz.save", nativeSave, &saveSig) == YK_OK);
            B7_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
            auto loadOne = [&](const b7::BuiltModule& bm, bool useAotFile, bool useAotBytes) -> YkStatus {
                if (useAotFile) {
                    return yk_space_load_module_file(sp, bm.ykn.string().c_str(), nullptr, 0u);
                }
                if (useAotBytes) {
                    return loadBytes(sp, b7::readBytes(bm.ykn));
                }
                return loadBytes(sp, b7::readBytes(bm.ykb));
            };
            YkStatus st1 = loadOne(b1, m == Mode::AotFile || m == Mode::AotFailVmReload, m == Mode::AotBytes);
            B7_EXPECT(st1 == YK_ERR_PANIC && g_ticks == 1 && g_saved.size() == 1u, label + " first load panics in init");
            if (releaseGc) {
                releaseAll(sp);
            }
            auto expectReject = [&](const b7::BuiltModule& bm, const char* what) {
                YkStatus st = loadOne(bm, nextAotFile, nextAotBytes);
                B7_EXPECT(st == YK_ERR_BAD_MODULE && g_ticks == 1, label + " " + what + " rejected before init (st=" + std::to_string(static_cast<int>(st)) + " ticks=" + std::to_string(g_ticks) + ")");
                B7_EXPECT(b7::lastError(sp).find("zz.T") != std::string::npos && b7::lastError(sp).find("representation") != std::string::npos, label + " " + what + " diagnostic: " + b7::lastError(sp));
            };
            expectReject(b2Item, "List<String> -> List<Item>");
            expectReject(b2Any, "List<String> -> List<AnyRef>");
            expectReject(b2Int, "List<String> -> List<Int>");
            expectReject(b2Null, "List<String> -> List<String>?");
            B7_EXPECT(loadOne(b2Same, nextAotFile, nextAotBytes) == YK_OK && g_ticks == 2, label + " same List<String> reloads: " + b7::lastError(sp));
            if (!releaseGc && g_saved.size() == 1u) {
                void* val = nullptr;
                uint8_t isItem = 9u;
                uint8_t isStr = 9u;
                B7_EXPECT(yk_space_call(sp, "zz", "observed", &readSig, &g_saved[0], &val) == YK_OK, label + " old object readable");
                B7_EXPECT(yk_space_call(sp, "zz", "isItem", &testSig, &val, &isItem) == YK_OK && isItem == 0u, label + " old element is not Item");
                B7_EXPECT(yk_space_call(sp, "zz", "isString", &testSig, &val, &isStr) == YK_OK && isStr == 1u, label + " old element stays String");
            }
            releaseAll(sp);
            B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }

    // 3. 新空间允许装载 List<Item>
    {
        YkSpace* sp = b7::newVmSpace();
        g_ticks = 0;
        B7_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
        B7_EXPECT(loadBytes(sp, b7::compileVm("zz", v2ItemSrc)) == YK_OK && g_ticks == 1, "U01 new space accepts List<Item>: " + b7::lastError(sp));
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }

    // 4. 嵌套、可空、函数签名、枚举负载、实现接口、跨模块与泛型声明差异
    auto testPairReject = [&](const std::string& label, const std::string& decl1, const std::string& decl2, const char* expectedType) {
        YkSpace* sp = b7::newVmSpace();
        g_ticks = 0;
        B7_REQUIRE(yk_space_bind_native(sp, "zz.tick", nativeTick, &tickSig) == YK_OK);
        std::string s1 = prefix + "@Native(\"zz.tick\")\nfun tick(): Int\nval started = tick()\n" + decl1 + "\nval boom: Int = panic(\"fail\")\n";
        std::string s2 = prefix + "@Native(\"zz.tick\")\nfun tick(): Int\nval started = tick()\n" + decl2 + "\npublic fun ok(): Int = 1\n";
        B7_EXPECT(loadBytes(sp, b7::compileVm("zz", s1)) == YK_ERR_PANIC && g_ticks == 1, "U01 " + label + " first init fails");
        B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
        YkStatus st = loadBytes(sp, b7::compileVm("zz", s2));
        B7_EXPECT(st == YK_ERR_BAD_MODULE && g_ticks == 1, "U01 " + label + " rejected before init (st=" + std::to_string(static_cast<int>(st)) + ")");
        B7_EXPECT(b7::lastError(sp).find(expectedType) != std::string::npos, "U01 " + label + " names type: " + b7::lastError(sp));
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    };
    testPairReject("nullable generic arg", "public class T(public val xs: List<String>?)", "public class T(public val xs: List<Item>?)", "zz.T");
    testPairReject("function param generic arg", "public class T(public val f: (List<String>) -> Unit)", "public class T(public val f: (List<Item>) -> Unit)", "zz.T");
    testPairReject("nullable function vs nullable result", "class T(val f: (() -> String)?)", "class T(val f: () -> String?)", "zz.T");
    testPairReject("generic nullable function vs nullable result", "class T<X>(val f: (() -> X)?)\nclass Holder(val t: T<String>)", "class T<X>(val f: () -> X?)\nclass Holder(val t: T<String>)", "zz.T");
    testPairReject("generic interface second overload", "interface I<X> { fun get(x: Int): Int\n    fun get(x: String): List<String> }\nclass Holder(val i: I<String>)",
                   "interface I<X> { fun get(x: Int): Int\n    fun get(x: String): List<Item> }\nclass Holder(val i: I<String>)", "zz.I");
    testPairReject("nested InlineArray", "public class T(public val xs: InlineArray<List<String>, 2>)", "public class T(public val xs: InlineArray<List<Item>, 2>)", "zz.T");
    testPairReject("enum payload generic arg", "public enum E { None, Some(xs: List<String>) }", "public enum E { None, Some(xs: List<Item>) }", "zz.E");
    testPairReject("implemented generic interface", "public interface I<X> { fun take(x: X): Int }\npublic class T : I<String> { public override fun take(x: String): Int = 1 }",
                   "public interface I<X> { fun take(x: X): Int }\npublic class T : I<Item> { public override fun take(x: Item): Int = 1 }", "zz.T");
    testPairReject("generic type param swap", "public class PairBox<A, B>(public val a: A, public val b: B)\nval p = PairBox<String, Item>(\"x\", Item(1))",
                   "public class PairBox<A, B>(public val a: B, public val b: A)\nval p = PairBox<String, Item>(Item(1), \"x\")", "PairBox");
    testPairReject("generic field param to concrete", "public class ListBox<X>(public val xs: List<X>)\nval p = ListBox<String>(listOf(\"x\"))", "public class ListBox<X>(public val xs: List<String>)\nval p = ListBox<Item>(listOf(\"x\"))",
                   "ListBox");

    // 5. 跨模块 Box<String> 与 Box<Item> 共存不冲突，但存储位置改类型被拒绝
    {
        const std::string depSrc = "namespace u01dep\n\npublic class Box<T>(public val value: T)\n";
        const std::string appV1 = "namespace u01app\nimport u01dep.*\n\n"
                                  "public class Item(public val n: Int)\n"
                                  "public class Holder(public val b: Box<String>)\n"
                                  "public class Multi(public val bs: Box<String>, public val bi: Box<Item>)\n"
                                  "@Native(\"u01app.tick\")\nfun tick(): Int\n"
                                  "val started = tick()\n"
                                  "val m = Multi(Box(\"a\"), Box(Item(7)))\n"
                                  "public fun readStr(): String = m.bs.value\n"
                                  "public fun readItem(): Int = m.bi.value.n\n"
                                  "val boom: Int = panic(\"fail\")\n";
        const std::string appV2Bad = "namespace u01app\nimport u01dep.*\n\n"
                                     "public class Item(public val n: Int)\n"
                                     "public class Holder(public val b: Box<Item>)\n"
                                     "@Native(\"u01app.tick\")\nfun tick(): Int\n"
                                     "val started = tick()\n"
                                     "public fun ok(): Int = 1\n";
        const std::string appV2Good = "namespace u01app\nimport u01dep.*\n\n"
                                      "public class Item(public val n: Int)\n"
                                      "public class Holder(public val b: Box<String>)\n"
                                      "public class Multi(public val bs: Box<String>, public val bi: Box<Item>)\n"
                                      "@Native(\"u01app.tick\")\nfun tick(): Int\n"
                                      "val started = tick()\n"
                                      "val m = Multi(Box(\"ok\"), Box(Item(9)))\n"
                                      "public fun readStr(): String = m.bs.value\n"
                                      "public fun readItem(): Int = m.bi.value.n\n";
        YkSpace* sp = b7::newVmSpace();
        g_ticks = 0;
        B7_REQUIRE(yk_space_bind_native(sp, "u01app.tick", nativeTick, &tickSig) == YK_OK);
        B7_REQUIRE(loadBytes(sp, b7::compileVm("u01dep", depSrc)) == YK_OK);
        B7_EXPECT(loadBytes(sp, b7::compileVmWithDep("u01app", appV1, "u01dep", depSrc)) == YK_ERR_PANIC && g_ticks == 1, "U01 cross-module Box<String>/Box<Item> coexistence first init fails");
        B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
        YkStatus stBad = loadBytes(sp, b7::compileVmWithDep("u01app", appV2Bad, "u01dep", depSrc));
        B7_EXPECT(stBad == YK_ERR_BAD_MODULE && g_ticks == 1, "U01 cross-module Holder(Box<String> -> Box<Item>) rejected before init");
        B7_EXPECT(loadBytes(sp, b7::compileVmWithDep("u01app", appV2Good, "u01dep", depSrc)) == YK_OK && g_ticks == 2, "U01 cross-module Box<T>.value: T coexists with multiple ref args: " + b7::lastError(sp));
        B7_EXPECT(b7::callInt(sp, "u01app", "readItem") == 9, "U01 Box<Item> works");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void runLogicalHotSwapAndDevU01() {
    auto makeSrc = [](int kind, bool newer) {
        std::string t = newer ? "Item" : "String";
        std::string val = newer ? "Item(7)" : "\"abc\"";
        std::string x = "namespace hot\nclass Item(val id: Int)\nvar tag = 0\npublic fun readTag(): Int = tag\n";
        if (kind == 0) {
            x += "class State(val xs: List<" + t + ">)\nval s = State(listOf(" + val + "))\npublic fun get(): AnyRef = s.xs[0]\n";
        } else if (kind == 1) {
            x += "val xs: List<" + t + "> = listOf(" + val + ")\npublic fun get(): AnyRef = xs[0]\n";
        } else if (kind == 2) {
            // 仅闭包捕获类型改变：旧闭包保留旧体（tag = 1）和旧捕获（String），新闭包使用新体（tag = 2）和新捕获（Item）
            x += std::string("fun maker(): () -> AnyRef {\n    val xs: List<") + t + "> = listOf(" + val + ")\n    return { tag = " + (newer ? "2" : "1") +
                 "; xs[0] }\n}\n"
                 "val c = maker()\n"
                 "var fresh: (() -> AnyRef)? = null\n"
                 "public fun get(): AnyRef = c()\n"
                 "public fun makeFresh(): AnyRef {\n    val f = maker()\n    fresh = f\n    return f()\n}\n";
        } else if (kind == 3) {
            // 捕获与签名兼容，仅函数体变化：存量闭包应进入新体（tag = 2）
            x += std::string("fun maker(): () -> AnyRef {\n    val xs: List<String> = listOf(\"abc\")\n    return { tag = ") + (newer ? "2" : "1") +
                 "; xs[0] }\n}\n"
                 "val c = maker()\n"
                 "public fun get(): AnyRef = c()\n";
        } else if (kind == 4) {
            // 可变 var 捕获（varbox）逻辑类型改变：旧闭包保留旧体和旧捕获，新闭包使用新体和新捕获
            x += std::string("fun maker(): () -> AnyRef {\n    var xs: List<") + t + "> = listOf(" + val + ")\n    return { tag = " + (newer ? "2" : "1") +
                 "; xs[0] }\n}\n"
                 "val c = maker()\n"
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
            YkSpace* sp = b7::newVmSpace();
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
                B7_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
                B7_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
                genBefore = yk_dev_generation(dev);
                B7_REQUIRE(yk_dev_set_module_sources(dev, "hot", &bf, 1u) == YK_OK);
                YkDevStatus dst = yk_dev_wait_and_poll(dev, 60000, nullptr);
                genAfter = yk_dev_generation(dev);
                applied = (dst == YK_DEV_STATUS_APPLIED);
                errMsg = yk_dev_last_error(dev) != nullptr ? yk_dev_last_error(dev) : "";
                if (!expectAllow) {
                    B7_EXPECT(dst == YK_DEV_STATUS_RESTART_REQUIRED, label + " requests restart: " + errMsg);
                    B7_EXPECT(genAfter == genBefore, label + " generation unchanged on reject");
                } else {
                    B7_EXPECT(dst == YK_DEV_STATUS_APPLIED, label + " allowed: " + errMsg);
                    B7_EXPECT(genAfter == genBefore + 1u, label + " generation advances on apply");
                }
            } else {
                B7_REQUIRE(b7::loadVm(sp, "hot", a) == YK_OK);
                YkStatus st = b7::hotReplace(sp, "hot", b);
                applied = (st == YK_OK);
                errMsg = b7::lastError(sp);
                if (!expectAllow) {
                    B7_EXPECT(st == YK_ERR_BAD_MODULE, label + " rejected: " + errMsg);
                } else {
                    B7_EXPECT(st == YK_OK, label + " allowed: " + errMsg);
                }
            }
            if (!expectAllow) {
                (service ? devErr[kind] : directErr[kind]) = errMsg;
            }
            void* val = nullptr;
            uint8_t isStr = 9u;
            uint8_t isItem = 9u;
            B7_EXPECT(yk_space_call(sp, "hot", "get", &readSig, nullptr, &val) == YK_OK, label + " get succeeds");
            B7_EXPECT(yk_space_call(sp, "hot", "isString", &testSig, &val, &isStr) == YK_OK, label + " isString succeeds");
            B7_EXPECT(yk_space_call(sp, "hot", "isItem", &testSig, &val, &isItem) == YK_OK, label + " isItem succeeds");
            int32_t tag = b7::callInt(sp, "hot", "readTag");
            if (!expectAllow) {
                B7_EXPECT(!applied && isStr == 1u && isItem == 0u, label + " keeps old String value");
                if (kind == 2 || kind == 4) {
                    B7_EXPECT(tag == 1, label + " old closure stays on old version after reject");
                }
            } else {
                B7_EXPECT(tag == 2 && isStr == 1u && isItem == 0u, label + " compatible closure enters new body (tag=2), got tag=" + std::to_string(tag));
            }
            if (dev != nullptr) {
                yk_dev_session_destroy(dev);
            }
            B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }
    for (int kind : {0, 1, 2, 4}) {
        B7_EXPECT(!directErr[kind].empty() && devErr[kind] == directErr[kind], "U01 direct and ykdev reject reason match for kind=" + std::to_string(kind) + ": [" + directErr[kind] + "] vs [" + devErr[kind] + "]");
    }

    // 热替换 B：原 D3 调用函数 List<String> -> List<Item> 改为预检静态拒绝
    {
        const std::string v1 = "namespace d3l\nclass Item(val n: Int)\nfun helper(xs: List<String>): Int = xs.size + 10\n"
                               "fun maker(): () -> Int {\n    val xs: List<String> = listOf(\"a\", \"b\")\n    return { helper(xs) }\n}\n"
                               "val c = maker()\npublic fun runOld(): Int = c()\n";
        const std::string v2 = "namespace d3l\nclass Item(val n: Int)\nfun helper(xs: List<Item>): Int = xs[0].n\n"
                               "fun maker(): () -> Int {\n    val xs: List<Item> = listOf(Item(99))\n    return { helper(xs) }\n}\n"
                               "val c = maker()\npublic fun runOld(): Int = c()\npublic fun runNew(): Int = maker()()\n";
        YkSpace* sp = b7::newVmSpace();
        B7_REQUIRE(b7::loadVm(sp, "d3l", v1) == YK_OK);
        B7_EXPECT(b7::callInt(sp, "d3l", "runOld") == 12, "U01 B initial old closure");
        B7_EXPECT(b7::hotReplace(sp, "d3l", v2) == YK_ERR_BAD_MODULE, "U01 B List<String>->List<Item> rejected statically: " + b7::lastError(sp));
        B7_EXPECT(b7::callInt(sp, "d3l", "runOld") == 12, "U01 B old closure untouched");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

/* V01：泛型推断字段、含推断字段的拆分实例、深层类型别名链，以及 Carrier.t.x 直接读取与等价正例 */
void runV01GenericDeclEvidence() {
    const char* anyT = "AnyRef";
    const YkHostFuncSig readNoArgSig{0u, 0u, nullptr, "AnyRef"};
    const YkHostFuncSig readOneArgSig{0u, 1u, &anyT, "AnyRef"};
    const YkHostFuncSig testSig{0u, 1u, &anyT, "Boolean"};
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};

    // A1：普通共享泛型 T<A, B> 推断字段 val x = a -> val x = b（对照显式标注、只换初值、Carrier.t.x 直接读取、新空间、失败重装、直接热替换与 ykdev）
    {
        auto makeHotSrc = [](bool annot, bool newer, bool addReadMethod) {
            std::string x = "namespace hot\nclass Item(val id: Int)\nclass T<A, B>(val a: A, val b: B) {\n    val x";
            if (annot) {
                x += newer ? ": B" : ": A";
            }
            x += newer ? " = b\n" : " = a\n";
            if (addReadMethod) {
                x += newer ? "    fun read(): B = x\n" : "    fun read(): A = x\n";
            }
            x += "}\nval t = T<String, Item>(\"x\", Item(1))\n";
            if (addReadMethod && newer) {
                x += "fun extract(): Item = t.read()\npublic fun get(): AnyRef = extract()\n";
            } else {
                x += "public fun get(): AnyRef = t.b\n";
            }
            return x + "public fun isString(o: AnyRef): Boolean = o is String\npublic fun isItem(o: AnyRef): Boolean = o is Item\n";
        };
        for (bool annot : {false, true}) {
            std::string tag = annot ? "A1 explicit" : "A1 inferred";
            // 新空间独立装载第二版应返回 Item
            {
                YkSpace* sp = b7::newVmSpace();
                B7_EXPECT(b7::loadVm(sp, "hot", makeHotSrc(annot, true, true)) == YK_OK, tag + " fresh load v2");
                void* val = nullptr;
                uint8_t isStr = 9u;
                uint8_t isItem = 9u;
                B7_EXPECT(yk_space_call(sp, "hot", "get", &readNoArgSig, nullptr, &val) == YK_OK, tag + " fresh get");
                B7_EXPECT(yk_space_call(sp, "hot", "isString", &testSig, &val, &isStr) == YK_OK && isStr == 0u, tag + " fresh isString==0");
                B7_EXPECT(yk_space_call(sp, "hot", "isItem", &testSig, &val, &isItem) == YK_OK && isItem == 1u, tag + " fresh isItem==1");
                B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
            }
            // 同空间直接热替换（含加方法与仅换初值）和 ykdev 均应拒绝且理由一致
            std::string hotReason;
            std::string devReason;
            for (bool addMethod : {true, false}) {
                std::string mtag = tag + (addMethod ? " +method" : " init-only");
                YkSpace* sp = b7::newVmSpace();
                std::string v1 = makeHotSrc(annot, false, false);
                std::string v2 = makeHotSrc(annot, true, addMethod);
                B7_REQUIRE(b7::loadVm(sp, "hot", v1) == YK_OK);
                YkStatus hst = b7::hotReplace(sp, "hot", v2);
                std::string err = b7::lastError(sp);
                if (addMethod) {
                    hotReason = err;
                }
                B7_EXPECT(hst == YK_ERR_BAD_MODULE, mtag + " direct hot-replace rejected (got " + std::to_string(static_cast<int>(hst)) + "): " + err);
                void* val = nullptr;
                uint8_t isStr = 9u;
                uint8_t isItem = 9u;
                B7_EXPECT(yk_space_call(sp, "hot", "get", &readNoArgSig, nullptr, &val) == YK_OK, mtag + " old get works");
                B7_EXPECT(yk_space_call(sp, "hot", "isString", &testSig, &val, &isStr) == YK_OK && isStr == 0u, mtag + " old isString==0");
                B7_EXPECT(yk_space_call(sp, "hot", "isItem", &testSig, &val, &isItem) == YK_OK && isItem == 1u, mtag + " old isItem==1");
                B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
            }
            {
                YkSpace* sp = b7::newVmSpace();
                YkDevSession* dev = yk_dev_session_create(sp, nullptr);
                std::string a = makeHotSrc(annot, false, false);
                std::string b = makeHotSrc(annot, true, true);
                YkSourceFile af{"hot.yk", a.c_str(), a.size()};
                YkSourceFile bf{"hot.yk", b.c_str(), b.size()};
                YkDevModuleSpec spec{};
                spec.module_name = "hot";
                spec.memory_files = &af;
                spec.memory_file_count = 1u;
                B7_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
                B7_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
                uint64_t g0 = yk_dev_generation(dev);
                B7_REQUIRE(yk_dev_set_module_sources(dev, "hot", &bf, 1u) == YK_OK);
                YkDevStatus dst = yk_dev_wait_and_poll(dev, 60000, nullptr);
                devReason = yk_dev_last_error(dev) != nullptr ? yk_dev_last_error(dev) : "";
                B7_EXPECT(dst == YK_DEV_STATUS_RESTART_REQUIRED && yk_dev_generation(dev) == g0, tag + " ykdev rejected: " + devReason);
                void* val = nullptr;
                uint8_t isItem = 9u;
                B7_EXPECT(yk_space_call(sp, "hot", "get", &readNoArgSig, nullptr, &val) == YK_OK && yk_space_call(sp, "hot", "isItem", &testSig, &val, &isItem) == YK_OK && isItem == 1u, tag + " ykdev keeps old value");
                yk_dev_session_destroy(dev);
                B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
            }
            B7_EXPECT(!hotReason.empty() && hotReason == devReason, tag + " direct and ykdev reject reason match: [" + hotReason + "] vs [" + devReason + "]");
            // 同空间失败重装（初始化 panic + GC）
            {
                YkSpace* sp = repSpace(false);
                std::string p1 =
                    "namespace zz\nclass Item(val id: Int)\nclass T<A, B>(val a: A, val b: B) {\n    val x" + std::string(annot ? ": A" : "") + " = a\n}\nval t = T<String, Item>(\"x\", Item(1))\nval boom: Int = panic(\"before\")\n";
                std::string p2 = "namespace zz\nclass Item(val id: Int)\nclass T<A, B>(val a: A, val b: B) {\n    val x" + std::string(annot ? ": B" : "") + " = b\n}\nval t = T<String, Item>(\"x\", Item(1))\npublic fun ok(): Int = 42\n";
                B7_EXPECT(loadBytes(sp, b7::compileVm("zz", p1)) == YK_ERR_PANIC, tag + " failed load v1");
                B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
                YkStatus st = loadBytes(sp, b7::compileVm("zz", p2));
                B7_EXPECT(st == YK_ERR_BAD_MODULE, tag + " failed reload rejected (got " + std::to_string(static_cast<int>(st)) + "): " + b7::lastError(sp));
                B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
            }
        }
        // 复核通过 Carrier.t.x 直接读取推断字段（修复前报 invalid HIR）
        {
            const std::string directSrc = "namespace zz\n"
                                          "public class Item(public val id: Int)\n"
                                          "class T<A, B>(val a: A, val b: B) {\n"
                                          "    val x = b\n"
                                          "}\n"
                                          "class Carrier(val t: T<String, Item>)\n"
                                          "val c = Carrier(T<String, Item>(\"x\", Item(7)))\n"
                                          "fun extract(holder: Carrier): Item = holder.t.x\n"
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
            B7_REQUIRE(cres != nullptr);
            bool compiled = (yk_compile_succeeded(cres) != 0);
            std::string cdiag;
            for (size_t di = 0u; di < yk_compile_diag_count(cres); ++di) {
                const YkDiagnostic* d = yk_compile_diag_at(cres, di);
                if (d != nullptr && d->message != nullptr) {
                    cdiag += d->message;
                    cdiag += "; ";
                }
            }
            B7_EXPECT(compiled, "V01 A1 Carrier.t.x direct read compiles: " + cdiag);
            if (compiled) {
                size_t bsz = 0u;
                const uint8_t* bptr = yk_compile_output_bytes(cres, &bsz);
                YkSpace* sp = b7::newVmSpace();
                YkStatus lst = yk_space_load_module(sp, bptr, bsz, nullptr, 0u);
                B7_EXPECT(lst == YK_OK, "V01 A1 Carrier.t.x direct read loads: " + b7::lastError(sp));
                if (lst == YK_OK) {
                    void* val = nullptr;
                    uint8_t isItem = 9u;
                    uint8_t isStr = 9u;
                    B7_EXPECT(yk_space_call(sp, "zz", "get", &readNoArgSig, nullptr, &val) == YK_OK, "V01 A1 Carrier.t.x get");
                    B7_EXPECT(yk_space_call(sp, "zz", "isItem", &testSig, &val, &isItem) == YK_OK && isItem == 1u, "V01 A1 Carrier.t.x isItem==1");
                    B7_EXPECT(yk_space_call(sp, "zz", "isString", &testSig, &val, &isStr) == YK_OK && isStr == 0u, "V01 A1 Carrier.t.x isString==0");
                }
                B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
            }
            yk_compile_result_destroy(cres);
        }
        // 正例：推断 val x = a 与显式 val x: A = a 等价，且允许同声明多实例共存与仅改方法体
        {
            const std::string v1 = "namespace zz\n"
                                   "public class Item(public val id: Int)\n"
                                   "class T<A, B>(val a: A, val b: B) {\n"
                                   "    val x = a\n"
                                   "    fun tag(): Int = 1\n"
                                   "}\n"
                                   "val t1 = T<String, Item>(\"x\", Item(1))\n"
                                   "val t2 = T<Item, String>(Item(2), \"y\")\n"
                                   "public fun readTag(): Int = t1.tag() + t2.tag()\n";
            const std::string v2 = "namespace zz\n"
                                   "public class Item(public val id: Int)\n"
                                   "class T<A, B>(val a: A, val b: B) {\n"
                                   "    val x: A = a\n"
                                   "    fun tag(): Int = 5\n"
                                   "}\n"
                                   "val t1 = T<String, Item>(\"x\", Item(1))\n"
                                   "val t2 = T<Item, String>(Item(2), \"y\")\n"
                                   "public fun readTag(): Int = t1.tag() + t2.tag()\n";
            YkSpace* sp = b7::newVmSpace();
            B7_EXPECT(b7::loadVm(sp, "zz", v1) == YK_OK, "V01 A1 positive multi-instance v1: " + b7::lastError(sp));
            B7_EXPECT(b7::callInt(sp, "zz", "readTag") == 2, "V01 A1 positive initial tag");
            B7_EXPECT(b7::hotReplace(sp, "zz", v2) == YK_OK, "V01 A1 inferred==explicit and method body change allowed: " + b7::lastError(sp));
            B7_EXPECT(b7::callInt(sp, "zz", "readTag") == 10, "V01 A1 positive updated tag");
            B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }

    // A2：因分派拆出的泛型实例含推断字段 val z = 2 时，改变另一字段 xs: List<String> -> List<Item> 必须在 VM、AOT 文件/字节与跨模式下拒绝
    {
        auto makeSplitSrc = [](bool newer, bool withPanic, bool explicitZ) {
            std::string listElem = newer ? "Item" : "String";
            std::string listVal = newer ? "Item(3)" : "\"a\"";
            std::string zDecl = explicitZ ? "    val z: Int = 2\n" : "    val z = 2\n";
            std::string s = "namespace zz\n"
                            "public class Item(public val n: Int)\n"
                            "fun kind(x: String): Int = 1\n"
                            "fun kind(x: AnyRef): Int = 2\n"
                            "class Split<T : AnyRef>(val v: T, val xs: List<" +
                            listElem + ">) {\n" + zDecl +
                            "    fun select(): Int = kind(v)\n"
                            "}\n"
                            "class Carrier(val t: Split<String>)\n"
                            "val force = Split<String>(\"x\", listOf(" +
                            listVal + ")).select()\n";
            if (withPanic) {
                s += "@Native(\"zz.save\")\nfun keep(o: AnyRef)\n"
                     "val saved = keep(Carrier(Split<String>(\"x\", listOf(\"abc\"))))\n"
                     "val stop: Int = panic(\"no\")\n";
            } else {
                s += "fun extract(c: Carrier): Item = c.t.xs[0]\n"
                     "public fun observed(o: AnyRef): AnyRef = extract(o as Carrier)\n"
                     "public fun isItem(o: AnyRef): Boolean = o is Item\n"
                     "public fun isString(o: AnyRef): Boolean = o is String\n";
            }
            return s;
        };
        auto b1 = b7::buildModuleFiles("v01_split1", "zz", makeSplitSrc(false, true, false));
        auto b2 = b7::buildModuleFiles("v01_split2", "zz", makeSplitSrc(true, false, false));
        auto b1Exp = b7::compileVm("zz", makeSplitSrc(false, true, true));
        auto b2Exp = b7::compileVm("zz", makeSplitSrc(true, false, true));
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
                    YkSpace* sp = (m1 == LoadMode::Vm && m2 == LoadMode::Vm) ? b7::newVmSpace() : b7::newAotSpace();
                    B7_REQUIRE(yk_space_bind_native(sp, "zz.save", nativeSave, &saveSig) == YK_OK);
                    g_saved.clear();
                    auto loadOne = [&](const b7::BuiltModule& bm, LoadMode m) {
                        if (m == LoadMode::Vm) {
                            return yk_space_load_module_file(sp, bm.ykb.string().c_str(), nullptr, 0u);
                        }
                        if (m == LoadMode::AotFile) {
                            return yk_space_load_module_file(sp, bm.ykn.string().c_str(), nullptr, 0u);
                        }
                        auto raw = b7::readBytes(bm.ykn);
                        return yk_space_load_module(sp, raw.data(), raw.size(), nullptr, 0u);
                    };
                    B7_EXPECT(loadOne(b1, m1) == YK_ERR_PANIC && g_saved.size() == 1u, tag + " first load panics");
                    if (dropAndGc) {
                        releaseAll(sp);
                    } else {
                        B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
                    }
                    YkStatus st = loadOne(b2, m2);
                    B7_EXPECT(st == YK_ERR_BAD_MODULE, tag + " incompatible split reload rejected (got " + std::to_string(static_cast<int>(st)) + "): " + b7::lastError(sp));
                    if (!dropAndGc && !g_saved.empty()) {
                        void* out = nullptr;
                        B7_EXPECT(yk_space_call(sp, "zz", "observed", &readOneArgSig, &g_saved[0], &out) != YK_OK, tag + " rejected module not callable");
                    }
                    releaseAll(sp);
                    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
                }
            }
        }
        // 显式标注 z: Int 与推断 z 应给出一致拒绝，且同版本重试与 Split<String> / Split<Item> 共存均应通过
        {
            YkSpace* sp = b7::newVmSpace();
            B7_REQUIRE(yk_space_bind_native(sp, "zz.save", nativeSave, &saveSig) == YK_OK);
            g_saved.clear();
            B7_EXPECT(loadBytes(sp, b1Exp) == YK_ERR_PANIC, "V01 A2 explicit z first load panics");
            releaseAll(sp);
            B7_EXPECT(loadBytes(sp, b2Exp) == YK_ERR_BAD_MODULE, "V01 A2 explicit z reload rejected");
            B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        {
            const std::string sameMulti = "namespace zz\n"
                                          "public class Item(public val n: Int)\n"
                                          "fun kind(x: String): Int = 1\n"
                                          "fun kind(x: AnyRef): Int = 2\n"
                                          "class Split<T : AnyRef>(val v: T, val xs: List<String>) {\n"
                                          "    val z = 2\n"
                                          "    fun select(): Int = kind(v)\n"
                                          "}\n"
                                          "val a = Split<String>(\"x\", listOf(\"a\"))\n"
                                          "val b = Split<Item>(Item(1), listOf(\"b\"))\n"
                                          "public fun ok(): Int = a.select() + b.select() + a.z\n";
            YkSpace* sp = b7::newVmSpace();
            B7_EXPECT(b7::loadVm(sp, "zz", sameMulti) == YK_OK && b7::callInt(sp, "zz", "ok") == 5, "V01 A2 positive Split<String> and Split<Item> coexist: " + b7::lastError(sp));
            B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }

    // A3：深层类型别名链（1 层与 34 层及 40 层）不得被共同占位符 <depth> 掩盖；等价别名重构应通过
    {
        auto makeAliasSrc = [](int depth, const std::string& elemType, bool isSecond, bool extraAliasLayer) {
            int count = depth + (extraAliasLayer ? 1 : 0);
            std::string s = "namespace zz\nclass Item(val id: Int)\ntypealias A0 = List<" + elemType + ">\n";
            for (int i = 1; i < count; ++i) {
                s += "typealias A" + std::to_string(i) + " = A" + std::to_string(i - 1) + "\n";
            }
            s += "class T<X>(val xs: A" + std::to_string(count - 1) + ")\nclass Hold(val a: T<String>)\n";
            s += isSecond ? "public fun ok(): Int = 42\n" : "val boom: Int = panic(\"before\")\n";
            return s;
        };
        for (int depth : {1, 34, 40}) {
            std::string tag = "V01 A3 alias depth=" + std::to_string(depth);
            YkSpace* sp = repSpace(false);
            B7_EXPECT(loadBytes(sp, b7::compileVm("zz", makeAliasSrc(depth, "String", false, false))) == YK_ERR_PANIC, tag + " first load panics");
            B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
            YkStatus st = loadBytes(sp, b7::compileVm("zz", makeAliasSrc(depth, "Item", true, false)));
            B7_EXPECT(st == YK_ERR_BAD_MODULE, tag + " alias change rejected (got " + std::to_string(static_cast<int>(st)) + "): " + b7::lastError(sp));
            // 正例：增加等价别名层但底层仍为 List<String> 应允许重装
            YkStatus stOk = loadBytes(sp, b7::compileVm("zz", makeAliasSrc(depth, "String", true, true)));
            B7_EXPECT(stOk == YK_OK, tag + " equivalent deeper alias allowed: " + b7::lastError(sp));
            B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        // 循环别名必须明确编译报错
        {
            const std::string cyc = "namespace zz\ntypealias C0 = C1\ntypealias C1 = C0\nclass T<X>(val xs: C0)\nval hold = T<Int>(panic(\"x\"))\n";
            YkSourceFile sf{"cyc.yk", cyc.c_str(), cyc.size()};
            YkCompileModuleOptions mopts{};
            mopts.module_name = "zz";
            mopts.files = &sf;
            mopts.file_count = 1u;
            mopts.mode = YK_COMPILE_BYTECODE;
            mopts.arch = YK_ARCH_X64;
            YkCompileResult* res = yk_compile_module(&mopts);
            B7_REQUIRE(res != nullptr);
            B7_EXPECT(!yk_compile_succeeded(res), "V01 A3 cyclic typealias fails compilation");
            std::string allDiags;
            for (size_t di = 0u; di < yk_compile_diag_count(res); ++di) {
                const YkDiagnostic* d = yk_compile_diag_at(res, di);
                if (d != nullptr && d->message != nullptr) {
                    allDiags += d->message;
                    allDiags += "\n";
                }
            }
            B7_EXPECT(allDiags.find("cyclic") != std::string::npos, "V01 A3 cyclic typealias diagnostic: " + allDiags);
            yk_compile_result_destroy(res);
        }
    }
}

} // namespace

int runBatch7rRepTests() {
    int before = b7::failures();
    runPrecheckOnly();
    runInitFailure(false);
    runInitFailure(true);
    runAotForms();
    runCandidateNewType();
    runLogicalReloadU01();
    runLogicalHotSwapAndDevU01();
    runV01GenericDeclEvidence();
    int n = b7::failures() - before;
    std::cerr << "[batch7r] representation failures: " << n << "\n";
    return n;
}
