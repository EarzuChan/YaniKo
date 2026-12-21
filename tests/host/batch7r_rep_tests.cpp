#include "batch7_common.hpp"
#include "batch7r_tests.h"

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

} // namespace

int runBatch7rRepTests() {
    int before = b7::failures();
    runPrecheckOnly();
    runInitFailure(false);
    runInitFailure(true);
    runAotForms();
    runCandidateNewType();
    int n = b7::failures() - before;
    std::cerr << "[batch7r] representation failures: " << n << "\n";
    return n;
}
