#include "host_support.hpp"
#include "host_groups.h"

#include "yaniko/bind.hpp"

/* S02：模块装载后登记或重新登记的宿主类型绑定立即原子核对（D1）；S03：参数、返回、值类型接收者、字段、嵌套值与闭包共用同一签名核验 */

namespace {

const char* const kContractSrc = R"(namespace host_c

public struct Duo(public val x: Int, public val y: Int)

public fun sum(p: Duo): Int = p.x * 10 + p.y

public struct Holder(public val cb: (Int) -> Int) {
    public fun get(): (Int) -> Int = cb
    public fun apply(v: Int): Int = cb(v)
}

public struct Outer(public val inner: Holder, public val tag: Int)

public fun correct(): (Int) -> Int = { x -> x + 1 }
public fun different(): (Float) -> Float = { x -> x }
public fun take(h: Holder): (Int) -> Int = h.cb
public fun outerApply(o: Outer): Int = o.inner.cb(o.tag)
public fun maybeApply(h: Holder?): Int = h?.cb?.invoke(4) ?: -1

public fun make(): () -> String? = { null }
public fun makeText(): () -> String? = { "t" }
public fun receive(cb: () -> String?): Int = if (cb() == null) 1 else 0
public fun control(): Int = receive(make())

internal fun three(): Int = 3
public fun nullableFn(flag: Boolean): (() -> Int)? = if (flag) ::three else null
public fun callNullableFn(cb: (() -> Int)?): Int = cb?.invoke() ?: -1
)";

const char* const kDependentSrc = R"(namespace host_d

import host_c.*

@Native("host_d.echo")
internal fun echo(d: Duo): Int

public fun viaHost(): Int = echo(Duo(1, 2))
)";

struct HostDuo {
    int32_t x;
    int32_t y;
};

void nativeEcho(YkSpace*, void* args, void* ret) {
    HostDuo d{};
    std::memcpy(&d, args, sizeof(d));
    int32_t r = d.x * 10 + d.y;
    std::memcpy(ret, &r, sizeof(r));
}

YkHostTypeSpec duoSpec(YkHostFieldSpec (&fields)[2], bool swapped) {
    fields[0] = YkHostFieldSpec{"x", "Int", swapped ? 4u : 0u, 4u, 4u};
    fields[1] = YkHostFieldSpec{"y", "Int", swapped ? 0u : 4u, 4u, 4u};
    YkHostTypeSpec spec{};
    spec.qualified_name = "host_c.Duo";
    spec.kind = YK_HOST_TYPE_STRUCT;
    spec.flags = YK_HOST_BIND_RAW_LAYOUT;
    spec.size = 8u;
    spec.align = 4u;
    spec.field_count = 2u;
    spec.fields = fields;
    return spec;
}

YkSpace* loadContracts(const hosttest::BuiltModule& bm, bool aot) {
    YkSpace* sp = aot ? hosttest::newAotSpace() : hosttest::newVmSpace();
    YkStatus st = yk_space_load_module_file(sp, (aot ? bm.ykn : bm.ykb).string().c_str(), nullptr, 0u);
    if (st != YK_OK) {
        std::cerr << "load host_c failed: " << hosttest::lastError(sp) << "\n";
    }
    HOST_REQUIRE(st == YK_OK);
    return sp;
}

YkStatus loadDependent(YkSpace* sp) {
    const YkHostFuncSig sig{0u, 1u, nullptr, "Int"};
    const char* duo = "host_c.Duo";
    YkHostFuncSig echoSig = sig;
    echoSig.param_types = &duo;
    HOST_REQUIRE(yk_space_bind_native(sp, "host_d.echo", nativeEcho, &echoSig) == YK_OK);
    auto bc = hosttest::compileVmWithDep("host_d", kDependentSrc, "host_c", kContractSrc);
    return yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u);
}

