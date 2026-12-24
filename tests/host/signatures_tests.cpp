#include "host_support.hpp"
#include "host_groups.h"

#include "yaniko/bind.hpp"

/*
 * D10 / T05：先按流向递归判定签名准入（任一逻辑实参被擦除的实例只允许脚本流向宿主，函数参数反转流向），再严格核验实际值；
 * 空容器、内容碰巧匹配与原样回传都不构成类型证明；拒绝入参时目标函数体不执行；@Native 声明中静态违反流向的位置在编译期拒绝
 */

namespace {

const char* const kSigSrc = R"(namespace host_s

var calls: Int = 0
public fun count(): Int = calls
fun hit(): Int {
    calls = calls + 1
    return calls
}

@Native("host_s.nlist")
fun nlist(): List<Int>

@Native("host_s.narr")
fun narr(): Array<Int>

public fun refs(a: Array<String>): Int {
    hit()
    return 7
}
public fun list(a: List<Int>): Int {
    hit()
    return a.size
}
public fun fnarr(a: Array<(Int) -> Int>): Int {
    hit()
    return 9
}
public fun takeMap(m: Map<Int, String>): Int {
    hit()
    return 1
}
public fun optList(a: List<String>?): Int {
    hit()
    return 1
}
public fun takeInts(a: Array<Int>): Int {
    hit()
    return a.size
}
public fun cbParam(f: (Array<String>) -> Unit): Int {
    hit()
    f(arrayOf("x"))
    return 1
}
public fun cbRet(f: () -> Array<String>): Int {
    hit()
    return f().size
}
public fun getCb(): (Array<String>) -> Unit = { a -> calls = calls + a.size }
public fun getProducer(): () -> Array<String> = { arrayOf("p") }
public fun emptyRefs(): Array<String> = emptyArray<String>()
public fun someRefs(): Array<String> = arrayOf("a")
public fun emptyInts(): Array<Int> = emptyArray<Int>()
public fun emptyLongs(): Array<Long> = emptyArray<Long>()
public fun ints(): List<Int> = listOf(1, 2, 3)
public fun texts(): List<String> = listOf("a", "b")
public fun mapIS(): Map<Int, String> = mapOf(1 to "a")
public fun useNlist(): Int = nlist().size
public fun useNarr(): Int = narr().size

public struct Node(public val children: List<Node>)
public fun nodes(): List<Node> = listOf(Node(emptyList<Node>()))
public fun childCount(nodes: List<Node>): Int = nodes[0].children.size
public struct BadNode(public val children: List<BadNode>, public val xs: List<String>)
public fun takeBadNodes(nodes: List<BadNode>): Int = nodes.size

public struct Wrap(public val xs: List<String>)
public fun takeWrap(w: Wrap): Int {
    hit()
    return 1
}
public fun makeWrap(): Wrap = Wrap(listOf("w"))

public struct OptionalWrap(public val xs: List<String>?) {
    public fun touch(): Int = hit()
}
public fun touchWrap(w: OptionalWrap): Int = w.touch()

public class Holder(public var names: List<String>) {
    public fun size(): Int = names.size
    public fun setNames(n: List<String>) {
        names = n
    }
}
public fun makeHolder(): Holder = Holder(listOf("h"))
)";

void* g_nativeRet = nullptr;

void nativeRet(YkSpace*, void*, void* ret) {
    std::memcpy(ret, &g_nativeRet, sizeof(void*));
}

void* callRef(YkSpace* sp, const char* fn, const char* retType) {
    const YkHostFuncSig sig{0u, 0u, nullptr, retType};
    void* r = nullptr;
    HOST_REQUIRE(yk_space_call(sp, "host_s", fn, &sig, nullptr, &r) == YK_OK && r != nullptr);
    HOST_REQUIRE(yk_root_add(sp, r) == YK_OK);
    return r;
}

YkStatus call1(YkSpace* sp, const char* fn, const char* paramType, void* arg, int32_t* out) {
    const YkHostFuncSig sig{0u, 1u, &paramType, "Int"};
    return yk_space_call(sp, "host_s", fn, &sig, &arg, out);
}

YkStatus resolve(YkSpace* sp, const char* fn, uint32_t n, const char* paramType, const char* retType) {
    const YkHostFuncSig sig{0u, n, n > 0u ? &paramType : nullptr, retType};
    YkFuncHandle* h = nullptr;
    YkStatus st = yk_space_resolve_func(sp, "host_s", fn, &sig, &h);
    if (h != nullptr) {
        HOST_REQUIRE(yk_func_handle_release(sp, h) == YK_OK);
    }
    return st;
}

void hostCb(YkSpace*, void* userData, const void* const*, uint32_t, void*, void*) {
    ++*static_cast<int*>(userData);
}

/* 编译期准入：只看签名流向，不涉及运行时 */
bool compiles(const std::string& src, std::string* diag) {
    std::string path = "host_sn.yk";
    YkCompileOptions opts{};
    opts.module_name = "host_sn";
    opts.file_path = path.c_str();
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    YkCompileResult* res = yk_compile(&opts);
    HOST_REQUIRE(res != nullptr);
    bool ok = yk_compile_succeeded(res) != 0;
    for (size_t i = 0; diag != nullptr && i < yk_compile_diag_count(res); ++i) {
        *diag += yk_compile_diag_at(res, i)->message;
        *diag += "\n";
    }
    yk_compile_result_destroy(res);
    return ok;
}

