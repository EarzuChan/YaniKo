#include "host_support.hpp"
#include "host_groups.h"

/*
 * D12：构造是否成功与模块成败分开判定。构造期间允许 this 逃逸且原本合法的字段访问与成员调用照常；panic 回卷越过未完成的构造调用后，
 * 逃逸对象只保留身份、名义类型与类未覆盖的默认成员，读写字段或调用成员一律 panic；同一模块中其他对象与后续构造不受影响
 */

namespace {

const char* const kCtorSrc = R"(namespace host_k

@Native("host_k.save")
internal fun save(o: AnyRef)

public class Node(public val id: Int) {
    public var label: String = "n"
    public var seen: Int = 0
    init {
        seen = this.describe() + peek(this) + this.inl()
        save(this)
        if (id < 0) {
            panic("node construction failed")
        }
    }
    public fun describe(): Int = id + 1
    public inline fun inl(): Int = id
    public val view: Int
        get() = id * 10
}

internal fun peek(n: Node): Int = n.id

public class Sec(public val a: Int) {
    public var b: Int = 0
    internal constructor(a: Int, b: Int) : this(a) {
        save(this)
        this.b = b
        if (b < 0) {
            panic("secondary constructor failed")
        }
    }
    public fun sum(): Int = a + b
}

public class Prop(public val x: Int) {
    public val y: Int = grab(this, x)
    public fun get(): Int = x + y
}

internal fun grab(p: Prop, x: Int): Int {
    save(p)
    if (x < 0) {
        panic("property initializer failed")
    }
    return 1
}

internal fun Node.ext(): Int = id

internal class Token(internal val n: Int)
internal val valid = Token(8)
internal class __Env_User(internal val n: Int) {
    init {
        val __self = valid
        save(this)
        if (n < 0) { panic("construction failed") }
    }
}
public fun makeUser(): Int = __Env_User(-7).n
public fun userField(o: AnyRef): Int = (o as __Env_User).n
public fun validField(): Int = valid.n

public fun makeNode(id: Int): Int = Node(id).describe()
public fun makeSec(a: Int, b: Int): Int = Sec(a, b).sum()
public fun makeProp(x: Int): Int = Prop(x).get()
public fun readId(o: AnyRef): Int = (o as Node).id
public fun readSeen(o: AnyRef): Int = (o as Node).seen
public fun writeLabel(o: AnyRef): Int {
    (o as Node).label = "x"
    return 1
}
public fun callDescribe(o: AnyRef): Int = (o as Node).describe()
public fun callInl(o: AnyRef): Int = (o as Node).inl()
public fun readView(o: AnyRef): Int = (o as Node).view
public fun extId(o: AnyRef): Int = (o as Node).ext()
public fun isNode(o: AnyRef): Boolean = o is Node
public fun same(a: AnyRef, b: AnyRef): Boolean = a === b
public fun strLen(o: AnyRef): Int = o.toString().length
public fun hash(o: AnyRef): Int = o.hashCode()
public fun secA(o: AnyRef): Int = (o as Sec).a
public fun secSum(o: AnyRef): Int = (o as Sec).sum()
public fun propX(o: AnyRef): Int = (o as Prop).x
)";

std::vector<void*> g_saved;

void nativeSave(YkSpace* sp, void* args, void*) {
    void* obj = nullptr;
    std::memcpy(&obj, args, sizeof(obj));
    HOST_REQUIRE(yk_root_add(sp, obj) == YK_OK);
    g_saved.push_back(obj);
}

int32_t callObj(YkSpace* sp, const char* fn, void* obj, YkStatus* outSt) {
    const char* anyT = "AnyRef";
    const YkHostFuncSig sig{0u, 1u, &anyT, "Int"};
    int32_t r = -1;
    *outSt = yk_space_call(sp, "host_k", fn, &sig, &obj, &r);
    return *outSt == YK_OK ? r : -1;
}

