#include "batch7_common.hpp"
#include "batch7r_tests.h"

/*
 * D10 / T05：先按流向递归判定签名准入（任一逻辑实参被擦除的实例只允许脚本流向宿主，函数参数反转流向），再严格核验实际值；
 * 空容器、内容碰巧匹配与原样回传都不构成类型证明；拒绝入参时目标函数体不执行；@Native 声明中静态违反流向的位置在编译期拒绝
 */

namespace {

const char* const kSigSrc = R"(namespace b7s

var calls: Int = 0
public fun count(): Int = calls
fun hit(): Int {
    calls = calls + 1
    return calls
}

@Native("b7s.nlist")
fun nlist(): List<Int>

@Native("b7s.narr")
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
    B7_REQUIRE(yk_space_call(sp, "b7s", fn, &sig, nullptr, &r) == YK_OK && r != nullptr);
    B7_REQUIRE(yk_root_add(sp, r) == YK_OK);
    return r;
}

YkStatus call1(YkSpace* sp, const char* fn, const char* paramType, void* arg, int32_t* out) {
    const YkHostFuncSig sig{0u, 1u, &paramType, "Int"};
    return yk_space_call(sp, "b7s", fn, &sig, &arg, out);
}

YkStatus resolve(YkSpace* sp, const char* fn, uint32_t n, const char* paramType, const char* retType) {
    const YkHostFuncSig sig{0u, n, n > 0u ? &paramType : nullptr, retType};
    YkFuncHandle* h = nullptr;
    YkStatus st = yk_space_resolve_func(sp, "b7s", fn, &sig, &h);
    if (h != nullptr) {
        B7_REQUIRE(yk_func_handle_release(sp, h) == YK_OK);
    }
    return st;
}

void hostCb(YkSpace*, void* userData, const void* const*, uint32_t, void*, void*) {
    ++*static_cast<int*>(userData);
}

/* 编译期准入：只看签名流向，不涉及运行时 */
bool compiles(const std::string& src, std::string* diag) {
    std::string path = "b7sn.yk";
    YkCompileOptions opts{};
    opts.module_name = "b7sn";
    opts.file_path = path.c_str();
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    YkCompileResult* res = yk_compile(&opts);
    B7_REQUIRE(res != nullptr);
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
        {"@Native(\"b7sn.f\")\nfun f(): List<String>\n", false},
        {"@Native(\"b7sn.f\")\nfun f(): Map<Int, String>\n", false},
        {"@Native(\"b7sn.f\")\nfun f(): List<Int>\n", true},
        {"@Native(\"b7sn.g\")\nfun g(a: List<String>)\n", true},
        {"@Native(\"b7sn.h\")\nfun h(cb: (Array<String>) -> Unit)\n", false},
        {"@Native(\"b7sn.k\")\nfun k(cb: () -> Array<String>)\n", true},
        {"@Native(\"b7sn.m\")\nfun m(cb: ((List<String>) -> Unit) -> Unit)\n", true},
        {"@Native(\"b7sn.q\")\nfun q(cb: (() -> List<String>) -> Unit)\n", false},
        {"@Native(\"b7sn.v\")\nval V: List<String>\n", false},
        {"@Native(\"b7sn.v\")\nval V: Array<String>?\n", false},
        {"@Native(\"b7sn.w\")\nval W: (Array<String>) -> Unit\n", true},
        {"@Native(\"b7sn.w\")\nval W: () -> Array<String>\n", false},
        {"@Native(\"b7sn.i\")\nval I: Array<Int>\n", true},
        {"public enum Packet { None, Some(xs: List<String>) }\n@Native(\"b7sn.f\")\nfun f(): Packet\n", false},
        {"public enum Packet { None, Some(xs: List<String>) }\n@Native(\"b7sn.f\")\nfun f(p: Packet)\n", true},
        {"public struct Packet(public val xs: InlineArray<List<String>,2>)\n@Native(\"b7sn.f\")\nfun f(): Packet\n", false},
        {"public enum Packet { None, Some(xs: List<Int>) }\n@Native(\"b7sn.f\")\nfun f(): Packet\n", true},
    };
    for (const Decl& d : decls) {
        std::string diag;
        bool ok = compiles(std::string("namespace b7sn\n\n") + d.text, &diag);
        B7_EXPECT(ok == d.ok, std::string("D10 @Native admission: ") + d.text + (ok ? " compiled" : (" rejected: " + diag)));
        if (!d.ok && !ok) {
            B7_EXPECT(diag.find("erased") != std::string::npos, std::string("D10 @Native diagnostic explains erasure: ") + diag);
        }
    }
    B7_EXPECT(compiles("namespace b7sn\n\nfun local(): List<String> = listOf(\"a\")\npublic fun use(a: List<String>): Int = a.size\npublic fun mk(): Map<Int, String> = mapOf(1 to \"x\")\n", nullptr),
              "D10 ordinary generic code keeps compiling");
}

