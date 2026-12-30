#include "host_support.hpp"
#include "host_groups.h"

/*
 * S01（按 D9 更新）：失败实例的对象经任何路径都不能执行成员代码（包括不访问模块状态的成员），也不改道到同名活跃实例；
 * 名义类型身份不变，读写对象自身字段仍可用
 */

namespace {

const char* const kRetrySrc = R"(namespace host_i

@Native("host_i.fail")
internal val FAIL: Boolean

@Native("host_i.save")
internal fun save(o: AnyRef)

public interface Reader {
    internal fun read(): Int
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

internal var code: Int = 42
internal val ready = setup()

internal fun setup(): Int {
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

const char* const kUserSrc = R"(namespace host_iu

import host_i.*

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
    HOST_REQUIRE(yk_root_add(sp, g_saved) == YK_OK);
}

int32_t callWithObj(YkSpace* sp, const char* mod, const char* fn, void* obj, YkStatus* outSt) {
    const char* anyT = "AnyRef";
    const YkHostFuncSig sig{0u, 1u, &anyT, "Int"};
    int32_t r = -1;
    *outSt = yk_space_call(sp, mod, fn, &sig, &obj, &r);
    return *outSt == YK_OK ? r : -1;
}

YkStatus loadRetry(YkSpace* sp, Mode mode, const hosttest::BuiltModule& bm, const std::vector<uint8_t>& bytes) {
    if (mode == Mode::AotFile) {
        return yk_space_load_module_file(sp, bm.ykn.string().c_str(), nullptr, 0u);
    }
    return yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
}

void runFailedInstanceRouting(Mode mode, const hosttest::BuiltModule& bm) {
    std::string label = std::string("S01 ") + modeName(mode);
    YkSpace* sp = (mode == Mode::VmBytes) ? hosttest::newVmSpace() : hosttest::newAotSpace();
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    HOST_REQUIRE(yk_space_bind_native(sp, "host_i.save", nativeSave, &saveSig) == YK_OK);
    std::vector<uint8_t> bytes = hosttest::readBytes(mode == Mode::VmBytes ? bm.ykb : bm.ykn);
    g_saved = nullptr;
    for (int k = 1; k >= 0; --k) {
        uint8_t flag = static_cast<uint8_t>(k);
        HOST_REQUIRE(yk_space_provide_val(sp, "host_i.fail", "Boolean", &flag, 1u) == YK_OK);
        YkStatus st = loadRetry(sp, mode, bm, bytes);
        HOST_REQUIRE(st == (k != 0 ? YK_ERR_PANIC : YK_OK));
        HOST_REQUIRE(g_saved != nullptr);
        HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
    }
    void* old = g_saved;
    YkStatus st = YK_OK;
    HOST_EXPECT(hosttest::callInt(sp, "host_i", "fresh") == 42, label + " reloaded instance works");

    const char* panicking[] = {"viaInterface", "viaClass", "viaDirect", "viaGetter", "viaSetter", "viaPure"};
    for (const char* fn : panicking) {
        int32_t r = callWithObj(sp, "host_i", fn, old, &st);
        HOST_EXPECT(st == YK_ERR_PANIC && r == -1, label + " " + fn + " on failed-instance object panics");
        HOST_EXPECT(hosttest::lastError(sp).find("failed module 'host_i'") != std::string::npos, label + " " + fn + " diagnostic names failed module");
    }
    HOST_EXPECT(callWithObj(sp, "host_i", "viaField", old, &st) == 5 && st == YK_OK, label + " own field read stays available");
    {
        const YkHostFuncSig boolSig{0u, 1u, &anyT, "Boolean"};
        uint8_t isProbe = 0u;
        HOST_EXPECT(yk_space_call(sp, "host_i", "isProbe", &boolSig, &old, &isProbe) == YK_OK && isProbe == 1u, label + " nominal type identity unchanged");
    }
    {
        const YkHostFuncSig refSig{0u, 1u, &anyT, "Fn()->Int"};
        YkClosure* c = nullptr;
        HOST_EXPECT(yk_space_call(sp, "host_i", "viaRef", &refSig, &old, &c) == YK_OK && c != nullptr, label + " bound member reference created");
        if (c != nullptr) {
            const YkHostFuncSig callSig{0u, 0u, nullptr, "Int"};
            int32_t r = -1;
            HOST_EXPECT(yk_closure_call(sp, c, &callSig, nullptr, &r) == YK_ERR_PANIC, label + " bound member reference runs in the object's instance");
        }
    }
    int32_t r = -1;
    HOST_EXPECT(yk_space_call_method(sp, "host_i.Probe", old, "direct", 0u, nullptr, "Int", nullptr, &r) == YK_ERR_PANIC, label + " host method entry");
    HOST_EXPECT(yk_space_get_prop(sp, "host_i.Probe", old, "current", "Int", &r) == YK_ERR_PANIC, label + " host property getter");
    int32_t seven = 7;
    HOST_EXPECT(yk_space_set_prop(sp, "host_i.Probe", old, "tracked", "Int", &seven) == YK_ERR_PANIC, label + " host property setter");
    r = -1;
    HOST_EXPECT(yk_space_call_method(sp, "host_i.Probe", old, "pure", 0u, nullptr, "Int", nullptr, &r) == YK_ERR_PANIC, label + " host pure method on failed-instance object panics (D9)");
    r = -1;
    HOST_EXPECT(yk_space_get_prop(sp, "host_i.Probe", old, "field", "Int", &r) == YK_OK && r == 5, label + " host plain field property");
    HOST_EXPECT(hosttest::callInt(sp, "host_i", "fresh") == 42, label + " active instance state untouched (code still 42)");

    const char* intT = "Int";
    int32_t three = 3;
    void* created = nullptr;
    HOST_EXPECT(yk_space_construct(sp, "host_i.Probe", 1u, &intT, &three, &created) == YK_OK && created != nullptr, label + " host construct entry");
    if (created != nullptr) {
        HOST_REQUIRE(yk_root_add(sp, created) == YK_OK);
        HOST_EXPECT(callWithObj(sp, "host_i", "viaClass", created, &st) == 42 && st == YK_OK, label + " constructed object belongs to the active instance");
        r = -1;
        HOST_EXPECT(yk_space_call_method(sp, "host_i.Probe", created, "direct", 0u, nullptr, "Int", nullptr, &r) == YK_OK && r == 42, label + " host method on active object");
        HOST_REQUIRE(yk_root_remove(sp, created) == YK_OK);
    }

    if (mode == Mode::VmBytes) {
        auto user = hosttest::compileVmWithDep("host_iu", kUserSrc, "host_i", kRetrySrc);
        HOST_REQUIRE(yk_space_load_module(sp, user.data(), user.size(), nullptr, 0u) == YK_OK);
        HOST_EXPECT(callWithObj(sp, "host_iu", "crossDirect", old, &st) == -1 && st == YK_ERR_PANIC, label + " cross-module direct member call");
        HOST_EXPECT(callWithObj(sp, "host_iu", "crossPure", old, &st) == -1 && st == YK_ERR_PANIC, label + " cross-module pure member call panics (D9)");
    }
    HOST_REQUIRE(yk_root_remove(sp, old) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* 失败的热替换候选中逃逸的本批类实例同样失去执行资格（D9），既不执行候选代码也不改道到活跃版本 */
void runFailedCandidateObjects() {
    std::string label = "S01 failed candidate";
    YkSpace* sp = hosttest::newVmSpace();
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    HOST_REQUIRE(yk_space_bind_native(sp, "host_c1.save", nativeSave, &saveSig) == YK_OK);
    std::string v1 =
        "namespace host_c1\n\n@Native(\"host_c1.save\")\ninternal fun save(o: AnyRef)\n\npublic class Cell(public var v: Int) {\n    public fun get(): Int = code + v\n    public fun twice(): Int = v * 2\n}\ninternal var code: Int = 100\n"
        "public fun viaGet(o: AnyRef): Int = (o as Cell).get()\npublic fun viaTwice(o: AnyRef): Int = (o as Cell).twice()\n";
    HOST_REQUIRE(hosttest::loadVm(sp, "host_c1", v1) == YK_OK);
    g_saved = nullptr;
    std::string v2 = "namespace host_c1\n\n@Native(\"host_c1.save\")\ninternal fun save(o: AnyRef)\n\npublic class Cell(public var v: Int) {\n    public fun get(): Int = code + v + 1000\n    public fun twice(): Int = v * 3\n}\ninternal "
                     "var code: Int = 100\n"
                     "public fun viaGet(o: AnyRef): Int = (o as Cell).get()\npublic fun viaTwice(o: AnyRef): Int = (o as Cell).twice()\ninternal val escaped = save(Cell(4))\ninternal val bad: Int = panic(\"rollback\")\n";
    HOST_EXPECT(hosttest::hotReplace(sp, "host_c1", v2) == YK_ERR_PANIC && g_saved != nullptr, label + " candidate object escaped");
    YkStatus st = YK_OK;
    if (g_saved != nullptr) {
        HOST_EXPECT(callWithObj(sp, "host_c1", "viaGet", g_saved, &st) == -1 && st == YK_ERR_PANIC, label + " state access through active code panics");
        HOST_EXPECT(callWithObj(sp, "host_c1", "viaTwice", g_saved, &st) == -1 && st == YK_ERR_PANIC, label + " pure member of a failed candidate's object panics (D9)");
        HOST_REQUIRE(yk_root_remove(sp, g_saved) == YK_OK);
    }
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

} // namespace

int runRetirementTests() {
    int before = hosttest::failures();
    hosttest::BuiltModule bm = hosttest::buildModuleFiles("instance", "host_i", kRetrySrc);
    for (Mode m : {Mode::VmBytes, Mode::AotFile, Mode::AotBytes}) {
        runFailedInstanceRouting(m, bm);
    }
    runFailedCandidateObjects();
    int n = hosttest::failures() - before;
    std::cerr << "[host] S01 instance failures: " << n << "\n";
    return n;
}
