#include "host_support.hpp"
#include "host_groups.h"

/*
 * D9 / T01 / T03：先判执行资格再选目标。失败装载与失败候选的对象不能执行任何成员（含 inline、接口默认方法、访问器、成员引用与宿主入口），
 * 名义类型、身份、直接字段与类未覆盖的默认成员不受影响；顶层与扩展函数按自身所属模块执行；成功替换后兼容旧闭包保留捕获并进入新实现
 */

namespace {

const char* const kEligSrc = R"(namespace host_e

@Native("host_e.fail")
internal val FAIL: Boolean

@Native("host_e.save")
internal fun save(o: AnyRef)

public interface Reader {
    internal fun read(): Int
    internal fun describe(): Int = 500
}

public class Probe(public var field: Int) : Reader {
    public override fun read(): Int = code
    public fun direct(): Int = code
    public fun pure(): Int = field * 2
    public inline fun expanded(): Int = code
    public inline fun local(): Int = field
    public inline fun indirect(): Int = helper()
    public val current: Int
        get() = code
    public var tracked: Int = 0
        get() = code + field
        set(v) {
            code = v
        }
}

public data class Pt(public val x: Int)

public class Plain(public val v: Int)

@PublishedApi
internal fun helper(): Int = code

@PublishedApi
internal var code: Int = 42

internal val ready = setup()

internal fun setup(): Int {
    if (FAIL) {
        save(Probe(5))
        val f: () -> Int = { code }
        save(f)
        save(object : Reader {
            internal override fun read(): Int = 7
        })
        save(Pt(3))
        save(Plain(4))
        panic("first load")
    }
    return code
}

public fun viaInterface(o: AnyRef): Int = (o as Reader).read()
public fun viaDefault(o: AnyRef): Int = (o as Reader).describe()
public fun viaClass(o: AnyRef): Int = (o as Probe).read()
public fun viaDirect(o: AnyRef): Int = (o as Probe).direct()
public fun viaPure(o: AnyRef): Int = (o as Probe).pure()
public fun viaInline(o: AnyRef): Int = (o as Probe).expanded()
public fun viaInlineLocal(o: AnyRef): Int = (o as Probe).local()
public fun viaInlineHelper(o: AnyRef): Int = (o as Probe).indirect()
public fun viaGetter(o: AnyRef): Int = (o as Probe).current
public fun viaSetter(o: AnyRef): Int {
    (o as Probe).tracked = 7
    return code
}
public fun viaField(o: AnyRef): Int = (o as Probe).field
public fun viaFieldWrite(o: AnyRef): Int {
    val p = o as Probe
    p.field = p.field + 1
    return p.field
}
public fun viaBoundRef(o: AnyRef): () -> Int = (o as Probe)::direct
public fun viaUnboundRef(o: AnyRef): Int {
    val f = Probe::pure
    return f(o as Probe)
}
internal fun Probe.ext(): Int = code
internal fun Probe.extField(): Int = field
public fun viaExt(o: AnyRef): Int = (o as Probe).ext()
public fun viaExtField(o: AnyRef): Int = (o as Probe).extField()
public fun isProbe(o: AnyRef): Boolean = o is Probe
public fun same(a: AnyRef, b: AnyRef): Boolean = a === b
public fun callFn(f: () -> Int): Int = f()
public fun dataX(o: AnyRef): Int = (o as Pt).x
public fun dataStrLen(o: AnyRef): Int = (o as Pt).toString().length
public fun dataEq(o: AnyRef): Boolean = (o as Pt) == Pt(3)
public fun plainStrLen(o: AnyRef): Int = o.toString().length
public fun plainHash(o: AnyRef): Int = o.hashCode()
public fun fresh(): Int = Probe(1).direct()
)";

const char* const kEligUserSrc = R"(namespace host_eu

import host_e.*

public fun crossDirect(o: AnyRef): Int = (o as Probe).direct()
public fun crossPure(o: AnyRef): Int = (o as Probe).pure()
public fun crossInline(o: AnyRef): Int = (o as Probe).expanded()
internal fun Probe.uext(): Int = field + 100
public fun crossExt(o: AnyRef): Int = (o as Probe).uext()
)";

enum class Form {
    Vm,
    AotFile,
    AotBytes
};

const char* formName(Form f) {
    return f == Form::Vm ? "vm" : (f == Form::AotFile ? "aot-file" : "aot-bytes");
}