int32_t callInts(YkSpace* sp, const char* fn, std::vector<int32_t> args, YkStatus* outSt) {
    std::vector<const char*> types(args.size(), "Int");
    const YkHostFuncSig sig{0u, static_cast<uint32_t>(args.size()), types.data(), "Int"};
    int32_t r = -1;
    *outSt = yk_space_call(sp, "host_k", fn, &sig, args.data(), &r);
    return *outSt == YK_OK ? r : -1;
}

int callBool(YkSpace* sp, const char* fn, void* a, void* b) {
    const char* types[2] = {"AnyRef", "AnyRef"};
    const YkHostFuncSig sig{0u, b != nullptr ? 2u : 1u, types, "Boolean"};
    void* args[2] = {a, b};
    uint8_t r = 0xFFu;
    return yk_space_call(sp, "host_k", fn, &sig, args, &r) == YK_OK ? static_cast<int>(r) : -1;
}

void expectFailedNode(YkSpace* sp, void* f, const std::string& label) {
    YkStatus st = YK_OK;
    const char* panics[] = {"readId", "readSeen", "writeLabel", "callDescribe", "callInl", "readView", "extId"};
    for (const char* fn : panics) {
        HOST_EXPECT(callObj(sp, fn, f, &st) == -1 && st == YK_ERR_PANIC, label + " " + fn + " on construction-failed object panics");
        HOST_EXPECT(hosttest::lastError(sp).find("construction") != std::string::npos, label + " " + fn + " diagnostic mentions construction");
    }
    HOST_EXPECT(callBool(sp, "isNode", f, nullptr) == 1, label + " is/as still work");
    HOST_EXPECT(callBool(sp, "same", f, f) == 1, label + " identity still works");
    HOST_EXPECT(callObj(sp, "strLen", f, &st) > 0 && st == YK_OK, label + " default toString allowed");
    callObj(sp, "hash", f, &st);
    HOST_EXPECT(st == YK_OK, label + " default hashCode allowed");
    int32_t r = -1;
    HOST_EXPECT(yk_space_get_prop(sp, "host_k.Node", f, "id", "Int", &r) == YK_ERR_PANIC, label + " host plain property read");
    YkString* s = yk_string_from_cstr(sp, "h");
    HOST_EXPECT(yk_space_set_prop(sp, "host_k.Node", f, "label", "String", &s) == YK_ERR_PANIC, label + " host plain property write");
    HOST_EXPECT(yk_space_get_prop(sp, "host_k.Node", f, "view", "Int", &r) == YK_ERR_PANIC, label + " host custom getter");
    HOST_EXPECT(yk_space_call_method(sp, "host_k.Node", f, "describe", 0u, nullptr, "Int", nullptr, &r) == YK_ERR_PANIC, label + " host member call");
}