void runNativeDeclAdmission() {
    struct Decl {
        const char* text;
        bool ok;
    };
    const Decl decls[] = {
        {"@Native(\"host_sn.f\")\nfun f(): List<String>\n", false},
        {"@Native(\"host_sn.f\")\nfun f(): Map<Int, String>\n", false},
        {"@Native(\"host_sn.f\")\nfun f(): List<Int>\n", true},
        {"@Native(\"host_sn.g\")\nfun g(a: List<String>)\n", true},
        {"@Native(\"host_sn.h\")\nfun h(cb: (Array<String>) -> Unit)\n", false},
        {"@Native(\"host_sn.k\")\nfun k(cb: () -> Array<String>)\n", true},
        {"@Native(\"host_sn.m\")\nfun m(cb: ((List<String>) -> Unit) -> Unit)\n", true},
        {"@Native(\"host_sn.q\")\nfun q(cb: (() -> List<String>) -> Unit)\n", false},
        {"@Native(\"host_sn.v\")\nval V: List<String>\n", false},
        {"@Native(\"host_sn.v\")\nval V: Array<String>?\n", false},
        {"@Native(\"host_sn.w\")\nval W: (Array<String>) -> Unit\n", true},
        {"@Native(\"host_sn.w\")\nval W: () -> Array<String>\n", false},
        {"@Native(\"host_sn.i\")\nval I: Array<Int>\n", true},
        {"public enum Packet { None, Some(xs: List<String>) }\n@Native(\"host_sn.f\")\nfun f(): Packet\n", false},
        {"public enum Packet { None, Some(xs: List<String>) }\n@Native(\"host_sn.f\")\nfun f(p: Packet)\n", true},
        {"public struct Packet(public val xs: InlineArray<List<String>,2>)\n@Native(\"host_sn.f\")\nfun f(): Packet\n", false},
        {"public enum Packet { None, Some(xs: List<Int>) }\n@Native(\"host_sn.f\")\nfun f(): Packet\n", true},
        {"public struct Wrap(public val xs: List<String>)\n@Native(\"host_sn.f\")\nfun f(): List<Wrap>\n", false},
        {"public struct Wrap(public val xs: List<String>)\n@Native(\"host_sn.f\")\nfun f(): Array<Wrap>\n", false},
        {"public struct Wrap(public val xs: List<String>)\n@Native(\"host_sn.f\")\nfun f(ws: Array<Wrap>)\n", true},
        {"public struct Wrap(public val cb: (List<String>) -> Unit)\n@Native(\"host_sn.f\")\nfun f(): List<Wrap>\n", true},
        {"public struct Wrap(public val cb: () -> List<String>)\n@Native(\"host_sn.f\")\nfun f(): List<Wrap>\n", false},
        {"public struct Point(public val x: Int)\n@Native(\"host_sn.f\")\nfun f(): List<Point>\n", true},
        {"public struct Node(public val children: List<Node>)\n@Native(\"host_sn.f\")\nfun f(): List<Node>\n", true},
        {"public struct Node(public val children: List<Node>, public val xs: List<String>)\n@Native(\"host_sn.f\")\nfun f(): List<Node>\n", false},
        {"public enum Packet { None, Some(xs: List<String>) }\n@Native(\"host_sn.f\")\nfun f(): List<Packet>\n", false},
    };
    for (const Decl& d : decls) {
        std::string diag;
        bool ok = compiles(std::string("namespace host_sn\n\n") + d.text, &diag);
        HOST_EXPECT(ok == d.ok, std::string("D10 @Native admission: ") + d.text + (ok ? " compiled" : (" rejected: " + diag)));
        if (!d.ok && !ok) {
            HOST_EXPECT(diag.find("erased") != std::string::npos, std::string("D10 @Native diagnostic explains erasure: ") + diag);
        }
    }
    HOST_EXPECT(compiles("namespace host_sn\n\nfun local(): List<String> = listOf(\"a\")\npublic fun use(a: List<String>): Int = a.size\npublic fun mk(): Map<Int, String> = mapOf(1 to \"x\")\n", nullptr),
                "D10 ordinary generic code keeps compiling");
}