std::vector<void*> g_saved;

void nativeSave(YkSpace* sp, void* args, void*) {
    void* obj = nullptr;
    std::memcpy(&obj, args, sizeof(obj));
    HOST_REQUIRE(yk_root_add(sp, obj) == YK_OK);
    g_saved.push_back(obj);
}

int32_t callObj(YkSpace* sp, const char* mod, const char* fn, void* obj, YkStatus* outSt) {
    const char* anyT = "AnyRef";
    const YkHostFuncSig sig{0u, 1u, &anyT, "Int"};
    int32_t r = -1;
    *outSt = yk_space_call(sp, mod, fn, &sig, &obj, &r);
    return *outSt == YK_OK ? r : -1;
}

int callBoolObj(YkSpace* sp, const char* mod, const char* fn, void* a, void* b, YkStatus* outSt) {
    const char* types[2] = {"AnyRef", "AnyRef"};
    const YkHostFuncSig sig{0u, b != nullptr ? 2u : 1u, types, "Boolean"};
    void* args[2] = {a, b};
    uint8_t r = 0xFFu;
    *outSt = yk_space_call(sp, mod, fn, &sig, args, &r);
    return *outSt == YK_OK ? static_cast<int>(r) : -1;
}

YkStatus loadForm(YkSpace* sp, Form form, const hosttest::BuiltModule& bm) {
    if (form == Form::AotFile) {
        return yk_space_load_module_file(sp, bm.ykn.string().c_str(), nullptr, 0u);
    }
    std::vector<uint8_t> bytes = hosttest::readBytes(form == Form::Vm ? bm.ykb : bm.ykn);
    return yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
}

