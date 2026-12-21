#include "batch7_common.hpp"
#include "batch7_tests.h"

/* S01：失败实例的对象经任何路径执行成员代码，都按对象所属实例执行；名义类型身份不变，只读写对象自身字段仍可用 */

namespace {

const char* const kRetrySrc = R"(namespace b7i

@Native("b7i.fail")
val FAIL: Boolean

@Native("b7i.save")
fun save(o: AnyRef)

public interface Reader {
    fun read(): Int
}

public class Probe(public var field: Int) : Reader {
    public override fun read(): Int = code
    public fun direct(): Int = code
    public fun pure(): Int = field * 2
    public val current: Int
        get() = code
    public var tracked: Int = 0
        get() = code + field
        set(v) {
            code = v
        }
}

var code: Int = 42
val ready = setup()

fun setup(): Int {
    if (FAIL) {
        save(Probe(5))
        panic("first load")
    }
    return code
}

public fun viaInterface(obj: AnyRef): Int = (obj as Reader).read()
public fun viaClass(obj: AnyRef): Int = (obj as Probe).read()
public fun viaDirect(obj: AnyRef): Int = (obj as Probe).direct()
public fun viaPure(obj: AnyRef): Int = (obj as Probe).pure()
public fun viaGetter(obj: AnyRef): Int = (obj as Probe).current
public fun viaSetter(obj: AnyRef): Int {
    (obj as Probe).tracked = 7
    return code
}
public fun viaField(obj: AnyRef): Int = (obj as Probe).field
public fun viaRef(obj: AnyRef): () -> Int = (obj as Probe)::direct
public fun isProbe(obj: AnyRef): Boolean = obj is Probe
public fun fresh(): Int = Probe(1).direct()
)";

const char* const kUserSrc = R"(namespace b7iu

import b7i.*

public fun crossDirect(obj: AnyRef): Int = (obj as Probe).direct()
public fun crossPure(obj: AnyRef): Int = (obj as Probe).pure()
)";

enum class Mode {
    VmBytes,
    AotFile,
    AotBytes
};

const char* modeName(Mode m) {
    return m == Mode::VmBytes ? "vm" : (m == Mode::AotFile ? "aot-file" : "aot-bytes");
}

void* g_saved = nullptr;

void nativeSave(YkSpace* sp, void* args, void*) {
    std::memcpy(&g_saved, args, sizeof(g_saved));
    B7_REQUIRE(yk_root_add(sp, g_saved) == YK_OK);
}

int32_t callWithObj(YkSpace* sp, const char* mod, const char* fn, void* obj, YkStatus* outSt) {
    const char* anyT = "AnyRef";
    const YkHostFuncSig sig{0u, 1u, &anyT, "Int"};
    int32_t r = -1;
    *outSt = yk_space_call(sp, mod, fn, &sig, &obj, &r);
    return *outSt == YK_OK ? r : -1;
}

YkStatus loadRetry(YkSpace* sp, Mode mode, const b7::BuiltModule& bm, const std::vector<uint8_t>& bytes) {
    if (mode == Mode::AotFile) {
        return yk_space_load_module_file(sp, bm.ykn.string().c_str(), nullptr, 0u);
    }
    return yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
}

