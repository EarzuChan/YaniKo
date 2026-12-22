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

    std::string directErr[2];
    std::string devErr[2];

    for (bool service : {false, true}) {
        for (int kind = 0; kind < 5; ++kind) {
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
                if (kind < 2) {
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
                if (kind < 2) {
                    B7_EXPECT(st == YK_ERR_BAD_MODULE, label + " rejected: " + errMsg);
                } else {
                    B7_EXPECT(st == YK_OK, label + " allowed: " + errMsg);
                }
            }
            if (kind < 2) {
                (service ? devErr[kind] : directErr[kind]) = errMsg;
            }
            void* val = nullptr;
            uint8_t isStr = 9u;
            uint8_t isItem = 9u;
            B7_EXPECT(yk_space_call(sp, "hot", "get", &readSig, nullptr, &val) == YK_OK, label + " get succeeds");
            B7_EXPECT(yk_space_call(sp, "hot", "isString", &testSig, &val, &isStr) == YK_OK, label + " isString succeeds");
            B7_EXPECT(yk_space_call(sp, "hot", "isItem", &testSig, &val, &isItem) == YK_OK, label + " isItem succeeds");
            int32_t tag = b7::callInt(sp, "hot", "readTag");
            if (kind < 2) {
                B7_EXPECT(!applied && isStr == 1u && isItem == 0u, label + " keeps old String value");
            } else if (kind == 2 || kind == 4) {
                B7_EXPECT(tag == 1 && isStr == 1u && isItem == 0u, label + " old closure keeps old body (tag=1) and old String capture, got tag=" + std::to_string(tag));
                void* fval = nullptr;
                uint8_t fStr = 9u;
                uint8_t fItem = 9u;
                B7_EXPECT(yk_space_call(sp, "hot", "makeFresh", &readSig, nullptr, &fval) == YK_OK, label + " new closure succeeds");
                B7_EXPECT(yk_space_call(sp, "hot", "isString", &testSig, &fval, &fStr) == YK_OK && fStr == 0u, label + " new closure element is not String");
                B7_EXPECT(yk_space_call(sp, "hot", "isItem", &testSig, &fval, &fItem) == YK_OK && fItem == 1u, label + " new closure element is Item");
                B7_EXPECT(b7::callInt(sp, "hot", "readTag") == 2, label + " new closure runs new body (tag=2)");
            } else if (kind == 3) {
                B7_EXPECT(tag == 2 && isStr == 1u && isItem == 0u, label + " compatible closure enters new body (tag=2), got tag=" + std::to_string(tag));
            }
            if (dev != nullptr) {
                yk_dev_session_destroy(dev);
            }
            B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }
    for (int kind = 0; kind < 2; ++kind) {
        B7_EXPECT(!directErr[kind].empty() && devErr[kind] == directErr[kind], "U01 direct and ykdev reject reason match for kind=" + std::to_string(kind) + ": [" + directErr[kind] + "] vs [" + devErr[kind] + "]");
    }

    // D3：不兼容旧闭包调用的函数从 List<String> 改为 List<Item> 时，旧闭包继续调用旧实现
    {
        const std::string v1 = "namespace d3l\nclass Item(val n: Int)\nfun helper(xs: List<String>): Int = xs.size + 10\n"
                               "fun maker(): () -> Int {\n    val xs: List<String> = listOf(\"a\", \"b\")\n    return { helper(xs) }\n}\n"
                               "val c = maker()\npublic fun runOld(): Int = c()\n";
        const std::string v2 = "namespace d3l\nclass Item(val n: Int)\nfun helper(xs: List<Item>): Int = xs[0].n\n"
                               "fun maker(): () -> Int {\n    val xs: List<Item> = listOf(Item(99))\n    return { helper(xs) }\n}\n"
                               "val c = maker()\npublic fun runOld(): Int = c()\npublic fun runNew(): Int = maker()()\n";
        YkSpace* sp = b7::newVmSpace();
        B7_REQUIRE(b7::loadVm(sp, "d3l", v1) == YK_OK);
        B7_EXPECT(b7::callInt(sp, "d3l", "runOld") == 12, "U01 D3 initial old closure");
        B7_EXPECT(b7::hotReplace(sp, "d3l", v2) == YK_OK, "U01 D3 hot-replace allowed: " + b7::lastError(sp));
        B7_EXPECT(b7::callInt(sp, "d3l", "runOld") == 12, "U01 D3 old closure keeps calling old helper(List<String>)");
        B7_EXPECT(b7::callInt(sp, "d3l", "runNew") == 99, "U01 D3 new closure calls new helper(List<Item>)");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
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
    int n = b7::failures() - before;
    std::cerr << "[batch7r] representation failures: " << n << "\n";
    return n;
}