/* 期望值由 LANG §4.1 推出：失败来源的对象只能做名义类型、身份、直接字段与默认成员操作 */
void expectFailedSourceObjects(YkSpace* sp, const std::string& label) {
    HOST_REQUIRE(g_saved.size() == 5u);
    void* probe = g_saved[0];
    void* fnObj = g_saved[1];
    void* anon = g_saved[2];
    void* pt = g_saved[3];
    void* plain = g_saved[4];
    YkStatus st = YK_OK;

    const char* panics[] = {"viaInterface", "viaDefault", "viaClass", "viaDirect", "viaPure", "viaInline", "viaInlineLocal", "viaInlineHelper", "viaGetter", "viaSetter", "viaUnboundRef"};
    for (const char* fn : panics) {
        int32_t r = callObj(sp, "host_e", fn, probe, &st);
        HOST_EXPECT(st == YK_ERR_PANIC && r == -1, label + " " + fn + " on failed-source object panics");
        HOST_EXPECT(hosttest::lastError(sp).find("cannot call member") != std::string::npos && hosttest::lastError(sp).find("failed module 'host_e'") != std::string::npos,
                    label + " " + fn + " is refused by the member eligibility check before touching module state: " + hosttest::lastError(sp));
    }
    HOST_EXPECT(callObj(sp, "host_e", "viaField", probe, &st) == 5 && st == YK_OK, label + " direct field read");
    HOST_EXPECT(callObj(sp, "host_e", "viaFieldWrite", probe, &st) == 6 && st == YK_OK, label + " direct field write");
    HOST_EXPECT(callObj(sp, "host_e", "viaExt", probe, &st) == 42 && st == YK_OK, label + " extension function runs in its own (active) module");
    HOST_EXPECT(callObj(sp, "host_e", "viaExtField", probe, &st) == 6 && st == YK_OK, label + " extension function reads the field");
    HOST_EXPECT(callBoolObj(sp, "host_e", "isProbe", probe, nullptr, &st) == 1, label + " nominal type identity");
    HOST_EXPECT(callBoolObj(sp, "host_e", "same", probe, probe, &st) == 1, label + " reference identity");
    {
        const char* anyT = "AnyRef";
        const YkHostFuncSig refSig{0u, 1u, &anyT, "Fn()->Int"};
        YkClosure* c = nullptr;
        HOST_EXPECT(yk_space_call(sp, "host_e", "viaBoundRef", &refSig, &probe, &c) == YK_OK && c != nullptr, label + " bound member reference is created by active code");
        if (c != nullptr) {
            const YkHostFuncSig callSig{0u, 0u, nullptr, "Int"};
            int32_t r = -1;
            HOST_EXPECT(yk_closure_call(sp, c, &callSig, nullptr, &r) == YK_ERR_PANIC, label + " bound member reference still checks the receiver");
        }
    }
    int32_t r = -1;
    HOST_EXPECT(yk_space_call_method(sp, "host_e.Probe", probe, "direct", 0u, nullptr, "Int", nullptr, &r) == YK_ERR_PANIC, label + " host call_method(direct)");
    HOST_EXPECT(yk_space_call_method(sp, "host_e.Probe", probe, "pure", 0u, nullptr, "Int", nullptr, &r) == YK_ERR_PANIC, label + " host call_method(pure)");
    HOST_EXPECT(yk_space_get_prop(sp, "host_e.Probe", probe, "current", "Int", &r) == YK_ERR_PANIC, label + " host custom getter");
    int32_t seven = 7;
    HOST_EXPECT(yk_space_set_prop(sp, "host_e.Probe", probe, "tracked", "Int", &seven) == YK_ERR_PANIC, label + " host custom setter");
    r = -1;
    HOST_EXPECT(yk_space_get_prop(sp, "host_e.Probe", probe, "field", "Int", &r) == YK_OK && r == 6, label + " host plain property read is a field read");
    int32_t nine = 9;
    HOST_EXPECT(yk_space_set_prop(sp, "host_e.Probe", probe, "field", "Int", &nine) == YK_OK, label + " host plain property write is a field write");
    HOST_EXPECT(callObj(sp, "host_e", "viaField", probe, &st) == 9 && st == YK_OK, label + " host field write visible");

    const YkHostFuncSig fnSig{0u, 0u, nullptr, "Int"};
    HOST_EXPECT(yk_closure_call(sp, static_cast<YkClosure*>(fnObj), &fnSig, nullptr, &r) == YK_ERR_PANIC, label + " closure created by failed code (host call)");
    {
        const char* fT = "Fn()->Int";
        const YkHostFuncSig callFnSig{0u, 1u, &fT, "Int"};
        r = -1;
        HOST_EXPECT(yk_space_call(sp, "host_e", "callFn", &callFnSig, &fnObj, &r) == YK_ERR_PANIC, label + " closure created by failed code (script call)");
    }
    HOST_EXPECT(callObj(sp, "host_e", "viaInterface", anon, &st) == -1 && st == YK_ERR_PANIC, label + " object expression from failed code");
    HOST_EXPECT(callObj(sp, "host_e", "dataX", pt, &st) == 3 && st == YK_OK, label + " data class field read");
    HOST_EXPECT(callObj(sp, "host_e", "dataStrLen", pt, &st) == -1 && st == YK_ERR_PANIC, label + " data class generated toString is a member");
    HOST_EXPECT(callBoolObj(sp, "host_e", "dataEq", pt, nullptr, &st) == -1 && st == YK_ERR_PANIC, label + " data class generated equals is a member");
    HOST_EXPECT(callObj(sp, "host_e", "plainStrLen", plain, &st) > 0 && st == YK_OK, label + " default toString unaffected");
    callObj(sp, "host_e", "plainHash", plain, &st);
    HOST_EXPECT(st == YK_OK, label + " default hashCode unaffected");

    HOST_EXPECT(hosttest::callInt(sp, "host_e", "fresh") == 42, label + " active instance state untouched");
    const char* intT = "Int";
    int32_t three = 3;
    void* created = nullptr;
    HOST_EXPECT(yk_space_construct(sp, "host_e.Probe", 1u, &intT, &three, &created) == YK_OK && created != nullptr, label + " host construct");
    if (created != nullptr) {
        HOST_REQUIRE(yk_root_add(sp, created) == YK_OK);
        HOST_EXPECT(callObj(sp, "host_e", "viaClass", created, &st) == 42 && st == YK_OK, label + " constructed object belongs to the active instance");
        HOST_EXPECT(callObj(sp, "host_e", "viaInline", created, &st) == 42 && st == YK_OK, label + " inline member on an active object");
        HOST_REQUIRE(yk_root_remove(sp, created) == YK_OK);
    }

    auto user = hosttest::compileVmWithDep("host_eu", kEligUserSrc, "host_e", kEligSrc);
    HOST_REQUIRE(yk_space_load_module(sp, user.data(), user.size(), nullptr, 0u) == YK_OK);
    HOST_EXPECT(callObj(sp, "host_eu", "crossDirect", probe, &st) == -1 && st == YK_ERR_PANIC, label + " cross-module member call");
    HOST_EXPECT(callObj(sp, "host_eu", "crossPure", probe, &st) == -1 && st == YK_ERR_PANIC, label + " cross-module pure member call");
    HOST_EXPECT(callObj(sp, "host_eu", "crossInline", probe, &st) == -1 && st == YK_ERR_PANIC, label + " cross-module inline member keeps the check");
    HOST_EXPECT(callObj(sp, "host_eu", "crossExt", probe, &st) == 109 && st == YK_OK, label + " downstream extension reads the field");
}

