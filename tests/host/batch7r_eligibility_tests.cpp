#include "batch7_common.hpp"
#include "batch7r_tests.h"

/*
 * D9 / T01 / T03：先判执行资格再选目标。失败装载与失败候选的对象不能执行任何成员（含 inline、接口默认方法、访问器、成员引用与宿主入口），
 * 名义类型、身份、直接字段与类未覆盖的默认成员不受影响；顶层与扩展函数按自身所属模块执行；成功替换后的旧闭包按 D3 沿用旧实现
 */

namespace {

const char* const kEligSrc = R"(namespace b7e

@Native("b7e.fail")
val FAIL: Boolean

@Native("b7e.save")
fun save(o: AnyRef)

public interface Reader {
    fun read(): Int
    fun describe(): Int = 500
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

val ready = setup()

fun setup(): Int {
    if (FAIL) {
        save(Probe(5))
        val f: () -> Int = { code }
        save(f)
        save(object : Reader {
            override fun read(): Int = 7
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
fun Probe.ext(): Int = code
fun Probe.extField(): Int = field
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

const char* const kEligUserSrc = R"(namespace b7eu

import b7e.*

public fun crossDirect(o: AnyRef): Int = (o as Probe).direct()
public fun crossPure(o: AnyRef): Int = (o as Probe).pure()
public fun crossInline(o: AnyRef): Int = (o as Probe).expanded()
fun Probe.uext(): Int = field + 100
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
    B7_REQUIRE(yk_root_add(sp, obj) == YK_OK);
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

YkStatus loadForm(YkSpace* sp, Form form, const b7::BuiltModule& bm) {
    if (form == Form::AotFile) {
        return yk_space_load_module_file(sp, bm.ykn.string().c_str(), nullptr, 0u);
    }
    std::vector<uint8_t> bytes = b7::readBytes(form == Form::Vm ? bm.ykb : bm.ykn);
    return yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
}

/* 期望值由 LANG §4.1 推出：失败来源的对象只能做名义类型、身份、直接字段与默认成员操作 */
void expectFailedSourceObjects(YkSpace* sp, const std::string& label) {
    B7_REQUIRE(g_saved.size() == 5u);
    void* probe = g_saved[0];
    void* fnObj = g_saved[1];
    void* anon = g_saved[2];
    void* pt = g_saved[3];
    void* plain = g_saved[4];
    YkStatus st = YK_OK;

    const char* panics[] = {"viaInterface", "viaDefault", "viaClass", "viaDirect", "viaPure", "viaInline", "viaInlineLocal", "viaInlineHelper", "viaGetter", "viaSetter", "viaUnboundRef"};
    for (const char* fn : panics) {
        int32_t r = callObj(sp, "b7e", fn, probe, &st);
        B7_EXPECT(st == YK_ERR_PANIC && r == -1, label + " " + fn + " on failed-source object panics");
        B7_EXPECT(b7::lastError(sp).find("cannot call member") != std::string::npos && b7::lastError(sp).find("failed module 'b7e'") != std::string::npos,
                  label + " " + fn + " is refused by the member eligibility check before touching module state: " + b7::lastError(sp));
    }
    B7_EXPECT(callObj(sp, "b7e", "viaField", probe, &st) == 5 && st == YK_OK, label + " direct field read");
    B7_EXPECT(callObj(sp, "b7e", "viaFieldWrite", probe, &st) == 6 && st == YK_OK, label + " direct field write");
    B7_EXPECT(callObj(sp, "b7e", "viaExt", probe, &st) == 42 && st == YK_OK, label + " extension function runs in its own (active) module");
    B7_EXPECT(callObj(sp, "b7e", "viaExtField", probe, &st) == 6 && st == YK_OK, label + " extension function reads the field");
    B7_EXPECT(callBoolObj(sp, "b7e", "isProbe", probe, nullptr, &st) == 1, label + " nominal type identity");
    B7_EXPECT(callBoolObj(sp, "b7e", "same", probe, probe, &st) == 1, label + " reference identity");
    {
        const char* anyT = "AnyRef";
        const YkHostFuncSig refSig{0u, 1u, &anyT, "Fn()->Int"};
        YkClosure* c = nullptr;
        B7_EXPECT(yk_space_call(sp, "b7e", "viaBoundRef", &refSig, &probe, &c) == YK_OK && c != nullptr, label + " bound member reference is created by active code");
        if (c != nullptr) {
            const YkHostFuncSig callSig{0u, 0u, nullptr, "Int"};
            int32_t r = -1;
            B7_EXPECT(yk_closure_call(sp, c, &callSig, nullptr, &r) == YK_ERR_PANIC, label + " bound member reference still checks the receiver");
        }
    }
    int32_t r = -1;
    B7_EXPECT(yk_space_call_method(sp, "b7e.Probe", probe, "direct", 0u, nullptr, "Int", nullptr, &r) == YK_ERR_PANIC, label + " host call_method(direct)");
    B7_EXPECT(yk_space_call_method(sp, "b7e.Probe", probe, "pure", 0u, nullptr, "Int", nullptr, &r) == YK_ERR_PANIC, label + " host call_method(pure)");
    B7_EXPECT(yk_space_get_prop(sp, "b7e.Probe", probe, "current", "Int", &r) == YK_ERR_PANIC, label + " host custom getter");
    int32_t seven = 7;
    B7_EXPECT(yk_space_set_prop(sp, "b7e.Probe", probe, "tracked", "Int", &seven) == YK_ERR_PANIC, label + " host custom setter");
    r = -1;
    B7_EXPECT(yk_space_get_prop(sp, "b7e.Probe", probe, "field", "Int", &r) == YK_OK && r == 6, label + " host plain property read is a field read");
    int32_t nine = 9;
    B7_EXPECT(yk_space_set_prop(sp, "b7e.Probe", probe, "field", "Int", &nine) == YK_OK, label + " host plain property write is a field write");
    B7_EXPECT(callObj(sp, "b7e", "viaField", probe, &st) == 9 && st == YK_OK, label + " host field write visible");

    const YkHostFuncSig fnSig{0u, 0u, nullptr, "Int"};
    B7_EXPECT(yk_closure_call(sp, static_cast<YkClosure*>(fnObj), &fnSig, nullptr, &r) == YK_ERR_PANIC, label + " closure created by failed code (host call)");
    {
        const char* fT = "Fn()->Int";
        const YkHostFuncSig callFnSig{0u, 1u, &fT, "Int"};
        r = -1;
        B7_EXPECT(yk_space_call(sp, "b7e", "callFn", &callFnSig, &fnObj, &r) == YK_ERR_PANIC, label + " closure created by failed code (script call)");
    }
    B7_EXPECT(callObj(sp, "b7e", "viaInterface", anon, &st) == -1 && st == YK_ERR_PANIC, label + " object expression from failed code");
    B7_EXPECT(callObj(sp, "b7e", "dataX", pt, &st) == 3 && st == YK_OK, label + " data class field read");
    B7_EXPECT(callObj(sp, "b7e", "dataStrLen", pt, &st) == -1 && st == YK_ERR_PANIC, label + " data class generated toString is a member");
    B7_EXPECT(callBoolObj(sp, "b7e", "dataEq", pt, nullptr, &st) == -1 && st == YK_ERR_PANIC, label + " data class generated equals is a member");
    B7_EXPECT(callObj(sp, "b7e", "plainStrLen", plain, &st) > 0 && st == YK_OK, label + " default toString unaffected");
    callObj(sp, "b7e", "plainHash", plain, &st);
    B7_EXPECT(st == YK_OK, label + " default hashCode unaffected");

    B7_EXPECT(b7::callInt(sp, "b7e", "fresh") == 42, label + " active instance state untouched");
    const char* intT = "Int";
    int32_t three = 3;
    void* created = nullptr;
    B7_EXPECT(yk_space_construct(sp, "b7e.Probe", 1u, &intT, &three, &created) == YK_OK && created != nullptr, label + " host construct");
    if (created != nullptr) {
        B7_REQUIRE(yk_root_add(sp, created) == YK_OK);
        B7_EXPECT(callObj(sp, "b7e", "viaClass", created, &st) == 42 && st == YK_OK, label + " constructed object belongs to the active instance");
        B7_EXPECT(callObj(sp, "b7e", "viaInline", created, &st) == 42 && st == YK_OK, label + " inline member on an active object");
        B7_REQUIRE(yk_root_remove(sp, created) == YK_OK);
    }

    auto user = b7::compileVmWithDep("b7eu", kEligUserSrc, "b7e", kEligSrc);
    B7_REQUIRE(yk_space_load_module(sp, user.data(), user.size(), nullptr, 0u) == YK_OK);
    B7_EXPECT(callObj(sp, "b7eu", "crossDirect", probe, &st) == -1 && st == YK_ERR_PANIC, label + " cross-module member call");
    B7_EXPECT(callObj(sp, "b7eu", "crossPure", probe, &st) == -1 && st == YK_ERR_PANIC, label + " cross-module pure member call");
    B7_EXPECT(callObj(sp, "b7eu", "crossInline", probe, &st) == -1 && st == YK_ERR_PANIC, label + " cross-module inline member keeps the check");
    B7_EXPECT(callObj(sp, "b7eu", "crossExt", probe, &st) == 109 && st == YK_OK, label + " downstream extension reads the field");
}

void runFailedLoad(Form first, Form second, const b7::BuiltModule& bm) {
    std::string label = std::string("D9 ") + formName(first) + "->" + formName(second);
    bool aot = first != Form::Vm || second != Form::Vm;
    YkSpace* sp = aot ? b7::newAotSpace() : b7::newVmSpace();
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    B7_REQUIRE(yk_space_bind_native(sp, "b7e.save", nativeSave, &saveSig) == YK_OK);
    g_saved.clear();
    uint8_t fail = 1u;
    B7_REQUIRE(yk_space_provide_val(sp, "b7e.fail", "Boolean", &fail, 1u) == YK_OK);
    B7_EXPECT(loadForm(sp, first, bm) == YK_ERR_PANIC, label + " first load fails");
    B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
    fail = 0u;
    B7_REQUIRE(yk_space_provide_val(sp, "b7e.fail", "Boolean", &fail, 1u) == YK_OK);
    YkStatus st = loadForm(sp, second, bm);
    B7_EXPECT(st == YK_OK, label + " same representation reloads: " + b7::lastError(sp));
    if (st == YK_OK && g_saved.size() == 5u) {
        expectFailedSourceObjects(sp, label);
    }
    for (void* o : g_saved) {
        B7_REQUIRE(yk_root_remove(sp, o) == YK_OK);
    }
    g_saved.clear();
    B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* 失败候选：候选期间新建的本批类实例、候选代码创建的闭包与旧代码在候选期间新建的本批类实例都失效；存量对象不受影响，后续成功替换也不复活 */
void runFailedCandidate() {
    std::string label = "D9 failed candidate";
    YkSpace* sp = b7::newVmSpace();
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    B7_REQUIRE(yk_space_bind_native(sp, "b7ec.save", nativeSave, &saveSig) == YK_OK);
    const std::string head = "namespace b7ec\n\n@Native(\"b7ec.save\")\nfun save(o: AnyRef)\n\n";
    const std::string cell = "public class Cell(public var v: Int) {\n    public fun get(): Int = code + v\n    public fun twice(): Int = v * 2\n}\nvar code: Int = 100\nval held: AnyRef = Cell(1)\n";
    const std::string api =
        "public fun viaGet(o: AnyRef): Int = (o as Cell).get()\npublic fun viaTwice(o: AnyRef): Int = (o as Cell).twice()\npublic fun viaV(o: AnyRef): Int = (o as Cell).v\npublic fun heldTwice(): Int = (held as Cell).twice()\n"
        "public fun callFn(f: () -> Int): Int = f()\n";
    const std::string mk1 = "fun mk(): () -> AnyRef {\n    return { Cell(9) }\n}\nval maker = mk()\n";
    const std::string mkCompat = "fun mk(): () -> AnyRef {\n    return { Cell(4 + 5) }\n}\nval maker = mk()\n";
    const std::string mkIncompat = "fun mk(): () -> AnyRef {\n    val n = 9\n    return { Cell(n) }\n}\nval maker = mk()\n";
    B7_REQUIRE(b7::loadVm(sp, "b7ec", head + cell + api + mk1) == YK_OK);
    B7_EXPECT(b7::hotReplace(sp, "b7ec", head + cell + api + mkIncompat) == YK_ERR_BAD_MODULE, label + " incompatible capture change rejected before candidate init");
    g_saved.clear();
    std::string v2 = head + cell + api + mkCompat + "val escaped = save(Cell(4))\nval oldMade = save(maker())\nval f: () -> Int = { 5 }\nval escapedFn = save(f)\nval bad: Int = panic(\"rollback\")\n";
    B7_EXPECT(b7::hotReplace(sp, "b7ec", v2) == YK_ERR_PANIC, label + " candidate fails");
    B7_REQUIRE(g_saved.size() == 3u);
    YkStatus st = YK_OK;
    auto check = [&](const std::string& phase) {
        B7_EXPECT(callObj(sp, "b7ec", "viaTwice", g_saved[0], &st) == -1 && st == YK_ERR_PANIC, label + phase + " candidate-born object cannot run members");
        B7_EXPECT(callObj(sp, "b7ec", "viaGet", g_saved[0], &st) == -1 && st == YK_ERR_PANIC, label + phase + " candidate-born object state member");
        B7_EXPECT(callObj(sp, "b7ec", "viaV", g_saved[0], &st) == 4 && st == YK_OK, label + phase + " candidate-born object field");
        B7_EXPECT(callObj(sp, "b7ec", "viaTwice", g_saved[1], &st) == -1 && st == YK_ERR_PANIC, label + phase + " object built by old code during the candidate");
        const char* fT = "Fn()->Int";
        const YkHostFuncSig callFnSig{0u, 1u, &fT, "Int"};
        int32_t r = -1;
        B7_EXPECT(yk_space_call(sp, "b7ec", "callFn", &callFnSig, &g_saved[2], &r) == YK_ERR_PANIC, label + phase + " candidate closure");
        B7_EXPECT(b7::callInt(sp, "b7ec", "heldTwice") == 2, label + phase + " pre-existing object unaffected");
    };
    check(" after rollback:");
    B7_EXPECT(b7::hotReplace(sp, "b7ec", head + cell + api + mkCompat + "public fun extra(): Int = 1\n") == YK_OK, label + " later replacement succeeds: " + b7::lastError(sp));
    check(" after a later successful replacement:");
    for (void* o : g_saved) {
        B7_REQUIRE(yk_root_remove(sp, o) == YK_OK);
    }
    g_saved.clear();
    B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* 下游特化的上游泛型类：来源按声明（上游）判定，下游装载失败不使其失效 */
void runDownstreamSpecialization() {
    std::string label = "D9 downstream specialization";
    const std::string gen = "namespace b7g\n\npublic class Box<T>(public val v: T) {\n    public fun get(): T = v\n}\n";
    const std::string down =
        "namespace b7d\n\nimport b7g.*\n\n@Native(\"b7d.fail\")\nval FAIL: Boolean\n\n@Native(\"b7d.save\")\nfun save(o: AnyRef)\n\n"
        "public class Own(public val x: Int) {\n    public fun m(): Int = x\n}\nval ready = setup()\nfun setup(): Int {\n    if (FAIL) {\n        save(Box<Int>(9))\n        save(Own(2))\n        panic(\"first\")\n    }\n    return 0\n}\n"
        "public fun boxGet(o: AnyRef): Int = (o as Box<Int>).get()\npublic fun ownM(o: AnyRef): Int = (o as Own).m()\n";
    YkSpace* sp = b7::newVmSpace();
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    B7_REQUIRE(yk_space_bind_native(sp, "b7d.save", nativeSave, &saveSig) == YK_OK);
    B7_REQUIRE(b7::loadVm(sp, "b7g", gen) == YK_OK);
    auto downBc = b7::compileVmWithDep("b7d", down, "b7g", gen);
    g_saved.clear();
    uint8_t fail = 1u;
    B7_REQUIRE(yk_space_provide_val(sp, "b7d.fail", "Boolean", &fail, 1u) == YK_OK);
    B7_EXPECT(yk_space_load_module(sp, downBc.data(), downBc.size(), nullptr, 0u) == YK_ERR_PANIC, label + " downstream first load fails");
    B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
    fail = 0u;
    B7_REQUIRE(yk_space_provide_val(sp, "b7d.fail", "Boolean", &fail, 1u) == YK_OK);
    B7_EXPECT(yk_space_load_module(sp, downBc.data(), downBc.size(), nullptr, 0u) == YK_OK, label + " downstream reload");
    B7_REQUIRE(g_saved.size() == 2u);
    YkStatus st = YK_OK;
    B7_EXPECT(callObj(sp, "b7d", "boxGet", g_saved[0], &st) == 9 && st == YK_OK, label + " upstream-declared generic member stays executable");
    B7_EXPECT(callObj(sp, "b7d", "ownM", g_saved[1], &st) == -1 && st == YK_ERR_PANIC, label + " downstream-declared class member fails");
    for (void* o : g_saved) {
        B7_REQUIRE(yk_root_remove(sp, o) == YK_OK);
    }
    g_saved.clear();
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* T03（热替换 B）：删除或改变成员签名及改变捕获的替换在预检阶段拒绝；捕获兼容时旧闭包在候选期与提交后均进入新实现 */
void runOldClosureMembers() {
    auto src = [](const std::string& body, bool compatEdit, bool v2CaptureChange, bool skipHelperCall, bool observe) {
        std::string code = "namespace b7t3\n\nclass Cell(val v: Int) {\n    " + body + "\n}\nfun make(): () -> Int {\n    val c = Cell(7)\n";
        if (v2CaptureChange) {
            code += "    val n = 10\n    return { c.v + n }\n}\n";
        } else if (skipHelperCall) {
            code += "    return { c.v + 2 }\n}\n";
        } else if (compatEdit) {
            code += "    return { c.helper() + 1 }\n}\n";
        } else {
            code += "    return { c.helper() }\n}\n";
        }
        code += "val held = make()\npublic fun read(): Int = held()\n";
        if (observe) {
            code += "val seen = held()\npublic fun observed(): Int = seen\n";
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
        {"fun helper(): Int = v + 5", true, false, 9}, {"", true, false, 9}, {"fun helper(): Long = 100L", true, false, 9}, {"", false, true, 9}, {"fun helper(): Long = 100L", false, true, 9},
    };
    for (bool observe : {false, true}) {
        for (const Case& c : cases) {
            std::string label = std::string("T03 reject [") + (c.body[0] != '\0' ? c.body : "deleted") + (c.captureChange ? " +cap" : "") + (observe ? "] candidate" : "] committed");
            YkSpace* sp = b7::newVmSpace();
            B7_REQUIRE(b7::loadVm(sp, "b7t3", src("fun helper(): Int = v + 2", false, false, false, false)) == YK_OK);
            B7_EXPECT(b7::callInt(sp, "b7t3", "read") == 9, label + " before");
            YkStatus st = b7::hotReplace(sp, "b7t3", src(c.body, false, c.captureChange, c.skipHelperCall, observe));
            B7_EXPECT(st == YK_ERR_BAD_MODULE, label + " rejected statically: " + b7::lastError(sp));
            B7_EXPECT(b7::callInt(sp, "b7t3", "read") == c.expected, label + " old version intact");
            B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }
    // 正例：保留相同捕获并仅修改兼容成员体与闭包体
    {
        std::string label = "T03 compatible closure and member edit";
        YkSpace* sp = b7::newVmSpace();
        B7_REQUIRE(b7::loadVm(sp, "b7t3", src("fun helper(): Int = v + 2", false, false, false, false)) == YK_OK);
        B7_EXPECT(b7::callInt(sp, "b7t3", "read") == 9, label + " before");
        YkStatus st = b7::hotReplace(sp, "b7t3", src("fun helper(): Int = v + 5", true, false, false, true));
        B7_EXPECT(st == YK_OK, label + " replacement: " + b7::lastError(sp));
        B7_EXPECT(b7::callInt(sp, "b7t3", "observed") == 13 && b7::callInt(sp, "b7t3", "read") == 13, label + " candidate and commit both run new impl");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

} // namespace

int runBatch7rEligibilityTests() {
    int before = b7::failures();
    b7::BuiltModule bm = b7::buildModuleFiles("b7r_elig", "b7e", kEligSrc);
    for (Form first : {Form::Vm, Form::AotFile, Form::AotBytes}) {
        for (Form second : {Form::Vm, Form::AotFile, Form::AotBytes}) {
            runFailedLoad(first, second, bm);
        }
    }
    runFailedCandidate();
    runDownstreamSpecialization();
    runOldClosureMembers();
    int n = b7::failures() - before;
    std::cerr << "[batch7r] eligibility failures: " << n << "\n";
    return n;
}