void runFailedInstanceRouting(Mode mode, const b7::BuiltModule& bm) {
    std::string label = std::string("S01 ") + modeName(mode);
    YkSpace* sp = (mode == Mode::VmBytes) ? b7::newVmSpace() : b7::newAotSpace();
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    B7_REQUIRE(yk_space_bind_native(sp, "b7i.save", nativeSave, &saveSig) == YK_OK);
    std::vector<uint8_t> bytes = b7::readBytes(mode == Mode::VmBytes ? bm.ykb : bm.ykn);
    g_saved = nullptr;
    for (int k = 1; k >= 0; --k) {
        uint8_t flag = static_cast<uint8_t>(k);
        B7_REQUIRE(yk_space_provide_val(sp, "b7i.fail", "Boolean", &flag, 1u) == YK_OK);
        YkStatus st = loadRetry(sp, mode, bm, bytes);
        B7_REQUIRE(st == (k != 0 ? YK_ERR_PANIC : YK_OK));
        B7_REQUIRE(g_saved != nullptr);
        B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
    }
    void* old = g_saved;
    YkStatus st = YK_OK;
    B7_EXPECT(b7::callInt(sp, "b7i", "fresh") == 42, label + " reloaded instance works");

    const char* panicking[] = {"viaInterface", "viaClass", "viaDirect", "viaGetter", "viaSetter"};
    for (const char* fn : panicking) {
        int32_t r = callWithObj(sp, "b7i", fn, old, &st);
        B7_EXPECT(st == YK_ERR_PANIC && r == -1, label + " " + fn + " on failed-instance object panics");
        B7_EXPECT(b7::lastError(sp).find("failed module 'b7i'") != std::string::npos, label + " " + fn + " diagnostic names failed module");
    }
    B7_EXPECT(callWithObj(sp, "b7i", "viaPure", old, &st) == 10 && st == YK_OK, label + " pure member runs on the failed instance's object");
    B7_EXPECT(callWithObj(sp, "b7i", "viaField", old, &st) == 5 && st == YK_OK, label + " own field read stays available");
    {
        const YkHostFuncSig boolSig{0u, 1u, &anyT, "Boolean"};
        uint8_t isProbe = 0u;
        B7_EXPECT(yk_space_call(sp, "b7i", "isProbe", &boolSig, &old, &isProbe) == YK_OK && isProbe == 1u, label + " nominal type identity unchanged");
    }
    {
        const YkHostFuncSig refSig{0u, 1u, &anyT, "Fn()->Int"};
        YkClosure* c = nullptr;
        B7_EXPECT(yk_space_call(sp, "b7i", "viaRef", &refSig, &old, &c) == YK_OK && c != nullptr, label + " bound member reference created");
        if (c != nullptr) {
            const YkHostFuncSig callSig{0u, 0u, nullptr, "Int"};
            int32_t r = -1;
            B7_EXPECT(yk_closure_call(sp, c, &callSig, nullptr, &r) == YK_ERR_PANIC, label + " bound member reference runs in the object's instance");
        }
    }
    int32_t r = -1;
    B7_EXPECT(yk_space_call_method(sp, "b7i.Probe", old, "direct", 0u, nullptr, "Int", nullptr, &r) == YK_ERR_PANIC, label + " host method entry");
    B7_EXPECT(yk_space_get_prop(sp, "b7i.Probe", old, "current", "Int", &r) == YK_ERR_PANIC, label + " host property getter");
    int32_t seven = 7;
    B7_EXPECT(yk_space_set_prop(sp, "b7i.Probe", old, "tracked", "Int", &seven) == YK_ERR_PANIC, label + " host property setter");
    r = -1;
    B7_EXPECT(yk_space_call_method(sp, "b7i.Probe", old, "pure", 0u, nullptr, "Int", nullptr, &r) == YK_OK && r == 10, label + " host pure method on failed-instance object");
    r = -1;
    B7_EXPECT(yk_space_get_prop(sp, "b7i.Probe", old, "field", "Int", &r) == YK_OK && r == 5, label + " host plain field property");
    B7_EXPECT(b7::callInt(sp, "b7i", "fresh") == 42, label + " active instance state untouched (code still 42)");

    const char* intT = "Int";
    int32_t three = 3;
    void* created = nullptr;
    B7_EXPECT(yk_space_construct(sp, "b7i.Probe", 1u, &intT, &three, &created) == YK_OK && created != nullptr, label + " host construct entry");
    if (created != nullptr) {
        B7_REQUIRE(yk_root_add(sp, created) == YK_OK);
        B7_EXPECT(callWithObj(sp, "b7i", "viaClass", created, &st) == 42 && st == YK_OK, label + " constructed object belongs to the active instance");
        r = -1;
        B7_EXPECT(yk_space_call_method(sp, "b7i.Probe", created, "direct", 0u, nullptr, "Int", nullptr, &r) == YK_OK && r == 42, label + " host method on active object");
        B7_REQUIRE(yk_root_remove(sp, created) == YK_OK);
    }

    if (mode == Mode::VmBytes) {
        auto user = b7::compileVmWithDep("b7iu", kUserSrc, "b7i", kRetrySrc);
        B7_REQUIRE(yk_space_load_module(sp, user.data(), user.size(), nullptr, 0u) == YK_OK);
        B7_EXPECT(callWithObj(sp, "b7iu", "crossDirect", old, &st) == -1 && st == YK_ERR_PANIC, label + " cross-module direct member call");
        B7_EXPECT(callWithObj(sp, "b7iu", "crossPure", old, &st) == 10 && st == YK_OK, label + " cross-module pure member call");
    }
    B7_REQUIRE(yk_root_remove(sp, old) == YK_OK);
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* 失败的热替换候选中逃逸的对象同样按其所属（失败）版本执行成员 */
void runFailedCandidateObjects() {
    std::string label = "S01 failed candidate";
    YkSpace* sp = b7::newVmSpace();
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    B7_REQUIRE(yk_space_bind_native(sp, "b7c1.save", nativeSave, &saveSig) == YK_OK);
    std::string v1 = "namespace b7c1\n\n@Native(\"b7c1.save\")\nfun save(o: AnyRef)\n\npublic class Cell(public var v: Int) {\n    public fun get(): Int = code + v\n    public fun twice(): Int = v * 2\n}\nvar code: Int = 100\n"
                     "public fun viaGet(o: AnyRef): Int = (o as Cell).get()\npublic fun viaTwice(o: AnyRef): Int = (o as Cell).twice()\n";
    B7_REQUIRE(b7::loadVm(sp, "b7c1", v1) == YK_OK);
    g_saved = nullptr;
    std::string v2 = "namespace b7c1\n\n@Native(\"b7c1.save\")\nfun save(o: AnyRef)\n\npublic class Cell(public var v: Int) {\n    public fun get(): Int = code + v + 1000\n    public fun twice(): Int = v * 3\n}\nvar code: Int = 100\n"
                     "public fun viaGet(o: AnyRef): Int = (o as Cell).get()\npublic fun viaTwice(o: AnyRef): Int = (o as Cell).twice()\nval escaped = save(Cell(4))\nval bad: Int = panic(\"rollback\")\n";
    B7_EXPECT(b7::hotReplace(sp, "b7c1", v2) == YK_ERR_PANIC && g_saved != nullptr, label + " candidate object escaped");
    YkStatus st = YK_OK;
    if (g_saved != nullptr) {
        B7_EXPECT(callWithObj(sp, "b7c1", "viaGet", g_saved, &st) == -1 && st == YK_ERR_PANIC, label + " state access through active code panics");
        B7_EXPECT(callWithObj(sp, "b7c1", "viaTwice", g_saved, &st) == 12 && st == YK_OK, label + " pure member runs the candidate's own code");
        B7_REQUIRE(yk_root_remove(sp, g_saved) == YK_OK);
    }
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

} // namespace

int runBatch7InstanceTests() {
    int before = b7::failures();
    b7::BuiltModule bm = b7::buildModuleFiles("instance", "b7i", kRetrySrc);
    for (Mode m : {Mode::VmBytes, Mode::AotFile, Mode::AotBytes}) {
        runFailedInstanceRouting(m, bm);
    }
    runFailedCandidateObjects();
    int n = b7::failures() - before;
    std::cerr << "[batch7] S01 instance failures: " << n << "\n";
    return n;
}