void runFailedLoad(Form first, Form second, const hosttest::BuiltModule& bm) {
    std::string label = std::string("D9 ") + formName(first) + "->" + formName(second);
    bool aot = first != Form::Vm || second != Form::Vm;
    YkSpace* sp = aot ? hosttest::newAotSpace() : hosttest::newVmSpace();
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    HOST_REQUIRE(yk_space_bind_native(sp, "host_e.save", nativeSave, &saveSig) == YK_OK);
    g_saved.clear();
    uint8_t fail = 1u;
    HOST_REQUIRE(yk_space_provide_val(sp, "host_e.fail", "Boolean", &fail, 1u) == YK_OK);
    HOST_EXPECT(loadForm(sp, first, bm) == YK_ERR_PANIC, label + " first load fails");
    HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
    fail = 0u;
    HOST_REQUIRE(yk_space_provide_val(sp, "host_e.fail", "Boolean", &fail, 1u) == YK_OK);
    YkStatus st = loadForm(sp, second, bm);
    HOST_EXPECT(st == YK_OK, label + " same representation reloads: " + hosttest::lastError(sp));
    if (st == YK_OK && g_saved.size() == 5u) {
        expectFailedSourceObjects(sp, label);
    }
    for (void* o : g_saved) {
        HOST_REQUIRE(yk_root_remove(sp, o) == YK_OK);
    }
    g_saved.clear();
    HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* 失败候选：候选期间新建的本批类实例、候选代码创建的闭包与旧代码在候选期间新建的本批类实例都失效；存量对象不受影响，后续成功替换也不复活 */
void runFailedCandidate() {
    std::string label = "D9 failed candidate";
    YkSpace* sp = hosttest::newVmSpace();
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    HOST_REQUIRE(yk_space_bind_native(sp, "host_ec.save", nativeSave, &saveSig) == YK_OK);
    const std::string head = "namespace host_ec\n\n@Native(\"host_ec.save\")\ninternal fun save(o: AnyRef)\n\n";
    const std::string cell = "public class Cell(public var v: Int) {\n    public fun get(): Int = code + v\n    public fun twice(): Int = v * 2\n}\ninternal var code: Int = 100\ninternal val held: AnyRef = Cell(1)\n";
    const std::string api =
        "public fun viaGet(o: AnyRef): Int = (o as Cell).get()\npublic fun viaTwice(o: AnyRef): Int = (o as Cell).twice()\npublic fun viaV(o: AnyRef): Int = (o as Cell).v\npublic fun heldTwice(): Int = (held as Cell).twice()\n"
        "public fun callFn(f: () -> Int): Int = f()\n";
    const std::string mk1 = "internal fun mk(): () -> AnyRef {\n    return { Cell(9) }\n}\ninternal val maker = mk()\n";
    const std::string mkCompat = "internal fun mk(): () -> AnyRef {\n    return { Cell(4 + 5) }\n}\ninternal val maker = mk()\n";
    const std::string mkIncompat = "internal fun mk(): () -> AnyRef {\n    val n = 9\n    return { Cell(n) }\n}\ninternal val maker = mk()\n";
    HOST_REQUIRE(hosttest::loadVm(sp, "host_ec", head + cell + api + mk1) == YK_OK);
    HOST_EXPECT(hosttest::hotReplace(sp, "host_ec", head + cell + api + mkIncompat) == YK_ERR_BAD_MODULE, label + " incompatible capture change rejected before candidate init");
    g_saved.clear();
    std::string v2 =
        head + cell + api + mkCompat + "internal val escaped = save(Cell(4))\ninternal val oldMade = save(maker())\ninternal val f: () -> Int = { 5 }\ninternal val escapedFn = save(f)\ninternal val bad: Int = panic(\"rollback\")\n";
    HOST_EXPECT(hosttest::hotReplace(sp, "host_ec", v2) == YK_ERR_PANIC, label + " candidate fails");
    HOST_REQUIRE(g_saved.size() == 3u);
    YkStatus st = YK_OK;
    auto check = [&](const std::string& phase) {
        HOST_EXPECT(callObj(sp, "host_ec", "viaTwice", g_saved[0], &st) == -1 && st == YK_ERR_PANIC, label + phase + " candidate-born object cannot run members");
        HOST_EXPECT(callObj(sp, "host_ec", "viaGet", g_saved[0], &st) == -1 && st == YK_ERR_PANIC, label + phase + " candidate-born object state member");
        HOST_EXPECT(callObj(sp, "host_ec", "viaV", g_saved[0], &st) == 4 && st == YK_OK, label + phase + " candidate-born object field");
        HOST_EXPECT(callObj(sp, "host_ec", "viaTwice", g_saved[1], &st) == -1 && st == YK_ERR_PANIC, label + phase + " object built by old code during the candidate");
        const char* fT = "Fn()->Int";
        const YkHostFuncSig callFnSig{0u, 1u, &fT, "Int"};
        int32_t r = -1;
        HOST_EXPECT(yk_space_call(sp, "host_ec", "callFn", &callFnSig, &g_saved[2], &r) == YK_ERR_PANIC, label + phase + " candidate closure");
        HOST_EXPECT(hosttest::callInt(sp, "host_ec", "heldTwice") == 2, label + phase + " pre-existing object unaffected");
    };
    check(" after rollback:");
    HOST_EXPECT(hosttest::hotReplace(sp, "host_ec", head + cell + api + mkCompat + "public fun extra(): Int = 1\n") == YK_OK, label + " later replacement succeeds: " + hosttest::lastError(sp));
    check(" after a later successful replacement:");
    for (void* o : g_saved) {
        HOST_REQUIRE(yk_root_remove(sp, o) == YK_OK);
    }
    g_saved.clear();
    HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* 下游特化的上游泛型类：来源按声明（上游）判定，下游装载失败不使其失效 */
void runDownstreamSpecialization() {
    std::string label = "D9 downstream specialization";
    const std::string gen = "namespace host_g\n\npublic class Box<T>(public val v: T) {\n    public fun get(): T = v\n}\n";
    const std::string down = "namespace host_d\n\nimport host_g.*\n\n@Native(\"host_d.fail\")\ninternal val FAIL: Boolean\n\n@Native(\"host_d.save\")\ninternal fun save(o: AnyRef)\n\n"
                             "public class Own(public val x: Int) {\n    public fun m(): Int = x\n}\ninternal val ready = setup()\ninternal fun setup(): Int {\n    if (FAIL) {\n        save(Box<Int>(9))\n        save(Own(2))\n        "
                             "panic(\"first\")\n    }\n    return 0\n}\n"
                             "public fun boxGet(o: AnyRef): Int = (o as Box<Int>).get()\npublic fun ownM(o: AnyRef): Int = (o as Own).m()\n";
    YkSpace* sp = hosttest::newVmSpace();
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    HOST_REQUIRE(yk_space_bind_native(sp, "host_d.save", nativeSave, &saveSig) == YK_OK);
    HOST_REQUIRE(hosttest::loadVm(sp, "host_g", gen) == YK_OK);
    auto downBc = hosttest::compileVmWithDep("host_d", down, "host_g", gen);
    g_saved.clear();
    uint8_t fail = 1u;
    HOST_REQUIRE(yk_space_provide_val(sp, "host_d.fail", "Boolean", &fail, 1u) == YK_OK);
    HOST_EXPECT(yk_space_load_module(sp, downBc.data(), downBc.size(), nullptr, 0u) == YK_ERR_PANIC, label + " downstream first load fails");
    HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
    fail = 0u;
    HOST_REQUIRE(yk_space_provide_val(sp, "host_d.fail", "Boolean", &fail, 1u) == YK_OK);
    HOST_EXPECT(yk_space_load_module(sp, downBc.data(), downBc.size(), nullptr, 0u) == YK_OK, label + " downstream reload");
    HOST_REQUIRE(g_saved.size() == 2u);
    YkStatus st = YK_OK;
    HOST_EXPECT(callObj(sp, "host_d", "boxGet", g_saved[0], &st) == 9 && st == YK_OK, label + " upstream-declared generic member stays executable");
    HOST_EXPECT(callObj(sp, "host_d", "ownM", g_saved[1], &st) == -1 && st == YK_ERR_PANIC, label + " downstream-declared class member fails");
    for (void* o : g_saved) {
        HOST_REQUIRE(yk_root_remove(sp, o) == YK_OK);
    }
    g_saved.clear();
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* T03（热替换 B）：删除或改变成员签名及改变捕获的替换在预检阶段拒绝；捕获兼容时旧闭包在候选期与提交后均进入新实现 */
void runOldClosureMembers() {
    auto src = [](const std::string& body, bool compatEdit, bool v2CaptureChange, bool skipHelperCall, bool observe) {
        std::string code = "namespace host_t3\n\ninternal class Cell(internal val v: Int) {\n    " + body + "\n}\ninternal fun make(): () -> Int {\n    val c = Cell(7)\n";
        if (v2CaptureChange) {
            code += "    val n = 10\n    return { c.v + n }\n}\n";
        } else if (skipHelperCall) {
            code += "    return { c.v + 2 }\n}\n";
        } else if (compatEdit) {
            code += "    return { c.helper() + 1 }\n}\n";
        } else {
            code += "    return { c.helper() }\n}\n";
        }
        code += "internal val held = make()\npublic fun read(): Int = held()\n";
        if (observe) {
            code += "internal val seen = held()\npublic fun observed(): Int = seen\n";
        }
        return code;
    };
    struct Case {
        const char* body;
        bool captureChange;
        bool skipHelperCall;
        int32_t expected;
    };
    const Case cases[] = {
        {"internal fun helper(): Int = v + 5", true, false, 9}, {"", true, false, 9}, {"internal fun helper(): Long = 100L", true, false, 9}, {"", false, true, 9}, {"internal fun helper(): Long = 100L", false, true, 9},
    };
    for (bool observe : {false, true}) {
        for (const Case& c : cases) {
            std::string label = std::string("T03 reject [") + (c.body[0] != '\0' ? c.body : "deleted") + (c.captureChange ? " +cap" : "") + (observe ? "] candidate" : "] committed");
            YkSpace* sp = hosttest::newVmSpace();
            HOST_REQUIRE(hosttest::loadVm(sp, "host_t3", src("internal fun helper(): Int = v + 2", false, false, false, false)) == YK_OK);
            HOST_EXPECT(hosttest::callInt(sp, "host_t3", "read") == 9, label + " before");
            YkStatus st = hosttest::hotReplace(sp, "host_t3", src(c.body, false, c.captureChange, c.skipHelperCall, observe));
            HOST_EXPECT(st == YK_ERR_BAD_MODULE, label + " rejected statically: " + hosttest::lastError(sp));
            HOST_EXPECT(hosttest::callInt(sp, "host_t3", "read") == c.expected, label + " old version intact");
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }
    // 正例：保留相同捕获并仅修改兼容成员体与闭包体
    {
        std::string label = "T03 compatible closure and member edit";
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "host_t3", src("internal fun helper(): Int = v + 2", false, false, false, false)) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "host_t3", "read") == 9, label + " before");
        YkStatus st = hosttest::hotReplace(sp, "host_t3", src("internal fun helper(): Int = v + 5", true, false, false, true));
        HOST_EXPECT(st == YK_OK, label + " replacement: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "host_t3", "observed") == 13 && hosttest::callInt(sp, "host_t3", "read") == 13, label + " candidate and commit both run new impl");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

} // namespace

int runExecutionEligibilityTests() {
    int before = hosttest::failures();
    hosttest::BuiltModule bm = hosttest::buildModuleFiles("fixture_elig", "host_e", kEligSrc);
    for (Form first : {Form::Vm, Form::AotFile, Form::AotBytes}) {
        for (Form second : {Form::Vm, Form::AotFile, Form::AotBytes}) {
            runFailedLoad(first, second, bm);
        }
    }
    runFailedCandidate();
    runDownstreamSpecialization();
    runOldClosureMembers();
    int n = hosttest::failures() - before;
    std::cerr << "[host] eligibility failures: " << n << "\n";
    return n;
}