void runSigMode(const char* modeName, bool aot, const b7::BuiltModule& bm) {
    std::string label = std::string("D10 ") + modeName;
    YkSpace* sp = aot ? b7::newAotSpace() : b7::newVmSpace();
    const YkHostFuncSig retListSig{0u, 0u, nullptr, "std.List<Int>"};
    const YkHostFuncSig retArrSig{0u, 0u, nullptr, "Array<Int>"};
    B7_REQUIRE(yk_space_bind_native(sp, "b7s.nlist", nativeRet, &retListSig) == YK_OK);
    B7_REQUIRE(yk_space_bind_native(sp, "b7s.narr", nativeRet, &retArrSig) == YK_OK);
    std::vector<uint8_t> bytes = b7::readBytes(aot ? bm.ykn : bm.ykb);
    B7_REQUIRE(yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u) == YK_OK);

    void* emptyRefs = callRef(sp, "emptyRefs", "Array<String>");
    void* someRefs = callRef(sp, "someRefs", "Array<String>");
    void* emptyInts = callRef(sp, "emptyInts", "Array<Int>");
    void* emptyLongs = callRef(sp, "emptyLongs", "Array<Long>");
    void* ints = callRef(sp, "ints", "std.List<Int>");
    void* texts = callRef(sp, "texts", "std.List<String>");
    void* mapIS = callRef(sp, "mapIS", "std.Map<Int,String>");
    void* holder = callRef(sp, "makeHolder", "b7s.Holder");
    void* str = yk_string_from_cstr(sp, "not a list");
    B7_REQUIRE(yk_root_add(sp, str) == YK_OK);

    int32_t r = -1;
    B7_EXPECT(resolve(sp, "refs", 1u, "Array<String>", "Int") != YK_OK, label + " host->script Array<String> rejected at resolution");
    for (void* v : {emptyRefs, someRefs, emptyInts}) {
        B7_EXPECT(call1(sp, "refs", "Array<String>", v, &r) != YK_OK, label + " Array<String> parameter rejected for any value (empty, matching, original)");
    }
    B7_EXPECT(resolve(sp, "fnarr", 1u, "Array<Fn(Int)->Int>", "Int") != YK_OK, label + " Array of functions rejected at resolution");
    B7_EXPECT(call1(sp, "fnarr", "Array<Fn(Int)->Int>", emptyInts, &r) != YK_OK, label + " Array of functions rejected for an empty value array");
    B7_EXPECT(resolve(sp, "takeMap", 1u, "std.Map<Int,String>", "Int") != YK_OK, label + " Map<Int, String> rejected at resolution");
    B7_EXPECT(call1(sp, "takeMap", "std.Map<Int,String>", mapIS, &r) != YK_OK, label + " script-provided Map passed back is not a proof");
    B7_EXPECT(resolve(sp, "optList", 1u, "std.List<String>?", "Int") != YK_OK, label + " nullable wrapper keeps the flow");
    B7_EXPECT(resolve(sp, "cbRet", 1u, "Fn()->Array<String>", "Int") != YK_OK, label + " host callback returning Array<String> rejected");
    B7_EXPECT(resolve(sp, "getCb", 0u, nullptr, "Fn(Array<String>)->Unit") != YK_OK, label + " script callback taking Array<String> from the host rejected");
    B7_EXPECT(resolve(sp, "takeWrap", 1u, "b7s.Wrap", "Int") != YK_OK, label + " by-value field keeps the flow");
    void* nullField = nullptr;
    B7_EXPECT(call1(sp, "touchWrap", "b7s.OptionalWrap", nullptr, &r) != YK_OK, label + " null field does not change parameter admission");
    B7_EXPECT(yk_space_call_method(sp, "b7s.OptionalWrap", &nullField, "touch", 0u, nullptr, "Int", nullptr, &r) != YK_OK, label + " null field does not change value receiver admission");

    B7_EXPECT(call1(sp, "list", "std.List<Int>", ints, &r) == YK_OK && r == 3, label + " List<Int> accepted");
    B7_EXPECT(call1(sp, "list", "std.List<Int>", str, &r) != YK_OK, label + " String is not a List<Int>");
    B7_EXPECT(call1(sp, "list", "std.List<Int>", texts, &r) != YK_OK, label + " List<String> is not a List<Int>");
    B7_EXPECT(call1(sp, "takeInts", "Array<Int>", emptyInts, &r) == YK_OK && r == 0, label + " empty Array<Int> accepted by its runtime type");
    B7_EXPECT(call1(sp, "takeInts", "Array<Int>", emptyLongs, &r) != YK_OK, label + " empty Array<Long> rejected by its runtime type");
    B7_EXPECT(call1(sp, "takeInts", "Array<Int>", emptyRefs, &r) != YK_OK, label + " empty Array<String> rejected by its runtime type");

    {
        int hostCalls = 0;
        const char* arrT = "Array<String>";
        const YkHostFuncSig cbSig{0u, 1u, &arrT, "Unit"};
        YkClosure* cb = nullptr;
        B7_EXPECT(yk_closure_from_host(sp, &cbSig, hostCb, &hostCalls, nullptr, 0u, nullptr, &cb) == YK_OK && cb != nullptr, label + " host closure receiving Array<String> allowed");
        if (cb != nullptr) {
            B7_REQUIRE(yk_root_add(sp, cb) == YK_OK);
            B7_EXPECT(call1(sp, "cbParam", "Fn(Array<String>)->Unit", cb, &r) == YK_OK && r == 1 && hostCalls == 1, label + " script passes Array<String> to the host callback");
            B7_REQUIRE(yk_root_remove(sp, cb) == YK_OK);
        }
        const YkHostFuncSig badSig{0u, 0u, nullptr, "Array<String>"};
        YkClosure* bad = nullptr;
        B7_EXPECT(yk_closure_from_host(sp, &badSig, hostCb, &hostCalls, nullptr, 0u, nullptr, &bad) != YK_OK && bad == nullptr, label + " host closure returning Array<String> rejected");
    }
    {
        const YkHostFuncSig sig{0u, 0u, nullptr, "Fn()->Array<String>"};
        YkClosure* producer = nullptr;
        B7_EXPECT(yk_space_call(sp, "b7s", "getProducer", &sig, nullptr, &producer) == YK_OK && producer != nullptr, label + " script producer of Array<String> returned to the host");
        if (producer != nullptr) {
            const YkHostFuncSig callSig{0u, 0u, nullptr, "Array<String>"};
            void* arr = nullptr;
            B7_EXPECT(yk_closure_call(sp, producer, &callSig, nullptr, &arr) == YK_OK && arr != nullptr, label + " host calls the producer");
        }
    }
    {
        const YkHostFuncSig wrapSig{0u, 0u, nullptr, "b7s.Wrap"};
        void* w = nullptr;
        B7_EXPECT(yk_space_call(sp, "b7s", "makeWrap", &wrapSig, nullptr, &w) == YK_OK, label + " struct with an erased field returned to the host");
    }
    void* got = nullptr;
    B7_EXPECT(yk_space_get_prop(sp, "b7s.Holder", holder, "names", "std.List<String>", &got) == YK_OK && got != nullptr, label + " property read flows script -> host");
    B7_EXPECT(yk_space_set_prop(sp, "b7s.Holder", holder, "names", "std.List<String>", &texts) != YK_OK, label + " property write flows host -> script");
    const char* lsT = "std.List<String>";
    B7_EXPECT(yk_space_call_method(sp, "b7s.Holder", holder, "setNames", 1u, &lsT, "Unit", &texts, nullptr) != YK_OK, label + " method parameter flows host -> script");
    B7_EXPECT(yk_space_call_method(sp, "b7s.Holder", holder, "size", 0u, nullptr, "Int", nullptr, &r) == YK_OK && r == 1, label + " receiver of the right type");
    B7_EXPECT(yk_space_call_method(sp, "b7s.Holder", str, "size", 0u, nullptr, "Int", nullptr, &r) != YK_OK, label + " receiver of the wrong type");

    g_nativeRet = ints;
    B7_EXPECT(b7::callInt(sp, "b7s", "useNlist") == 3, label + " @Native return List<Int> accepted");
    g_nativeRet = texts;
    YkStatus st = YK_OK;
    b7::callInt(sp, "b7s", "useNlist", &st);
    B7_EXPECT(st == YK_ERR_PANIC, label + " @Native return List<String> rejected as List<Int>");
    g_nativeRet = emptyLongs;
    b7::callInt(sp, "b7s", "useNarr", &st);
    B7_EXPECT(st == YK_ERR_PANIC, label + " @Native return empty Array<Long> rejected as Array<Int>");
    g_nativeRet = emptyInts;
    B7_EXPECT(b7::callInt(sp, "b7s", "useNarr") == 0, label + " @Native return empty Array<Int> accepted");

    B7_EXPECT(b7::callInt(sp, "b7s", "count") == 3, label + " rejected arguments never ran a function body (count " + std::to_string(b7::callInt(sp, "b7s", "count")) + ")");
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

} // namespace

int runBatch7rSigTests() {
    int before = b7::failures();
    runNativeDeclAdmission();
    b7::BuiltModule bm = b7::buildModuleFiles("b7r_sig", "b7s", kSigSrc);
    runSigMode("vm", false, bm);
    runSigMode("aot", true, bm);
    int n = b7::failures() - before;
    std::cerr << "[batch7r] signature failures: " << n << "\n";
    return n;
}