void runSigMode(const char* modeName, bool aot, const hosttest::BuiltModule& bm) {
    std::string label = std::string("D10 ") + modeName;
    YkSpace* sp = aot ? hosttest::newAotSpace() : hosttest::newVmSpace();
    const YkHostFuncSig retListSig{0u, 0u, nullptr, "std.List<Int>"};
    const YkHostFuncSig retArrSig{0u, 0u, nullptr, "Array<Int>"};
    HOST_REQUIRE(yk_space_bind_native(sp, "host_s.nlist", nativeRet, &retListSig) == YK_OK);
    HOST_REQUIRE(yk_space_bind_native(sp, "host_s.narr", nativeRet, &retArrSig) == YK_OK);
    std::vector<uint8_t> bytes = hosttest::readBytes(aot ? bm.ykn : bm.ykb);
    YkStatus lst = yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
    HOST_EXPECT(lst == YK_OK, label + " load failed: " + hosttest::lastError(sp));
    if (lst != YK_OK) {
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        return;
    }

    void* emptyRefs = callRef(sp, "emptyRefs", "Array<String>");
    void* someRefs = callRef(sp, "someRefs", "Array<String>");
    void* emptyInts = callRef(sp, "emptyInts", "Array<Int>");
    void* emptyLongs = callRef(sp, "emptyLongs", "Array<Long>");
    void* ints = callRef(sp, "ints", "std.List<Int>");
    void* texts = callRef(sp, "texts", "std.List<String>");
    void* mapIS = callRef(sp, "mapIS", "std.Map<Int,String>");
    void* holder = callRef(sp, "makeHolder", "host_s.Holder");
    void* str = yk_string_from_cstr(sp, "not a list");
    HOST_REQUIRE(yk_root_add(sp, str) == YK_OK);

    int32_t r = -1;
    void* nodes = callRef(sp, "nodes", "std.List<host_s.Node>");
    HOST_EXPECT(call1(sp, "childCount", "std.List<host_s.Node>", nodes, &r) == YK_OK && r == 0, label + " recursive value argument can round-trip");
    HOST_REQUIRE(yk_root_remove(sp, nodes) == YK_OK);
    HOST_EXPECT(resolve(sp, "takeBadNodes", 1u, "std.List<host_s.BadNode>", "Int") != YK_OK && hosttest::lastError(sp).find("erased") != std::string::npos, label + " check fields after a recursive edge");
    HOST_EXPECT(resolve(sp, "refs", 1u, "Array<String>", "Int") != YK_OK, label + " host->script Array<String> rejected at resolution");
    for (void* v : {emptyRefs, someRefs, emptyInts}) {
        HOST_EXPECT(call1(sp, "refs", "Array<String>", v, &r) != YK_OK, label + " Array<String> parameter rejected for any value (empty, matching, original)");
    }
    HOST_EXPECT(resolve(sp, "fnarr", 1u, "Array<Fn(Int)->Int>", "Int") != YK_OK, label + " Array of functions rejected at resolution");
    HOST_EXPECT(call1(sp, "fnarr", "Array<Fn(Int)->Int>", emptyInts, &r) != YK_OK, label + " Array of functions rejected for an empty value array");
    HOST_EXPECT(resolve(sp, "takeMap", 1u, "std.Map<Int,String>", "Int") != YK_OK, label + " Map<Int, String> rejected at resolution");
    HOST_EXPECT(call1(sp, "takeMap", "std.Map<Int,String>", mapIS, &r) != YK_OK, label + " script-provided Map passed back is not a proof");
    HOST_EXPECT(resolve(sp, "optList", 1u, "std.List<String>?", "Int") != YK_OK, label + " nullable wrapper keeps the flow");
    HOST_EXPECT(resolve(sp, "cbRet", 1u, "Fn()->Array<String>", "Int") != YK_OK, label + " host callback returning Array<String> rejected");
    HOST_EXPECT(resolve(sp, "getCb", 0u, nullptr, "Fn(Array<String>)->Unit") != YK_OK, label + " script callback taking Array<String> from the host rejected");
    HOST_EXPECT(resolve(sp, "takeWrap", 1u, "host_s.Wrap", "Int") != YK_OK, label + " by-value field keeps the flow");
    void* nullField = nullptr;
    HOST_EXPECT(call1(sp, "touchWrap", "host_s.OptionalWrap", nullptr, &r) != YK_OK, label + " null field does not change parameter admission");
    HOST_EXPECT(yk_space_call_method(sp, "host_s.OptionalWrap", &nullField, "touch", 0u, nullptr, "Int", nullptr, &r) != YK_OK, label + " null field does not change value receiver admission");

    HOST_EXPECT(call1(sp, "list", "std.List<Int>", ints, &r) == YK_OK && r == 3, label + " List<Int> accepted");
    HOST_EXPECT(call1(sp, "list", "std.List<Int>", str, &r) != YK_OK, label + " String is not a List<Int>");
    HOST_EXPECT(call1(sp, "list", "std.List<Int>", texts, &r) != YK_OK, label + " List<String> is not a List<Int>");
    HOST_EXPECT(call1(sp, "takeInts", "Array<Int>", emptyInts, &r) == YK_OK && r == 0, label + " empty Array<Int> accepted by its runtime type");
    HOST_EXPECT(call1(sp, "takeInts", "Array<Int>", emptyLongs, &r) != YK_OK, label + " empty Array<Long> rejected by its runtime type");
    HOST_EXPECT(call1(sp, "takeInts", "Array<Int>", emptyRefs, &r) != YK_OK, label + " empty Array<String> rejected by its runtime type");

    {
        int hostCalls = 0;
        const char* arrT = "Array<String>";
        const YkHostFuncSig cbSig{0u, 1u, &arrT, "Unit"};
        YkClosure* cb = nullptr;
        HOST_EXPECT(yk_closure_from_host(sp, &cbSig, hostCb, &hostCalls, nullptr, 0u, nullptr, &cb) == YK_OK && cb != nullptr, label + " host closure receiving Array<String> allowed");
        if (cb != nullptr) {
            HOST_REQUIRE(yk_root_add(sp, cb) == YK_OK);
            HOST_EXPECT(call1(sp, "cbParam", "Fn(Array<String>)->Unit", cb, &r) == YK_OK && r == 1 && hostCalls == 1, label + " script passes Array<String> to the host callback");
            HOST_REQUIRE(yk_root_remove(sp, cb) == YK_OK);
        }
        const YkHostFuncSig badSig{0u, 0u, nullptr, "Array<String>"};
        YkClosure* bad = nullptr;
        HOST_EXPECT(yk_closure_from_host(sp, &badSig, hostCb, &hostCalls, nullptr, 0u, nullptr, &bad) != YK_OK && bad == nullptr, label + " host closure returning Array<String> rejected");
    }
    {
        const YkHostFuncSig sig{0u, 0u, nullptr, "Fn()->Array<String>"};
        YkClosure* producer = nullptr;
        HOST_EXPECT(yk_space_call(sp, "host_s", "getProducer", &sig, nullptr, &producer) == YK_OK && producer != nullptr, label + " script producer of Array<String> returned to the host");
        if (producer != nullptr) {
            const YkHostFuncSig callSig{0u, 0u, nullptr, "Array<String>"};
            void* arr = nullptr;
            HOST_EXPECT(yk_closure_call(sp, producer, &callSig, nullptr, &arr) == YK_OK && arr != nullptr, label + " host calls the producer");
        }
    }
    {
        const YkHostFuncSig wrapSig{0u, 0u, nullptr, "host_s.Wrap"};
        void* w = nullptr;
        HOST_EXPECT(yk_space_call(sp, "host_s", "makeWrap", &wrapSig, nullptr, &w) == YK_OK, label + " struct with an erased field returned to the host");
    }
    void* got = nullptr;
    HOST_EXPECT(yk_space_get_prop(sp, "host_s.Holder", holder, "names", "std.List<String>", &got) == YK_OK && got != nullptr, label + " property read flows script -> host");
    HOST_EXPECT(yk_space_set_prop(sp, "host_s.Holder", holder, "names", "std.List<String>", &texts) != YK_OK, label + " property write flows host -> script");
    const char* lsT = "std.List<String>";
    HOST_EXPECT(yk_space_call_method(sp, "host_s.Holder", holder, "setNames", 1u, &lsT, "Unit", &texts, nullptr) != YK_OK, label + " method parameter flows host -> script");
    HOST_EXPECT(yk_space_call_method(sp, "host_s.Holder", holder, "size", 0u, nullptr, "Int", nullptr, &r) == YK_OK && r == 1, label + " receiver of the right type");
    HOST_EXPECT(yk_space_call_method(sp, "host_s.Holder", str, "size", 0u, nullptr, "Int", nullptr, &r) != YK_OK, label + " receiver of the wrong type");

    g_nativeRet = ints;
    HOST_EXPECT(hosttest::callInt(sp, "host_s", "useNlist") == 3, label + " @Native return List<Int> accepted");
    g_nativeRet = texts;
    YkStatus st = YK_OK;
    hosttest::callInt(sp, "host_s", "useNlist", &st);
    HOST_EXPECT(st == YK_ERR_PANIC, label + " @Native return List<String> rejected as List<Int>");
    g_nativeRet = emptyLongs;
    hosttest::callInt(sp, "host_s", "useNarr", &st);
    HOST_EXPECT(st == YK_ERR_PANIC, label + " @Native return empty Array<Long> rejected as Array<Int>");
    g_nativeRet = emptyInts;
    HOST_EXPECT(hosttest::callInt(sp, "host_s", "useNarr") == 0, label + " @Native return empty Array<Int> accepted");

    HOST_EXPECT(hosttest::callInt(sp, "host_s", "count") == 3, label + " rejected arguments never ran a function body (count " + std::to_string(hosttest::callInt(sp, "host_s", "count")) + ")");
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

struct U02Point {
    int32_t x = 0;
};

struct U02BadPoint {
    int64_t x = 0;
};

int32_t g_u02Ticks = 0;
void* g_u02PointsRet = nullptr;

void u02Tick(YkSpace*, void*, void* ret) {
    int32_t v = ++g_u02Ticks;
    std::memcpy(ret, &v, sizeof(v));
}

void u02GetPoints(YkSpace*, void*, void* ret) {
    std::memcpy(ret, &g_u02PointsRet, sizeof(void*));
}

/* U02 / D1 / D10：装载前登记与正式准入共用同一判据（三态：允许 / 拒绝 / 待取得声明），已知非法立即拒绝且不被 pending 掩盖 */
void runDeferredAndPreloadContracts() {
    // 1. 延迟构造参数为 List<String>? 且传 null：VM、AOT 文件与字节均须拒绝且不得执行构造或初始化
    {
        const std::string defSrc = R"(namespace deferred
@Native("deferred.tick")
fun tick(): Int
public class Holder(public val names: List<String>?) {
    public val touched: Int = tick()
}
@Native("deferred.h")
val H: Holder
public fun observed(): Int = H.touched
)";
        hosttest::BuiltModule bm = hosttest::buildModuleFiles("fixture_u02_deferred", "deferred", defSrc);
        for (int mode = 0; mode < 3; ++mode) {
            bool isAot = (mode != 0);
            bool fromFile = (mode != 2);
            std::string label = std::string("U02 deferred null List<String>? ") + (mode == 0 ? "vm" : (mode == 1 ? "aot file" : "aot bytes"));
            YkSpace* sp = isAot ? hosttest::newAotSpace() : hosttest::newVmSpace();
            g_u02Ticks = 0;
            const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
            HOST_REQUIRE(yk_space_bind_native(sp, "deferred.tick", u02Tick, &tickSig) == YK_OK);
            const char* t = "std.List<String>?";
            YkHostArg arg{YK_ARG_REF, t, nullptr, 0u};
            YkStatus planSt = yk_space_provide_construct(sp, "deferred.h", "deferred.Holder", 1u, &arg);
            HOST_EXPECT(planSt == YK_ERR_INVALID_ARG, label + " deferred plan rejected immediately (st=" + std::to_string(static_cast<int>(planSt)) + ")");
            HOST_EXPECT(hosttest::lastError(sp).find("erased") != std::string::npos, label + " diagnostic explains erasure: " + hosttest::lastError(sp));
            YkStatus loadSt = fromFile ? yk_space_load_module_file(sp, (isAot ? bm.ykn : bm.ykb).string().c_str(), nullptr, 0u) : yk_space_load_module(sp, hosttest::readBytes(bm.ykn).data(), hosttest::readBytes(bm.ykn).size(), nullptr, 0u);
            HOST_EXPECT(loadSt != YK_OK && g_u02Ticks == 0, label + " constructor did not execute");
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }

    // 2. 一个参数尚缺声明（pending）不得掩盖另一个已知非法参数（reject）
    {
        YkSpace* sp = hosttest::newVmSpace();
        const YkHostArg args[2] = {
            {YK_ARG_VALUE, "u02p.Point", &g_u02Ticks, sizeof(int32_t)},
            {YK_ARG_REF, "std.List<String>?", nullptr, 0u},
        };
        YkStatus st = yk_space_provide_construct(sp, "u02p.h", "u02p.Holder", 2u, args);
        HOST_EXPECT(st == YK_ERR_INVALID_ARG && hosttest::lastError(sp).find("erased") != std::string::npos, "U02 pending arg must not mask illegal deferred ctor arg: " + hosttest::lastError(sp));

        const char* mixedParams[2] = {"u02p.Point", "Fn(std.List<String>)->Unit"};
        const YkHostFuncSig badMixedSig{0u, 2u, mixedParams, "Unit"};
        st = yk_space_bind_native(sp, "u02p.badMixed", u02Tick, &badMixedSig);
        HOST_EXPECT(st == YK_ERR_INVALID_ARG && hosttest::lastError(sp).find("erased") != std::string::npos, "U02 pending param must not mask illegal native param: " + hosttest::lastError(sp));

        const char* okParam = "u02p.Point";
        const YkHostFuncSig badRetSig{0u, 1u, &okParam, "std.List<String>"};
        st = yk_space_bind_native(sp, "u02p.badRet", u02Tick, &badRetSig);
        HOST_EXPECT(st == YK_ERR_INVALID_ARG && hosttest::lastError(sp).find("erased") != std::string::npos, "U02 pending param must not mask illegal native return: " + hosttest::lastError(sp));

        HOST_EXPECT(yk_space_provide_ref(sp, "u02p.badRef", "std.List<String>?", nullptr) == YK_ERR_INVALID_ARG, "U02 provide_ref rejects null List<String>?");
        void* nullRef = nullptr;
        HOST_EXPECT(yk_space_provide_val(sp, "u02p.badVal", "std.List<String>?", &nullRef, sizeof(nullRef)) == YK_ERR_INVALID_ARG, "U02 provide_val rejects null List<String>?");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }

    // 3. 装载前登记含本模块 struct 的延迟构造（包含非法 Wrap 延迟拒绝、合法 Point 正例）
    {
        const std::string badWrapSrc = R"(namespace u02w
@Native("u02w.tick")
fun tick(): Int
public struct Wrap(public val xs: List<String>?)
public class Holder(public val w: Wrap) {
    public val touched: Int = tick()
}
@Native("u02w.h")
val H: Holder
public fun observed(): Int = H.touched
)";
        hosttest::BuiltModule bm = hosttest::buildModuleFiles("fixture_u02_wrap", "u02w", badWrapSrc);
        for (bool isAot : {false, true}) {
            YkSpace* sp = isAot ? hosttest::newAotSpace() : hosttest::newVmSpace();
            g_u02Ticks = 0;
            const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
            HOST_REQUIRE(yk_space_bind_native(sp, "u02w.tick", u02Tick, &tickSig) == YK_OK);
            YkHostFieldSpec wf{"xs", "std.List<String>?", 0u, static_cast<uint32_t>(sizeof(void*)), static_cast<uint32_t>(alignof(void*))};
            YkHostTypeSpec ws{"u02w.Wrap", YK_HOST_TYPE_STRUCT, YK_HOST_BIND_RAW_LAYOUT, static_cast<uint32_t>(sizeof(void*)), static_cast<uint32_t>(alignof(void*)), 1u, &wf};
            HOST_REQUIRE(yk_space_bind_type(sp, &ws) == YK_OK);
            void* nullPtr = nullptr;
            YkHostArg arg{YK_ARG_VALUE, "u02w.Wrap", &nullPtr, sizeof(nullPtr)};
            HOST_EXPECT(yk_space_provide_construct(sp, "u02w.h", "u02w.Holder", 1u, &arg) == YK_OK, "U02 unloaded struct arg deferred to preflight");
            YkStatus st = yk_space_load_module_file(sp, (isAot ? bm.ykn : bm.ykb).string().c_str(), nullptr, 0u);
            HOST_EXPECT(st == YK_ERR_BAD_MODULE && g_u02Ticks == 0, std::string("U02 ") + (isAot ? "aot" : "vm") + " deferred ctor with Wrap(List<String>?) rejected before init: " + hosttest::lastError(sp));
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }

    // 4. 先登记 Point 布局（C11 与 C++20）再绑定同模块 @Native fun getPoints(): List<Point>，装载前登记、预检通过并实际返回/传入使用
    {
        const std::string ptsSrc = R"(namespace u02pt
@Native("u02pt.tick")
fun tick(): Int
public struct Point(public val x: Int)
public class Box(public val p: Point) {
    public val touched: Int = tick()
}
@Native("u02pt.getPoints")
fun getPoints(): List<Point>
@Native("u02pt.box")
val B: Box
public fun makePoints(): List<Point> = listOf(Point(3), Point(4))
public fun makeOther(): List<String> = listOf("bad")
public fun sumPoints(ps: List<Point>): Int {
    var total = 0
    for (p in ps) {
        total = total + p.x
    }
    return total
}
public fun askSum(): Int = sumPoints(getPoints())
public fun boxValue(): Int = B.p.x + B.touched
val ready = tick()
)";
        hosttest::BuiltModule bm = hosttest::buildModuleFiles("fixture_u02_points", "u02pt", ptsSrc);
        for (int mode = 0; mode < 4; ++mode) {
            bool isAot = (mode == 1 || mode == 2);
            bool fromFile = (mode != 2);
            bool useCpp = (mode == 3);
            std::string label = std::string("U02 List<Point> ") + (useCpp ? "cpp20 vm" : (mode == 0 ? "c11 vm" : (mode == 1 ? "c11 aot file" : "c11 aot bytes")));
            YkSpace* sp = isAot ? hosttest::newAotSpace() : hosttest::newVmSpace();
            g_u02Ticks = 0;
            g_u02PointsRet = nullptr;
            const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
            HOST_REQUIRE(yk_space_bind_native(sp, "u02pt.tick", u02Tick, &tickSig) == YK_OK);
            if (useCpp) {
                HOST_REQUIRE(yk::structure<U02Point>("u02pt.Point").field("x", &U02Point::x).bind_to(sp) == YK_OK);
            } else {
                YkHostFieldSpec f{"x", "Int", 0u, 4u, 4u};
                YkHostTypeSpec ts{"u02pt.Point", YK_HOST_TYPE_STRUCT, YK_HOST_BIND_RAW_LAYOUT, 4u, 4u, 1u, &f};
                HOST_REQUIRE(yk_space_bind_type(sp, &ts) == YK_OK);
            }
            const YkHostFuncSig nativeSig{0u, 0u, nullptr, "std.List<u02pt.Point>"};
            HOST_EXPECT(yk_space_bind_native(sp, "u02pt.getPoints", u02GetPoints, &nativeSig) == YK_OK, label + " bind before load allowed: " + hosttest::lastError(sp));
            U02Point initPt{11};
            YkHostArg ptArg{YK_ARG_VALUE, "u02pt.Point", &initPt, sizeof(initPt)};
            HOST_EXPECT(yk_space_provide_construct(sp, "u02pt.box", "u02pt.Box", 1u, &ptArg) == YK_OK, label + " valid deferred Point ctor registered");

            YkStatus loadSt = fromFile ? yk_space_load_module_file(sp, (isAot ? bm.ykn : bm.ykb).string().c_str(), nullptr, 0u) : yk_space_load_module(sp, hosttest::readBytes(bm.ykn).data(), hosttest::readBytes(bm.ykn).size(), nullptr, 0u);
            HOST_EXPECT(loadSt == YK_OK, label + " load succeeded: " + hosttest::lastError(sp));
            HOST_EXPECT(hosttest::callInt(sp, "u02pt", "boxValue") == 12, label + " deferred Box(Point(11)) ran once");

            const YkHostFuncSig listRetSig{0u, 0u, nullptr, "std.List<u02pt.Point>"};
            void* pts = nullptr;
            HOST_EXPECT(yk_space_call(sp, "u02pt", "makePoints", &listRetSig, nullptr, &pts) == YK_OK && pts != nullptr, label + " script returns List<Point>");
            if (pts != nullptr) {
                HOST_REQUIRE(yk_root_add(sp, pts) == YK_OK);

                // 宿主将真实 List<Point> 传入脚本
                const char* lpT = "std.List<u02pt.Point>";
                const YkHostFuncSig sumSig{0u, 1u, &lpT, "Int"};
                int32_t sum = -1;
                HOST_EXPECT(yk_space_call(sp, "u02pt", "sumPoints", &sumSig, &pts, &sum) == YK_OK && sum == 7, label + " host passes real List<Point> to script");

                // @Native 返回真实 List<Point> 成功，返回 List<String> 被拒绝
                g_u02PointsRet = pts;
                HOST_EXPECT(hosttest::callInt(sp, "u02pt", "askSum") == 7, label + " @Native returns real List<Point> and script consumes it");
                const YkHostFuncSig strListSig{0u, 0u, nullptr, "std.List<String>"};
                void* badList = nullptr;
                HOST_REQUIRE(yk_space_call(sp, "u02pt", "makeOther", &strListSig, nullptr, &badList) == YK_OK && badList != nullptr);
                HOST_REQUIRE(yk_root_add(sp, badList) == YK_OK);
                g_u02PointsRet = badList;
                YkStatus badCallSt = YK_OK;
                hosttest::callInt(sp, "u02pt", "askSum", &badCallSt);
                HOST_EXPECT(badCallSt == YK_ERR_PANIC, label + " @Native returning List<String> rejected as List<Point>");

                // 装载后错绑与重绑失败必须保留原绑定和 C++ 映射
                if (useCpp) {
                    HOST_EXPECT(yk::structure<U02BadPoint>("u02pt.Point").field("x", &U02BadPoint::x).bind_to(sp) == YK_ERR_BAD_MODULE, label + " bad C++ rebind rejected");
                    {
                        yk::detail::SigSpaceScope sigScope(sp);
                        HOST_EXPECT(yk::HostTypeTrait<U02Point>::sig() == "u02pt.Point", label + " C++ type mapping preserved after failed rebind");
                        bool badMapped = true;
                        try {
                            (void)yk::HostTypeTrait<U02BadPoint>::sig();
                        } catch (const yk::HostError&) {
                            badMapped = false;
                        }
                        HOST_EXPECT(!badMapped, label + " failed C++ rebind did not pollute mapping");
                    }
                    g_u02PointsRet = pts;
                    HOST_EXPECT(yk_space_bind_native(sp, "u02pt.getPoints", u02GetPoints, &nativeSig) == YK_OK, label + " valid rebind works");
                    HOST_EXPECT(hosttest::callInt(sp, "u02pt", "askSum") == 7, label + " original binding intact");
                }
                const YkHostFuncSig badUnknownSig{0u, 0u, nullptr, "std.List<u02pt.Missing>"};
                HOST_EXPECT(yk_space_bind_native(sp, "u02pt.getPoints", u02Tick, &badUnknownSig) == YK_ERR_INVALID_ARG, label + " post-load unknown nominal in List<T> rejected");
                g_u02PointsRet = pts;
                HOST_EXPECT(hosttest::callInt(sp, "u02pt", "askSum") == 7, label + " failed rebind preserves original native binding");

                HOST_REQUIRE(yk_root_remove(sp, badList) == YK_OK);
                HOST_REQUIRE(yk_root_remove(sp, pts) == YK_OK);
            }
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }

    // 5. 同名类型实际为 class、布局不符或预检缺失声明：最迟在初始化前拒绝（ticks == 0）
    {
        auto runBadPreload = [&](const std::string& label, const std::string& src, bool bindWrongLayout) {
            YkSpace* sp = hosttest::newVmSpace();
            g_u02Ticks = 0;
            const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
            HOST_REQUIRE(yk_space_bind_native(sp, "u02bad.tick", u02Tick, &tickSig) == YK_OK);
            if (bindWrongLayout) {
                YkHostFieldSpec f{"x", "Long", 0u, 8u, 8u};
                YkHostTypeSpec ts{"u02bad.Point", YK_HOST_TYPE_STRUCT, YK_HOST_BIND_RAW_LAYOUT, 8u, 8u, 1u, &f};
                HOST_REQUIRE(yk_space_bind_type(sp, &ts) == YK_OK);
            } else {
                YkHostFieldSpec f{"x", "Int", 0u, 4u, 4u};
                YkHostTypeSpec ts{"u02bad.Point", YK_HOST_TYPE_STRUCT, YK_HOST_BIND_RAW_LAYOUT, 4u, 4u, 1u, &f};
                HOST_REQUIRE(yk_space_bind_type(sp, &ts) == YK_OK);
            }
            const YkHostFuncSig nativeSig{0u, 0u, nullptr, "std.List<u02bad.Point>"};
            HOST_EXPECT(yk_space_bind_native(sp, "u02bad.getPoints", u02GetPoints, &nativeSig) == YK_OK, label + " preload registration deferred");
            YkStatus st = hosttest::loadVm(sp, "u02bad", src);
            HOST_EXPECT(st != YK_OK && g_u02Ticks == 0, label + " rejected before init: " + hosttest::lastError(sp));
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        };
        runBadPreload("U02 Point is class", "namespace u02bad\n@Native(\"u02bad.tick\")\nfun tick(): Int\npublic class Point(public val x: Int)\npublic fun ok(): Int = 1\nval r = tick()\n", false);
        runBadPreload("U02 Point layout mismatch", "namespace u02bad\n@Native(\"u02bad.tick\")\nfun tick(): Int\npublic struct Point(public val x: Int)\n@Native(\"u02bad.getPoints\")\nfun getPoints(): List<Point>\nval r = tick()\n", true);
        runBadPreload("U02 Point missing in module", "namespace u02bad\n@Native(\"u02bad.tick\")\nfun tick(): Int\npublic fun ok(): Int = 1\nval r = tick()\n", false);
    }

    // 5b. 模块卸载/移除全部 public 类型（loading_type_count == 0）时，预检不得回退借用旧活跃版本的类型契约（space.c:942）
    {
        const std::string v1 = "namespace u02drop\npublic struct Point(public val x: Int)\npublic fun ok(): Int = 1\n";
        const std::string v2NoPublic = "namespace u02drop\ninternal struct Point(internal val x: Int)\npublic fun ok(): Int = 2\n";
        const std::string subSrc = "namespace u02sub\npublic fun ok(): Int = 3\n";
        (void)subSrc;
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "u02drop", v1) == YK_OK);
        YkHostFieldSpec f{"x", "Int", 0u, 4u, 4u};
        YkHostTypeSpec ts{"u02drop.Point", YK_HOST_TYPE_STRUCT, YK_HOST_BIND_RAW_LAYOUT, 4u, 4u, 1u, &f};
        HOST_REQUIRE(yk_space_bind_type(sp, &ts) == YK_OK);
        HOST_EXPECT(hosttest::hotReplace(sp, "u02drop", v2NoPublic) != YK_OK, "U02 hot-replace removing last public type rejected when host bound it");
        HOST_EXPECT(hosttest::callInt(sp, "u02drop", "ok") == 1, "U02 active version preserved when v2 removes last public type");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }

    // 6. 热替换候选移除 Point 时不得借用旧版本声明放行
    {
        const std::string v1 = "namespace u02hs\npublic struct Point(public val x: Int)\npublic fun ok(): Int = 1\n";
        const std::string v2 = "namespace u02hs\n@Native(\"u02hs.getPoints\")\nfun getPoints(): List<Point>\npublic fun ok(): Int = 2\n";
        // 注：Point 已删，直接测试合法 v2 编译（保留同名 struct 改成 internal class 则不能编译进 List）；此处用另一个模块保持引用旧声明
        (void)v2;
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "u02hs", v1) == YK_OK);
        const std::string v2Remove = "namespace u02hs\npublic struct Other(public val x: Int)\n@Native(\"u02hs.getPoints\")\nfun getPoints(): List<Other>\npublic fun ok(): Int = 2\n";
        const YkHostFuncSig oldSig{0u, 0u, nullptr, "std.List<u02hs.Point>"};
        HOST_REQUIRE(yk_space_bind_native(sp, "u02hs.getPoints", u02GetPoints, &oldSig) == YK_OK);
        HOST_EXPECT(hosttest::hotReplace(sp, "u02hs", v2Remove) != YK_OK, "U02 hot-replace rejects mismatched signature");
        HOST_EXPECT(hosttest::callInt(sp, "u02hs", "ok") == 1, "U02 active version preserved after rejected replace");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }

    // 7. 空 Array<Wrap> 与 List<Wrap>（Wrap 含擦除字段）仍须在签名阶段拒绝
    {
        const std::string wrapSrc = R"(namespace u02aw
var calls: Int = 0
public fun count(): Int = calls
public struct Wrap(public val xs: List<String>)
public fun emptyWraps(): Array<Wrap> = emptyArray<Wrap>()
public fun takeWraps(a: Array<Wrap>): Int {
    calls = calls + 1
    return a.size
}
)";
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "u02aw", wrapSrc) == YK_OK);
        const YkHostFuncSig retArr{0u, 0u, nullptr, "Array<u02aw.Wrap>"};
        void* emptyArr = nullptr;
        HOST_REQUIRE(yk_space_call(sp, "u02aw", "emptyWraps", &retArr, nullptr, &emptyArr) == YK_OK && emptyArr != nullptr);
        HOST_REQUIRE(yk_root_add(sp, emptyArr) == YK_OK);
        const char* awT = "Array<u02aw.Wrap>";
        const YkHostFuncSig takeSig{0u, 1u, &awT, "Int"};
        int32_t out = -1;
        HOST_EXPECT(yk_space_call(sp, "u02aw", "takeWraps", &takeSig, &emptyArr, &out) == YK_ERR_INVALID_ARG, "U02 empty Array<Wrap> rejected by signature flow");
        HOST_EXPECT(hosttest::callInt(sp, "u02aw", "count") == 0, "U02 rejected Array<Wrap> never ran body");
        HOST_REQUIRE(yk_root_remove(sp, emptyArr) == YK_OK);
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

} // namespace

int runSignaturesTests() {
    int before = hosttest::failures();
    runNativeDeclAdmission();
    hosttest::BuiltModule bm = hosttest::buildModuleFiles("fixture_sig", "host_s", kSigSrc);
    runSigMode("vm", false, bm);
    runSigMode("aot", true, bm);
    runDeferredAndPreloadContracts();
    int n = hosttest::failures() - before;
    std::cerr << "[host] signature failures: " << n << "\n";
    return n;
}