void runCtorMode(const char* modeName, bool aot, const hosttest::BuiltModule& bm, bool fromFile) {
    std::string label = std::string("D12 ") + modeName;
    YkSpace* sp = aot ? hosttest::newAotSpace() : hosttest::newVmSpace();
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    HOST_REQUIRE(yk_space_bind_native(sp, "host_k.save", nativeSave, &saveSig) == YK_OK);
    g_saved.clear();
    if (fromFile) {
        HOST_REQUIRE(yk_space_load_module_file(sp, bm.ykn.string().c_str(), nullptr, 0u) == YK_OK);
    } else {
        std::vector<uint8_t> bytes = hosttest::readBytes(aot ? bm.ykn : bm.ykb);
        HOST_REQUIRE(yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u) == YK_OK);
    }
    YkStatus st = YK_OK;

    HOST_EXPECT(callInts(sp, "makeNode", {3}, &st) == 4 && st == YK_OK, label + " legal operations during construction");
    HOST_REQUIRE(g_saved.size() == 1u);
    void* complete = g_saved[0];
    HOST_EXPECT(callInts(sp, "makeNode", {-1}, &st) == -1 && st == YK_ERR_PANIC, label + " failing construction");
    HOST_REQUIRE(g_saved.size() == 2u);
    void* failed = g_saved[1];
    expectFailedNode(sp, failed, label + " init");
    HOST_EXPECT(callObj(sp, "readId", complete, &st) == 3 && st == YK_OK, label + " completed object of the same type unaffected");
    HOST_EXPECT(callObj(sp, "readSeen", complete, &st) == 10 && st == YK_OK, label + " completed object fields");
    HOST_EXPECT(callObj(sp, "callDescribe", complete, &st) == 4 && st == YK_OK, label + " completed object members");
    HOST_EXPECT(callInts(sp, "makeNode", {5}, &st) == 6 && st == YK_OK, label + " module remains usable after a construction failure");

    HOST_EXPECT(callInts(sp, "makeSec", {1, -1}, &st) == -1 && st == YK_ERR_PANIC, label + " secondary constructor body fails after delegation");
    HOST_REQUIRE(g_saved.size() == 4u);
    void* sec = g_saved[3];
    HOST_EXPECT(callObj(sp, "secA", sec, &st) == -1 && st == YK_ERR_PANIC, label + " field written by the completed primary is still unavailable");
    HOST_EXPECT(callObj(sp, "secSum", sec, &st) == -1 && st == YK_ERR_PANIC, label + " member of a failed secondary construction");
    HOST_EXPECT(callInts(sp, "makeSec", {1, 2}, &st) == 3 && st == YK_OK, label + " successful secondary construction");
    HOST_REQUIRE(g_saved.size() == 5u);
    HOST_EXPECT(callObj(sp, "secA", g_saved[4], &st) == 1 && st == YK_OK, label + " successful secondary object fields");

    HOST_EXPECT(callInts(sp, "makeProp", {-1}, &st) == -1 && st == YK_ERR_PANIC, label + " property initializer fails");
    HOST_REQUIRE(g_saved.size() == 6u);
    HOST_EXPECT(callObj(sp, "propX", g_saved[5], &st) == -1 && st == YK_ERR_PANIC, label + " property-initializer escape");
    HOST_EXPECT(callInts(sp, "makeProp", {2}, &st) == 3 && st == YK_OK, label + " successful property initializer");

    const char* intT = "Int";
    int32_t neg = -2;
    void* hostObj = nullptr;
    size_t before = g_saved.size();
    HOST_EXPECT(yk_space_construct(sp, "host_k.Node", 1u, &intT, &neg, &hostObj) == YK_ERR_PANIC, label + " host construct fails");
    HOST_REQUIRE(g_saved.size() == before + 1u);
    HOST_EXPECT(callObj(sp, "readId", g_saved.back(), &st) == -1 && st == YK_ERR_PANIC, label + " host-construction escape");

    // 用户类与局部变量恰好使用合成名前缀，不能因此改写构造边界或免除字段检查
    before = g_saved.size();
    hosttest::callInt(sp, "host_k", "makeUser", &st);
    HOST_REQUIRE(st == YK_ERR_PANIC && g_saved.size() == before + 1u);
    HOST_EXPECT(callObj(sp, "userField", g_saved.back(), &st) == -1 && st == YK_ERR_PANIC, label + " user class is not a closure environment");
    HOST_EXPECT(hosttest::callInt(sp, "host_k", "validField") == 8, label + " local alias is not the object under construction");

    HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
    expectFailedNode(sp, failed, label + " after GC");
    YkGcStats beforeStats{};
    yk_gc_stats(sp, &beforeStats);
    for (void* o : g_saved) {
        HOST_REQUIRE(yk_root_remove(sp, o) == YK_OK);
    }
    g_saved.clear();
    HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
    YkGcStats afterStats{};
    yk_gc_stats(sp, &afterStats);
    HOST_EXPECT(afterStats.live_objects < beforeStats.live_objects, label + " construction-failed objects are reclaimed");
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

} // namespace

int runConstructionTests() {
    int before = hosttest::failures();
    hosttest::BuiltModule bm = hosttest::buildModuleFiles("fixture_ctor", "host_k", kCtorSrc);
    runCtorMode("vm", false, bm, false);
    runCtorMode("aot-file", true, bm, true);
    runCtorMode("aot-bytes", true, bm, false);
    int n = hosttest::failures() - before;
    std::cerr << "[host] ctor failures: " << n << "\n";
    return n;
}