// S02：C11 先装载后登记、重新登记失败保留原绑定；先登记后装载仍在装载时拒绝
void runPostLoadBindingC11(const hosttest::BuiltModule& bm, bool aot) {
    std::string label = std::string("S02 C11 ") + (aot ? "aot" : "vm");
    YkHostFieldSpec fields[2];
    {
        YkSpace* sp = aot ? hosttest::newAotSpace() : hosttest::newVmSpace();
        YkHostTypeSpec bad = duoSpec(fields, true);
        HOST_EXPECT(yk_space_bind_type(sp, &bad) == YK_OK, label + " registration before load is deferred");
        YkStatus st = yk_space_load_module_file(sp, (aot ? bm.ykn : bm.ykb).string().c_str(), nullptr, 0u);
        HOST_EXPECT(st == YK_ERR_BAD_MODULE, label + " load rejected by earlier mismatched registration");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    {
        YkSpace* sp = loadContracts(bm, aot);
        YkHostTypeSpec bad = duoSpec(fields, true);
        YkStatus st = yk_space_bind_type(sp, &bad);
        HOST_EXPECT(st == YK_ERR_BAD_MODULE, label + " first registration after load is checked immediately");
        HOST_EXPECT(hosttest::lastError(sp).find("host_c.Duo") != std::string::npos, label + " diagnostic names the type");
        HOST_EXPECT(loadDependent(sp) == YK_ERR_BAD_MODULE, label + " rejected registration did not take effect");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    {
        YkSpace* sp = loadContracts(bm, aot);
        YkHostTypeSpec good = duoSpec(fields, false);
        HOST_EXPECT(yk_space_bind_type(sp, &good) == YK_OK, label + " matching registration after load");
        YkHostFieldSpec badFields[2];
        YkHostTypeSpec bad = duoSpec(badFields, true);
        HOST_EXPECT(yk_space_bind_type(sp, &bad) == YK_ERR_BAD_MODULE, label + " mismatched re-registration rejected");
        HOST_EXPECT(loadDependent(sp) == YK_OK, label + " previous registration retained");
        HOST_EXPECT(hosttest::callInt(sp, "host_d", "viaHost") == 12, label + " retained layout used by native call");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

struct CppDuo {
    int32_t x;
    int32_t y;
};

// S02：C++20 层对同一次登记给出与 C11 相同的结果，动态类型映射只随成功登记更新
void runPostLoadBindingCpp(const hosttest::BuiltModule& bm, bool aot) {
    std::string label = std::string("S02 C++ ") + (aot ? "aot" : "vm");
    {
        YkSpace* sp = loadContracts(bm, aot);
        auto bad = yk::structure<CppDuo>("host_c.Duo").field("x", &CppDuo::y).field("y", &CppDuo::x);
        HOST_EXPECT(bad.bind_to(sp) == YK_ERR_BAD_MODULE, label + " swapped members rejected after load");
        int32_t r = -1;
        YkStatus st = yk::SpaceRef(sp).try_call<int32_t>("host_c", "sum", &r, CppDuo{1, 2});
        HOST_EXPECT(st != YK_OK && r == -1, label + " rejected binding left no C++ type mapping");
        auto good = yk::structure<CppDuo>("host_c.Duo").field("x", &CppDuo::x).field("y", &CppDuo::y);
        HOST_EXPECT(good.bind_to(sp) == YK_OK, label + " correct members accepted");
        st = yk::SpaceRef(sp).try_call<int32_t>("host_c", "sum", &r, CppDuo{1, 2});
        HOST_EXPECT(st == YK_OK && r == 12, label + " typed call through accepted mapping");
        HOST_EXPECT(bad.bind_to(sp) == YK_ERR_BAD_MODULE, label + " swapped re-registration rejected");
        r = -1;
        st = yk::SpaceRef(sp).try_call<int32_t>("host_c", "sum", &r, CppDuo{3, 4});
        HOST_EXPECT(st == YK_OK && r == 34, label + " mapping and layout kept after rejected re-registration");
        HOST_EXPECT(loadDependent(sp) == YK_OK && hosttest::callInt(sp, "host_d", "viaHost") == 12, label + " registry kept previous layout");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

YkClosure* makeClosure(YkSpace* sp, const char* fn, const char* sigText) {
    YkHostFuncSig sig{0u, 0u, nullptr, sigText};
    YkClosure* c = nullptr;
    YkStatus st = yk_space_call(sp, "host_c", fn, &sig, nullptr, &c);
    if (st != YK_OK) {
        std::cerr << "make closure " << fn << " failed: " << hosttest::lastError(sp) << "\n";
    }
    HOST_REQUIRE(st == YK_OK && c != nullptr);
    HOST_REQUIRE(yk_root_add(sp, c) == YK_OK);
    return c;
}

// S03(a)：值类型接收者、字段、嵌套值与可空值类型中的闭包同样核对真实签名
void runValueReceiverClosures(const hosttest::BuiltModule& bm, bool aot) {
    std::string label = std::string("S03a ") + (aot ? "aot" : "vm");
    YkSpace* sp = loadContracts(bm, aot);
    YkClosure* good = makeClosure(sp, "correct", "Fn(Int)->Int");
    YkClosure* fake = makeClosure(sp, "different", "Fn(Float)->Float");
    const char* holder = "host_c.Holder";
    const char* intT = "Int";
    for (bool correct : {true, false}) {
        std::string l = label + (correct ? " genuine" : " disguised");
        YkClosure* c = correct ? good : fake;
        YkStatus want = correct ? YK_OK : YK_ERR_INVALID_ARG;
        YkClosure* out = nullptr;
        const YkHostFuncSig takeSig{0u, 1u, &holder, "Fn(Int)->Int"};
        HOST_EXPECT(yk_space_call(sp, "host_c", "take", &takeSig, &c, &out) == want, l + " ordinary parameter");
        out = nullptr;
        HOST_EXPECT(yk_space_call_method(sp, holder, &c, "get", 0u, nullptr, "Fn(Int)->Int", nullptr, &out) == want && (out == c) == correct, l + " value receiver method");
        out = nullptr;
        HOST_EXPECT(yk_space_get_prop(sp, holder, &c, "cb", "Fn(Int)->Int", &out) == want && (out == c) == correct, l + " value receiver property");
        int32_t arg = 6;
        int32_t applied = -1;
        HOST_EXPECT(yk_space_call_method(sp, holder, &c, "apply", 1u, &intT, "Int", &arg, &applied) == want && (applied == 7) == correct, l + " value receiver with argument");
        struct {
            YkClosure* cb;
            int32_t tag;
        } outer{c, 9};
        const char* outerT = "host_c.Outer";
        const YkHostFuncSig outerSig{0u, 1u, &outerT, "Int"};
        int32_t outerRes = -1;
        HOST_EXPECT(yk_space_call(sp, "host_c", "outerApply", &outerSig, &outer, &outerRes) == want && (outerRes == 10) == correct, l + " nested struct field");
        struct {
            YkClosure* cb;
            uint8_t has;
        } maybe{c, 1u};
        const char* maybeT = "host_c.Holder?";
        const YkHostFuncSig maybeSig{0u, 1u, &maybeT, "Int"};
        int32_t maybeRes = -1;
        HOST_EXPECT(yk_space_call(sp, "host_c", "maybeApply", &maybeSig, &maybe, &maybeRes) == want && (maybeRes == 5) == correct, l + " nullable value struct");
        YkClosure* constructed = nullptr;
        const char* ctorParam = "Fn(Int)->Int";
        HOST_EXPECT(yk_space_construct(sp, holder, 1u, &ctorParam, &c, &constructed) == want, l + " value constructor argument");
    }
    struct {
        YkClosure* cb;
        uint8_t has;
    } none{fake, 0u};
    const char* maybeT = "host_c.Holder?";
    const YkHostFuncSig maybeSig{0u, 1u, &maybeT, "Int"};
    int32_t noneRes = 0;
    HOST_EXPECT(yk_space_call(sp, "host_c", "maybeApply", &maybeSig, &none, &noneRes) == YK_OK && noneRes == -1, label + " absent nullable payload not inspected");
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

void stringOrNull(YkSpace* space, void*, const void* const*, uint32_t, void*, void* ret) {
    YkString* s = yk_string_from_cstr(space, "host");
    std::memcpy(ret, &s, sizeof(s));
}

// S03(b)：Fn()->String? 是返回可空的函数类型，(Fn()->Int)? 才是可空函数
void runNullableReturnSignatures(const hosttest::BuiltModule& bm, bool aot) {
    std::string label = std::string("S03b ") + (aot ? "aot" : "vm");
    YkSpace* sp = loadContracts(bm, aot);
    HOST_EXPECT(hosttest::callInt(sp, "host_c", "control") == 1, label + " script-side control");
    YkClosure* nullMaker = makeClosure(sp, "make", "Fn()->String?");
    YkClosure* textMaker = makeClosure(sp, "makeText", "Fn()->String?");
    const char* fnT = "Fn()->String?";
    const YkHostFuncSig recvSig{0u, 1u, &fnT, "Int"};
    int32_t r = -1;
    HOST_EXPECT(yk_space_call(sp, "host_c", "receive", &recvSig, &nullMaker, &r) == YK_OK && r == 1, label + " host passes Fn()->String? back");
    r = -1;
    HOST_EXPECT(yk_space_call(sp, "host_c", "receive", &recvSig, &textMaker, &r) == YK_OK && r == 0, label + " non-null result");
    YkString* s = reinterpret_cast<YkString*>(&r);
    HOST_EXPECT(yk_closure_call(sp, nullMaker, &recvSig, nullptr, &s) == YK_ERR_INVALID_ARG, label + " closure call with wrong arity rejected");
    const YkHostFuncSig callSig{0u, 0u, nullptr, "String?"};
    s = reinterpret_cast<YkString*>(&r);
    HOST_EXPECT(yk_closure_call(sp, nullMaker, &callSig, nullptr, &s) == YK_OK && s == nullptr, label + " closure call returning String?");
    YkClosure* host = nullptr;
    HOST_REQUIRE(yk_closure_from_host(sp, &callSig, stringOrNull, nullptr, nullptr, 0u, nullptr, &host) == YK_OK);
    HOST_REQUIRE(yk_root_add(sp, host) == YK_OK);
    r = -1;
    HOST_EXPECT(yk_space_call(sp, "host_c", "receive", &recvSig, &host, &r) == YK_OK && r == 0, label + " host closure Fn()->String?");
    const char* wrongT = "(Fn()->String)?";
    const YkHostFuncSig wrongSig{0u, 1u, &wrongT, "Int"};
    HOST_EXPECT(yk_space_call(sp, "host_c", "receive", &wrongSig, &nullMaker, &r) != YK_OK, label + " nullable-function spelling does not resolve to receive");

    const char* boolT = "Boolean";
    const YkHostFuncSig mkSig{0u, 1u, &boolT, "(Fn()->Int)?"};
    YkClosure* opt = nullptr;
    uint8_t flag = 1u;
    HOST_EXPECT(yk_space_call(sp, "host_c", "nullableFn", &mkSig, &flag, &opt) == YK_OK && opt != nullptr, label + " nullable function value returned");
    HOST_REQUIRE(opt == nullptr || yk_root_add(sp, opt) == YK_OK);
    const char* optT = "(Fn()->Int)?";
    const YkHostFuncSig useSig{0u, 1u, &optT, "Int"};
    r = 0;
    HOST_EXPECT(yk_space_call(sp, "host_c", "callNullableFn", &useSig, &opt, &r) == YK_OK && r == 3, label + " nullable function passed back");
    YkClosure* none = nullptr;
    HOST_EXPECT(yk_space_call(sp, "host_c", "callNullableFn", &useSig, &none, &r) == YK_OK && r == -1, label + " null nullable function");
    HOST_EXPECT(yk_space_call(sp, "host_c", "callNullableFn", &useSig, &nullMaker, &r) == YK_ERR_INVALID_ARG, label + " different function type in nullable slot rejected");
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

void hostUnitNoop(YkSpace*, void*, const void* const*, uint32_t, void*, void*) {}

// 签名只接受唯一规范形式：InlineArray 长度是最后一个实参，不小于 1 且无前导零
void runCanonicalSignatureForms() {
    std::string label = "S03 canonical InlineArray signature";
    YkSpace* sp = hosttest::newVmSpace();
    for (const char* t : {"InlineArray<Int,0>", "InlineArray<Int,02>", "InlineArray<Int,1,2>", "InlineArray<Int>", "InlineArray<Int,2,>"}) {
        const YkHostFuncSig sig{0u, 1u, &t, "Unit"};
        YkClosure* c = nullptr;
        HOST_EXPECT(yk_closure_from_host(sp, &sig, hostUnitNoop, nullptr, nullptr, 0u, nullptr, &c) == YK_ERR_INVALID_ARG && c == nullptr, label + " rejects " + t);
    }
    for (const char* t : {"InlineArray<Int,2>", "InlineArray<InlineArray<Int,2>,10>", "InlineArray<Int,2>?"}) {
        const YkHostFuncSig sig{0u, 1u, &t, "Unit"};
        YkClosure* c = nullptr;
        HOST_EXPECT(yk_closure_from_host(sp, &sig, hostUnitNoop, nullptr, nullptr, 0u, nullptr, &c) == YK_OK && c != nullptr, label + " accepts " + t);
    }
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

} // namespace

int runBindingContractsTests() {
    int before = hosttest::failures();
    hosttest::BuiltModule bm = hosttest::buildModuleFiles("contract", "host_c", kContractSrc);
    for (bool aot : {false, true}) {
        runPostLoadBindingC11(bm, aot);
        runPostLoadBindingCpp(bm, aot);
        runValueReceiverClosures(bm, aot);
        runNullableReturnSignatures(bm, aot);
    }
    runCanonicalSignatureForms();
    int n = hosttest::failures() - before;
    std::cerr << "[host] S02/S03 contract failures: " << n << "\n";
    return n;
}
