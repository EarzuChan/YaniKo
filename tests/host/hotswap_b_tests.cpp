#include "host_support.hpp"
#include "host_groups.h"

#include "yaniko/dev.h"

#include <cstring>
#include <iostream>
#include <string>
#include <vector>

/*
 * 热替换 B（B8-14 / LANG §10）完整正反判定矩阵：
 * - 合法更新（B2）：函数/方法/兼容闭包改体、不改变捕获的局部变量调整、新增独立类型/函数/非虚方法/顶层变量/单例/@Native val、
 *   修改已有顶层变量初值表达式保留运行态、无关函数修改不动同名同签名碰撞 Lambda 对、新增签名或捕获不同的独立 Lambda
 * - 非法更新（B3）：删除未使用私有函数、成员方法（含 0 存活对象与 GC 后）、未调用闭包、局部函数、局部名义类型、匿名对象、
 *   顶层变量、未初始化单例；改变 val/var；改变见证槽绑定；改变接口集合与槽位顺序；泛型分派拆分（0 存活对象与 GC 后）；
 *   同时验证候选初始化零执行、ykdev 代数不变、直接 VM 与 ykdev 英文原因一致、后续合法编辑可恢复
 * - 匿名声明与捕获（B4）：前置插入同签名同捕获 Lambda、重排碰撞对、删除 Lambda、同类型同大小捕获来源改变、
 *   shadowRank 遮蔽改变、val/varbox 捕获改变、嵌套 Lambda、SAM Lambda 与对象表达式
 * - 分派拆分实例：不同推断字段类型的实例可以共存，负例同时改变重载签名，不能单独验证实例字段契约
 */

namespace {

int32_t g_initHits = 0;

void nativeTickInit(YkSpace*, void*, void* ret) {
    ++g_initHits;
    int32_t v = g_initHits;
    std::memcpy(ret, &v, sizeof(v));
}

void bindTickInit(YkSpace* sp, const char* mod) {
    const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    std::string sym = std::string(mod) + ".tick_init";
    HOST_REQUIRE(yk_space_bind_native(sp, sym.c_str(), nativeTickInit, &sig) == YK_OK);
}

/* 在直接 VM 与 ykdev 两条路径上断言同一不兼容修改被静态拒绝且英文原因一致、候选零初始化、代数不变、后续合法编辑可恢复 */
void expectRejectParity(const std::string& label, const std::string& mod, const std::string& v1, const std::string& badV2, const std::string& recoverV3, const std::string& mustContain, int32_t expectedBefore, int32_t expectedRecovered,
                        bool gcBefore = false, bool bindAddedVal = false) {
    std::string tickDecl = "@Native(\"" + mod + ".tick_init\")\ninternal fun tickInit(): Int\n";
    auto withHeader = [&](const std::string& body) {
        size_t nl = body.find('\n');
        if (body.rfind("namespace ", 0) == 0 && nl != std::string::npos) {
            return body.substr(0, nl + 1) + "\n" + tickDecl + "\n" + body.substr(nl + 1);
        }
        return tickDecl + "\n" + body;
    };
    std::string fullV1 = withHeader(v1);
    std::string badWithInit = withHeader(badV2) + "\ninternal val shouldNeverRun = tickInit()\n";
    std::string recWithInit = withHeader(recoverV3);
    std::string vmReason;
    std::string devReason;

    // 1. 直接 VM 路径
    {
        YkSpace* sp = hosttest::newVmSpace();
        bindTickInit(sp, mod.c_str());
        if (bindAddedVal) {
            int32_t val = 77;
            HOST_REQUIRE(yk_space_provide_val(sp, (mod + ".added_val").c_str(), "Int", &val, sizeof(val)) == YK_OK);
        }
        HOST_REQUIRE(hosttest::loadVm(sp, mod, fullV1) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, mod.c_str(), "probe") == expectedBefore, label + " vm before");
        if (gcBefore) {
            HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
        }
        g_initHits = 0;
        YkStatus st = hosttest::hotReplace(sp, mod, badWithInit);
        vmReason = hosttest::lastError(sp);
        HOST_EXPECT(st == YK_ERR_BAD_MODULE, label + " vm rejected: " + vmReason);
        HOST_EXPECT(g_initHits == 0, label + " vm candidate init never ran");
        HOST_EXPECT(vmReason.find(mustContain) != std::string::npos, label + " vm reason contains '" + mustContain + "': " + vmReason);
        HOST_EXPECT(hosttest::callInt(sp, mod.c_str(), "probe") == expectedBefore, label + " vm old version intact");
        YkStatus rst = hosttest::hotReplace(sp, mod, recWithInit);
        HOST_EXPECT(rst == YK_OK, label + " vm recovery: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, mod.c_str(), "probe") == expectedRecovered, label + " vm recovered value");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }

    // 2. ykdev 会话路径
    {
        YkSpace* sp = hosttest::newVmSpace();
        bindTickInit(sp, mod.c_str());
        if (bindAddedVal) {
            int32_t val = 77;
            HOST_REQUIRE(yk_space_provide_val(sp, (mod + ".added_val").c_str(), "Int", &val, sizeof(val)) == YK_OK);
        }
        YkDevSessionOptions opts{};
        opts.enable_file_watcher = 0;
        YkDevSession* dev = yk_dev_session_create(sp, &opts);
        HOST_REQUIRE(dev != nullptr);
        YkSourceFile sf1{"Main.yk", fullV1.data(), fullV1.size()};
        YkDevModuleSpec spec{};
        spec.module_name = mod.c_str();
        spec.memory_files = &sf1;
        spec.memory_file_count = 1u;
        HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
        HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
        uint64_t g0 = yk_dev_generation(dev);
        HOST_EXPECT(hosttest::callInt(sp, mod.c_str(), "probe") == expectedBefore, label + " dev before");
        if (gcBefore) {
            HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
        }
        g_initHits = 0;
        YkSourceFile sfBad{"Main.yk", badWithInit.data(), badWithInit.size()};
        HOST_REQUIRE(yk_dev_set_module_sources(dev, mod.c_str(), &sfBad, 1u) == YK_OK);
        const YkDevEvent* ev = nullptr;
        YkDevStatus dst = yk_dev_wait_and_poll(dev, 60000u, &ev);
        devReason = (ev != nullptr && ev->message != nullptr) ? std::string(ev->message) : std::string();
        HOST_EXPECT(dst == YK_DEV_STATUS_RESTART_REQUIRED, label + " dev rejected: " + devReason);
        HOST_EXPECT(yk_dev_generation(dev) == g0, label + " dev generation unchanged");
        HOST_EXPECT(g_initHits == 0, label + " dev candidate init never ran");
        HOST_EXPECT(devReason.find(mustContain) != std::string::npos, label + " dev reason contains '" + mustContain + "': " + devReason);
        HOST_EXPECT(hosttest::callInt(sp, mod.c_str(), "probe") == expectedBefore, label + " dev old version intact");

        YkSourceFile sfRec{"Main.yk", recWithInit.data(), recWithInit.size()};
        HOST_REQUIRE(yk_dev_set_module_sources(dev, mod.c_str(), &sfRec, 1u) == YK_OK);
        YkDevStatus rst = yk_dev_wait_and_poll(dev, 60000u, &ev);
        HOST_EXPECT(rst == YK_DEV_STATUS_APPLIED, label + " dev recovery: " + ((ev != nullptr && ev->message != nullptr) ? std::string(ev->message) : std::string()));
        HOST_EXPECT(yk_dev_generation(dev) == g0 + 1u, label + " dev generation incremented");
        HOST_EXPECT(hosttest::callInt(sp, mod.c_str(), "probe") == expectedRecovered, label + " dev recovered value");
        yk_dev_session_destroy(dev);
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }

    // 直接 VM 报错在共享理由外仅多出模块前缀，验证两者核心英文原因严格同源一致
    HOST_EXPECT(!devReason.empty() && vmReason.find(devReason) != std::string::npos, label + " vm/dev reason parity: vm='" + vmReason + "' dev='" + devReason + "'");
}

void runPositiveMatrix() {
    std::string label = "B2 positive matrix";
    const std::string v1 = R"(namespace hsb_pos

internal class Box(internal val v: Int) {
    internal fun value(): Int = v + 1
}

internal fun helper(x: Int): Int = x * 2

internal var state: Int = 10

internal fun makeUnique(): () -> Int {
    val cap = 5
    return { cap + 1 }
}

internal fun makePair(): Int {
    val base = 3
    val f1: () -> Int = { base + 1 }
    val f2: () -> Int = { base + 2 }
    return f1() + f2()
}

internal val held = makeUnique()
internal val box = Box(4)

public fun probe(): Int = helper(box.value()) + held() + state + makePair()
public fun bumpState(delta: Int): Int {
    state = state + delta
    return state
}
)";
    const std::string v2 = R"(namespace hsb_pos

@Native("hsb_pos.extra_seed")
internal val EXTRA_SEED: Int

internal class AddedType(internal val k: Int) {
    internal fun get(): Int = k * 3
}

internal object ExtraObj {
    internal val base: Int = 100
}

internal class Box(internal val v: Int) {
    internal fun value(): Int {
        val unused = 99
        return v + 10 + unused - unused
    }
    internal fun nonVirtualExtra(): Int = v + 7
}

internal fun helper(x: Int): Int = x * 3
internal fun newHelper(x: Int): Int = x + 1

internal var state: Int = 999
internal val addedVal: Int = ExtraObj.base + EXTRA_SEED + AddedType(2).get()

internal fun makeUnique(): () -> Int {
    val cap = 5
    val extraLocal = 123
    val distinctLam: (Int) -> Int = { d: Int -> d + extraLocal }
    if (distinctLam(0) != 123) {
        panic("unexpected")
    }
    return { cap + 20 }
}

internal fun makePair(): Int {
    val base = 3
    val f1: () -> Int = { base + 1 }
    val f2: () -> Int = { base + 2 }
    return f1() + f2()
}

internal val held = makeUnique()
internal val box = Box(4)

public fun probe(): Int = helper(box.value()) + held() + state + makePair() + newHelper(0) + box.nonVirtualExtra()
public fun bumpState(delta: Int): Int {
    state = state + delta
    return state
}
public fun readAdded(): Int = addedVal
)";

    // 同时验证直接 VM 与 ykdev
    auto runOne = [&](bool viaDev) {
        YkSpace* sp = hosttest::newVmSpace();
        int32_t seed = 7;
        HOST_REQUIRE(yk_space_provide_val(sp, "hsb_pos.extra_seed", "Int", &seed, sizeof(seed)) == YK_OK);
        YkDevSession* dev = nullptr;
        if (viaDev) {
            YkDevSessionOptions opts{};
            opts.enable_file_watcher = 0;
            dev = yk_dev_session_create(sp, &opts);
            HOST_REQUIRE(dev != nullptr);
            YkSourceFile sf{"Main.yk", v1.data(), v1.size()};
            YkDevModuleSpec spec{};
            spec.module_name = "hsb_pos";
            spec.memory_files = &sf;
            spec.memory_file_count = 1u;
            HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
            HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
        } else {
            HOST_REQUIRE(hosttest::loadVm(sp, "hsb_pos", v1) == YK_OK);
        }

        // 修改运行态 state: 10 -> 42
        const char* intT = "Int";
        const YkHostFuncSig bumpSig{0u, 1u, &intT, "Int"};
        int32_t d = 32;
        int32_t s = 0;
        HOST_REQUIRE(yk_space_call(sp, "hsb_pos", "bumpState", &bumpSig, &d, &s) == YK_OK);
        HOST_EXPECT(s == 42, label + " state bumped");
        // v1: helper(4+1)=10, held()=6, state=42, makePair()=(4+5)=9 => 67
        HOST_EXPECT(hosttest::callInt(sp, "hsb_pos", "probe") == 67, label + " v1 probe");

        if (viaDev) {
            YkSourceFile sf2{"Main.yk", v2.data(), v2.size()};
            HOST_REQUIRE(yk_dev_set_module_sources(dev, "hsb_pos", &sf2, 1u) == YK_OK);
            const YkDevEvent* ev = nullptr;
            YkDevStatus dst = yk_dev_wait_and_poll(dev, 60000u, &ev);
            HOST_EXPECT(dst == YK_DEV_STATUS_APPLIED, label + " dev apply: " + ((ev != nullptr && ev->message != nullptr) ? std::string(ev->message) : std::string()));
            HOST_EXPECT(yk_dev_generation(dev) == 2u, label + " dev gen 2");
        } else {
            YkStatus st = hosttest::hotReplace(sp, "hsb_pos", v2);
            HOST_EXPECT(st == YK_OK, label + " vm apply: " + hosttest::lastError(sp));
        }

        // v2: helper(4+10)=42, held()=25, state=42(保留!), makePair()=9, newHelper(0)=1, nonVirtualExtra()=11 => 130
        HOST_EXPECT(hosttest::callInt(sp, "hsb_pos", "probe") == 130, label + (viaDev ? " dev" : " vm") + " v2 probe keeps state and enters new bodies");
        HOST_EXPECT(hosttest::callInt(sp, "hsb_pos", "readAdded") == 113, label + (viaDev ? " dev" : " vm") + " added singleton/native/type initialized");
        if (dev != nullptr) {
            yk_dev_session_destroy(dev);
        }
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    };
    runOne(false);
    runOne(true);
}

void runNegativeMatrix() {
    // 1. 删除未使用私有函数
    expectRejectParity("B3 delete private fn", "hsb_df", "namespace hsb_df\nprivate fun dead(): Int = 7\npublic fun probe(): Int = 1\n", "namespace hsb_df\npublic fun probe(): Int = 1\n",
                       "namespace hsb_df\nprivate fun dead(): Int = 8\npublic fun probe(): Int = 2\n", "function", 1, 2);

    // 2. 删除成员方法（0 存活对象且 GC 后）
    expectRejectParity("B3 delete member no live obj", "hsb_dm", "namespace hsb_dm\ninternal class Item(internal val v: Int) { internal fun m(): Int = v }\npublic fun probe(): Int = 1\n",
                       "namespace hsb_dm\ninternal class Item(internal val v: Int)\npublic fun probe(): Int = 1\n",
                       "namespace hsb_dm\ninternal class Item(internal val v: Int) { internal fun m(): Int = v + 1 }\npublic fun probe(): Int = 2\n", "function", 1, 2, true);

    // 3. 删除未调用闭包 / Lambda
    expectRejectParity("B3 delete unused lambda", "hsb_dl", "namespace hsb_dl\ninternal fun unused(): Int { val f: () -> Int = { 5 }; return f() }\npublic fun probe(): Int = 1\n",
                       "namespace hsb_dl\ninternal fun unused(): Int = 5\npublic fun probe(): Int = 1\n", "namespace hsb_dl\ninternal fun unused(): Int { val f: () -> Int = { 6 }; return f() }\npublic fun probe(): Int = 2\n",
                       "cannot match or deleted anonymous lambda", 1, 2, true);

    // 4. 删除局部函数
    expectRejectParity("B3 delete local fn", "hsb_dlf", "namespace hsb_dlf\npublic fun probe(): Int { fun loc(): Int = 3; return loc() }\n", "namespace hsb_dlf\npublic fun probe(): Int = 3\n",
                       "namespace hsb_dlf\npublic fun probe(): Int { fun loc(): Int = 4; return loc() }\n", "cannot match or deleted local function", 3, 4);

    // 5. 删除局部名义类型
    expectRejectParity("B3 delete local nominal", "hsb_dlt", "namespace hsb_dlt\npublic fun probe(): Int { class Loc(internal val v: Int); return Loc(3).v }\n", "namespace hsb_dlt\npublic fun probe(): Int = 3\n",
                       "namespace hsb_dlt\npublic fun probe(): Int { class Loc(internal val v: Int); return Loc(4).v }\n", "type", 3, 4);

    // 6. 删除匿名对象表达式
    expectRejectParity("B3 delete anon object", "hsb_dao", "namespace hsb_dao\ninternal interface G { internal fun v(): Int }\npublic fun probe(): Int { val o = object : G { internal override fun v(): Int = 3 }; return o.v() }\n",
                       "namespace hsb_dao\ninternal interface G { internal fun v(): Int }\npublic fun probe(): Int = 3\n",
                       "namespace hsb_dao\ninternal interface G { internal fun v(): Int }\npublic fun probe(): Int { val o = object : G { internal override fun v(): Int = 4 }; return o.v() }\n", "anonymous object expression", 3, 4);

    // 7. 删除顶层变量
    expectRejectParity("B3 delete global", "hsb_dg", "namespace hsb_dg\ninternal var dead: Int = 9\npublic fun probe(): Int = 1\n", "namespace hsb_dg\npublic fun probe(): Int = 1\n",
                       "namespace hsb_dg\ninternal var dead: Int = 9\npublic fun probe(): Int = 2\n", "cannot delete existing top-level variable", 1, 2);

    // 8. 删除未初始化单例
    expectRejectParity("B3 delete uninit singleton", "hsb_ds", "namespace hsb_ds\ninternal object NeverUsed { internal val v: Int = 5 }\npublic fun probe(): Int = 1\n", "namespace hsb_ds\npublic fun probe(): Int = 1\n",
                       "namespace hsb_ds\ninternal object NeverUsed { internal val v: Int = 6 }\npublic fun probe(): Int = 2\n", "cannot delete existing type", 1, 2, true);

    // 9. 改变顶层变量 val <-> var
    expectRejectParity("B3 global val to var", "hsb_gv", "namespace hsb_gv\ninternal val g: Int = 5\npublic fun probe(): Int = g\n", "namespace hsb_gv\ninternal var g: Int = 5\npublic fun probe(): Int = g\n",
                       "namespace hsb_gv\ninternal val g: Int = 5\npublic fun probe(): Int = g + 1\n", "incompatible type or kind change", 5, 6);

    // 10. 改变见证槽绑定（x is A -> x is B）
    expectRejectParity("B3 witness slot change", "hsb_ws",
                       "namespace hsb_ws\ninternal class Tag(internal val n: Int)\ninternal fun <A : AnyRef, B : AnyRef> check(x: AnyRef): Boolean = x is A\npublic fun probe(): Int = if (check<String, Tag>(\"a\")) 1 else 0\n",
                       "namespace hsb_ws\ninternal class Tag(internal val n: Int)\ninternal fun <A : AnyRef, B : AnyRef> check(x: AnyRef): Boolean = x is B\npublic fun probe(): Int = if (check<String, Tag>(\"a\")) 1 else 0\n",
                       "namespace hsb_ws\ninternal class Tag(internal val n: Int)\ninternal fun <A : AnyRef, B : AnyRef> check(x: AnyRef): Boolean = x is A\npublic fun probe(): Int = if (check<String, Tag>(\"a\")) 2 else 0\n", "signature",
                       1, 2);

    // 11. 改变接口集合
    expectRejectParity("B3 interface set change", "hsb_is", "namespace hsb_is\ninternal interface Ia { internal fun a(): Int }\ninternal class Impl : Ia { internal override fun a(): Int = 1 }\npublic fun probe(): Int = Impl().a()\n",
                       "namespace hsb_is\ninternal interface Ia { internal fun a(): Int }\ninternal interface Ib { internal fun b(): Int }\ninternal class Impl : Ia, Ib { internal override fun a(): Int = 1; internal override fun b(): Int "
                       "= 2 }\npublic fun probe(): Int = Impl().a()\n",
                       "namespace hsb_is\ninternal interface Ia { internal fun a(): Int }\ninternal class Impl : Ia { internal override fun a(): Int = 2 }\npublic fun probe(): Int = Impl().a()\n", "layout", 1, 2);

    // 新增未特化的实现也会破坏已编译的穷尽性证明，新增独立类型仍可接受
    const std::string sealed = "namespace hsb_sealed\nsealed interface Event\nclass Known : Event\n";
    expectRejectParity("sealed hierarchy", "hsb_sealed", sealed + "fun probe(): Int = 1\n", sealed + "class More<T> : Event\nfun probe(): Int = 1\n", sealed + "class Independent\nfun probe(): Int = 2\n", "interface contract", 1, 2);

    const std::string generic = "namespace hsb_template\nsealed interface Event<T>\nclass Known<T> : Event<T>\n";
    expectRejectParity("sealed template", "hsb_template", generic + "fun probe(): Int = 1\n", generic + "class More<T> : Event<T>\nfun probe(): Int = 1\n", generic + "fun probe(): Int = 2\n", "interface contract", 1, 2);
    const std::string read = "namespace hsb_public\nfun probe(): Int = 1\n";
    expectRejectParity("public by default", "hsb_public", read + "fun other(): Int = 1\n", read + "internal fun other(): Int = 1\n", "namespace hsb_public\npublic fun probe(): Int = 2\npublic fun other(): Int = 1\n", "visibility", 1, 2);

    expectRejectParity("published internal", "hsb_public", read + "fun other(): Int = 1\n", read + "@PublishedApi internal fun other(): Int = 1\n", "namespace hsb_public\nfun probe(): Int = 2\nfun other(): Int = 1\n", "visibility", 1, 2);

    const std::string property = "namespace hsb_prop\ninterface View { var n: Int\n";
    expectRejectParity("interface setter", "hsb_prop", property + "}\nfun probe(): Int = 1\n", property + "internal set }\nfun probe(): Int = 1\n", property + "public set }\nfun probe(): Int = 2\n", "interface contract", 1, 2);

    const std::string getter = "namespace hsb_get\ninterface View { ";
    expectRejectParity("interface getter", "hsb_get", getter + "val n: Int }\nfun probe(): Int = 1\n", getter + "internal val n: Int }\nfun probe(): Int = 1\n", getter + "public val n: Int }\nfun probe(): Int = 2\n", "interface contract",
                       1, 2);

    const std::string method = "namespace hsb_iface_method\ninterface Api { ";
    expectRejectParity("interface method", "hsb_iface_method", method + "fun f(): Int }\nfun probe(): Int = 1\n", method + "internal fun f(): Int }\nfun probe(): Int = 1\n", method + "public fun f(): Int }\nfun probe(): Int = 2\n",
                       "interface contract", 1, 2);
    expectRejectParity("interface method published", "hsb_iface_method_pub", "namespace hsb_iface_method_pub\ninterface Api { @PublishedApi internal fun f(): Int }\nfun probe(): Int = 1\n",
                       "namespace hsb_iface_method_pub\ninterface Api { internal fun f(): Int }\nfun probe(): Int = 1\n", "namespace hsb_iface_method_pub\ninterface Api { @PublishedApi internal fun f(): Int }\nfun probe(): Int = 2\n",
                       "interface contract", 1, 2);
    expectRejectParity("interface method private", "hsb_iface_method_priv", "namespace hsb_iface_method_priv\ninterface Api { internal fun f(): Int = 1 }\nfun probe(): Int = 1\n",
                       "namespace hsb_iface_method_priv\ninterface Api { private fun f(): Int = 1 }\nfun probe(): Int = 1\n", "namespace hsb_iface_method_priv\ninterface Api { internal fun f(): Int = 2 }\nfun probe(): Int = 2\n",
                       "interface contract", 1, 2);

    // 12. 改变接口槽位顺序
    expectRejectParity(
        "B3 interface slot order", "hsb_io",
        "namespace hsb_io\ninternal interface Ia { internal fun a(): Int; internal fun b(): Int }\ninternal class Impl : Ia { internal override fun a(): Int = 1; internal override fun b(): Int = 2 }\npublic fun probe(): Int = Impl().a()\n",
        "namespace hsb_io\ninternal interface Ia { internal fun b(): Int; internal fun a(): Int }\ninternal class Impl : Ia { internal override fun b(): Int = 2; internal override fun a(): Int = 1 }\npublic fun probe(): Int = Impl().a()\n",
        "namespace hsb_io\ninternal interface Ia { internal fun a(): Int; internal fun b(): Int }\ninternal class Impl : Ia { internal override fun a(): Int = 3; internal override fun b(): Int = 2 }\npublic fun probe(): Int = Impl().a()\n",
        "incompatible interface contract change", 1, 3);

    // 13. 泛型分派拆分改变（0 存活对象且 GC 后）
    expectRejectParity("B3 generic split change", "hsb_gs",
                       "namespace hsb_gs\ninternal fun tag(x: AnyRef): Int = 2\ninternal class Split<T : AnyRef>(internal val v: T) { internal fun run(): Int = tag(v) }\npublic fun probe(): Int = Split<String>(\"a\").run()\n",
                       "namespace hsb_gs\ninternal fun tag(x: AnyRef): Int = 2\ninternal fun tag(x: String): Int = 1\ninternal class Split<T : AnyRef>(internal val v: T) { internal fun run(): Int = tag(v) }\npublic fun probe(): Int = "
                       "Split<String>(\"a\").run()\n",
                       "namespace hsb_gs\ninternal fun tag(x: AnyRef): Int = 2\ninternal class Split<T : AnyRef>(internal val v: T) { internal fun run(): Int = tag(v) }\npublic fun probe(): Int = Split<String>(\"a\").run() + 1\n",
                       "cannot delete existing type 'Split<*>'", 2, 3, true);
}

void runAnonymousAndCaptureMatrix() {
    // 枚举变体和具体类型见证都参与判定，即使两个闭包的值类型与调用目标相同
    auto checkSwap = [](const std::string& label, const std::string& declarations, const std::string& a, const std::string& b) {
        auto source = [&](const std::string& first, const std::string& second) {
            return "namespace hsb_test\n" + declarations + "\ninternal fun mk(): () -> Int {\n    val f: () -> Int = { " + first + " }\n    val g: () -> Int = { " + second +
                   " }\n    return f\n}\ninternal val held = mk()\npublic fun probe(): Int = held()";
        };
        expectRejectParity(label, "hsb_test", source(a, b) + "\n", source(b, a) + "\n", source(a, b) + " + 10\n", "ambiguous", 1, 11);
    };
    const std::string colors = "internal enum Color { Red, Green }\ninternal val c = Color.Red";
    checkSwap("B4 enum test", colors, "if (c is Red) 1 else 2", "if (c is Green) 1 else 2");
    checkSwap("B4 enum when", colors, "when (c) { is Red -> 1; else -> 2 }", "when (c) { is Green -> 1; else -> 2 }");
    checkSwap("B4 witness", "internal class Item(internal val id: Int)\ninternal fun <T: AnyRef> check(o: AnyRef): Int = if (o is T) 1 else 2", "check<String>(\"x\")", "check<Item>(\"x\")");

    // 同签名同捕获的闭包只在写操作上不同，互换后不能让旧回调执行相反操作
    for (bool incDec : {false, true}) {
        auto source = [incDec](bool swapped) {
            std::string plus = incDec ? "n++" : "n += 1";
            std::string minus = incDec ? "n--" : "n -= 1";
            std::string src = "namespace hsb_op\ninternal fun mk(): () -> Int {\n";
            src += "    val f: () -> Int = { var n = 4; " + (swapped ? minus : plus) + "; n }\n";
            src += "    val g: () -> Int = { var n = 4; " + (swapped ? plus : minus) + "; n }\n";
            return src + "    return f\n}\ninternal val held = mk()\npublic fun probe(): Int = held()";
        };
        expectRejectParity(incDec ? "B4 reorder inc/dec" : "B4 reorder compound assignments", "hsb_op", source(false) + "\n", source(true) + "\n", source(false) + " + 10\n", "ambiguous", 5, 15);
    }

    // 初始化器创建闭包时只引用后声明的顶层变量，实际读取发生在模块就绪之后
    {
        const std::string head = "namespace hsb_forward\ninternal fun take(f: () -> Int, g: () -> Int): () -> Int = f\n";
        const std::string tail = "internal val x: Int = 1\ninternal val y: Int = 2\npublic fun probe(): Int = held()";
        const std::string original = head + "internal val held = take({ x }, { y })\n" + tail;
        const std::string swapped = head + "internal val held = take({ y }, { x })\n" + tail;
        expectRejectParity("B4 reorder forward global reads", "hsb_forward", original + "\n", swapped + "\n", original + " + 10\n", "ambiguous", 1, 11, true);
    }

    // 1. 同签名同捕获 Lambda 前置插入新 Lambda -> 歧义拒绝
    expectRejectParity("B4 insert before same-sig lambda", "hsb_li", "namespace hsb_li\ninternal fun mk(): Int { val c = 1; val f: () -> Int = { c + 1 }; return f() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_li\ninternal fun mk(): Int { val c = 1; val g: () -> Int = { c + 99 }; val f: () -> Int = { c + 1 }; return g() + f() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_li\ninternal fun mk(): Int { val c = 1; val f: () -> Int = { c + 2 }; return f() }\npublic fun probe(): Int = mk()\n", "ambiguous", 2, 3);

    // 2. 两个同签名同捕获 Lambda 重排 -> 歧义拒绝
    expectRejectParity("B4 reorder same-sig lambdas", "hsb_lr",
                       "namespace hsb_lr\ninternal fun mk(): Int { val c = 1; val f1: () -> Int = { c + 1 }; val f2: () -> Int = { c + 2 }; return f1() * 10 + f2() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_lr\ninternal fun mk(): Int { val c = 1; val f1: () -> Int = { c + 2 }; val f2: () -> Int = { c + 1 }; return f1() * 10 + f2() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_lr\ninternal fun mk(): Int { val c = 1; val f1: () -> Int = { c + 1 }; val f2: () -> Int = { c + 2 }; return f1() * 10 + f2() }\npublic fun probe(): Int = mk() + 1\n", "ambiguous", 23, 24);

    // 3. 删除一对中的一个 Lambda -> 拒绝
    expectRejectParity("B4 delete one lambda", "hsb_ld", "namespace hsb_ld\ninternal fun mk(): Int { val c = 1; val f1: () -> Int = { c + 1 }; val f2: () -> Int = { c + 2 }; return f1() + f2() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_ld\ninternal fun mk(): Int { val c = 1; val f1: () -> Int = { c + 1 }; return f1() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_ld\ninternal fun mk(): Int { val c = 1; val f1: () -> Int = { c + 1 }; val f2: () -> Int = { c + 2 }; return f1() + f2() }\npublic fun probe(): Int = mk() + 1\n", "ambiguous", 5, 6);

    // 4. 捕获来源改变但类型和大小相同（a: Int -> b: Int）
    expectRejectParity("B4 capture source change", "hsb_cs", "namespace hsb_cs\ninternal fun mk(): Int { val a = 1; val b = 2; val f: () -> Int = { a }; return f() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_cs\ninternal fun mk(): Int { val a = 1; val b = 2; val f: () -> Int = { b }; return f() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_cs\ninternal fun mk(): Int { val a = 1; val b = 2; val f: () -> Int = { a + 10 }; return f() }\npublic fun probe(): Int = mk()\n", "cannot match or deleted anonymous lambda", 1, 11);

    // 5. 同名变量遮蔽改变（shadowRank 0 -> 1）
    expectRejectParity("B4 shadowRank change", "hsb_sr", "namespace hsb_sr\ninternal fun mk(): Int { val x = 1; val f: () -> Int = { x }; return f() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_sr\ninternal fun mk(): Int { val x = 1; val r = { val x = 2; val f: () -> Int = { x }; f() }(); return r + x }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_sr\ninternal fun mk(): Int { val x = 1; val f: () -> Int = { x + 5 }; return f() }\npublic fun probe(): Int = mk()\n", "cannot match or deleted anonymous lambda", 1, 6);

    // 6. val 捕获与 varbox (var) 捕获改变
    expectRejectParity("B4 val to varbox capture", "hsb_vb", "namespace hsb_vb\ninternal fun mk(): Int { val x = 1; val f: () -> Int = { x }; return f() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_vb\ninternal fun mk(): Int { var x = 1; x = 2; val f: () -> Int = { x }; return f() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_vb\ninternal fun mk(): Int { val x = 1; val f: () -> Int = { x + 4 }; return f() }\npublic fun probe(): Int = mk()\n", "cannot match or deleted anonymous lambda", 1, 5);

    // 7. 嵌套 Lambda（外层改体允许；内层捕获改变拒绝）
    {
        std::string label = "B4 nested lambda";
        const std::string v1 = "namespace hsb_nl\ninternal fun mk(): () -> Int { val a = 2; val b = 3; return { val g: () -> Int = { a + 1 }; g() + 10 } }\ninternal val h = mk()\npublic fun probe(): Int = h()\n";
        const std::string v2Ok = "namespace hsb_nl\ninternal fun mk(): () -> Int { val a = 2; val b = 3; return { val g: () -> Int = { a + 5 }; g() + 20 } }\ninternal val h = mk()\npublic fun probe(): Int = h()\n";
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "hsb_nl", v1) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "hsb_nl", "probe") == 13, label + " before");
        HOST_EXPECT(hosttest::hotReplace(sp, "hsb_nl", v2Ok) == YK_OK, label + " unique body edit ok: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "hsb_nl", "probe") == 27, label + " after");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);

        expectRejectParity(
            "B4 nested capture change", "hsb_nc", "namespace hsb_nc\ninternal fun mk(): () -> Int { val a = 2; val b = 3; return { val g: () -> Int = { a + 1 }; g() } }\ninternal val h = mk()\npublic fun probe(): Int = h()\n",
            "namespace hsb_nc\ninternal fun mk(): () -> Int { val a = 2; val b = 3; return { val g: () -> Int = { b + 1 }; g() } }\ninternal val h = mk()\npublic fun probe(): Int = h()\n",
            "namespace hsb_nc\ninternal fun mk(): () -> Int { val a = 2; val b = 3; return { val g: () -> Int = { a + 8 }; g() } }\ninternal val h = mk()\npublic fun probe(): Int = h()\n", "cannot match or deleted anonymous lambda", 3, 10);
    }

    // 8. SAM Lambda（唯一改体允许；前置插入同签名 SAM 拒绝）
    {
        std::string label = "B4 sam lambda";
        const std::string v1 = "namespace hsb_sam\ninternal fun interface Adder { internal fun add(x: Int): Int }\ninternal fun use(a: Adder, v: Int): Int = a.add(v)\ninternal fun mk(): Int { val c = 5; return use({ x: Int -> x + c }, 2) "
                               "}\npublic fun probe(): Int = mk()\n";
        const std::string v2Ok = "namespace hsb_sam\ninternal fun interface Adder { internal fun add(x: Int): Int }\ninternal fun use(a: Adder, v: Int): Int = a.add(v)\ninternal fun mk(): Int { val c = 5; return use({ x: Int -> x * 2 + c "
                                 "}, 2) }\npublic fun probe(): Int = mk()\n";
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "hsb_sam", v1) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "hsb_sam", "probe") == 7, label + " before");
        HOST_EXPECT(hosttest::hotReplace(sp, "hsb_sam", v2Ok) == YK_OK, label + " unique edit ok: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "hsb_sam", "probe") == 9, label + " after");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);

        expectRejectParity("B4 sam insert before", "hsb_si",
                           "namespace hsb_si\ninternal fun interface Adder { internal fun add(x: Int): Int }\ninternal fun use(a: Adder, v: Int): Int = a.add(v)\ninternal fun mk(): Int { val c = 5; return use({ x: Int -> x + c }, 2) "
                           "}\npublic fun probe(): Int = mk()\n",
                           "namespace hsb_si\ninternal fun interface Adder { internal fun add(x: Int): Int }\ninternal fun use(a: Adder, v: Int): Int = a.add(v)\ninternal fun mk(): Int { val c = 5; return use({ x: Int -> x + c + 1 }, 1) + "
                           "use({ x: Int -> x + c }, 2) "
                           "}\npublic fun probe(): Int = mk()\n",
                           "namespace hsb_si\ninternal fun interface Adder { internal fun add(x: Int): Int }\ninternal fun use(a: Adder, v: Int): Int = a.add(v)\ninternal fun mk(): Int { val c = 5; return use({ x: Int -> x + c + 3 }, 2) "
                           "}\npublic fun probe(): Int = mk()\n",
                           "ambiguous", 7, 10);
    }

    // 9. 对象表达式（唯一改体允许；重排同签名同捕获对象表达式拒绝）
    {
        std::string label = "B4 object expression";
        const std::string v1 =
            "namespace hsb_obj\ninternal interface G { internal fun v(): Int }\ninternal fun mk(): G { val c = 3; return object : G { internal override fun v(): Int = c + 1 } }\ninternal val h = mk()\npublic fun probe(): Int = h.v()\n";
        const std::string v2Ok =
            "namespace hsb_obj\ninternal interface G { internal fun v(): Int }\ninternal fun mk(): G { val c = 3; return object : G { internal override fun v(): Int = c + 10 } }\ninternal val h = mk()\npublic fun probe(): Int = h.v()\n";
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "hsb_obj", v1) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "hsb_obj", "probe") == 4, label + " before");
        HOST_EXPECT(hosttest::hotReplace(sp, "hsb_obj", v2Ok) == YK_OK, label + " unique edit ok: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "hsb_obj", "probe") == 13, label + " after");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);

        expectRejectParity("B4 reorder object exprs", "hsb_or",
                           "namespace hsb_or\ninternal interface G { internal fun v(): Int }\ninternal fun mk(): Int { val c = 1; val a = object : G { internal override fun v(): Int = c + 1 }; val b = object : G { internal override fun "
                           "v(): Int = c + 2 }; return a.v() * 10 + b.v() "
                           "}\npublic fun probe(): Int = mk()\n",
                           "namespace hsb_or\ninternal interface G { internal fun v(): Int }\ninternal fun mk(): Int { val c = 1; val a = object : G { internal override fun v(): Int = c + 2 }; val b = object : G { internal override fun "
                           "v(): Int = c + 1 }; return a.v() * 10 + b.v() "
                           "}\npublic fun probe(): Int = mk()\n",
                           "namespace hsb_or\ninternal interface G { internal fun v(): Int }\ninternal fun mk(): Int { val c = 1; val a = object : G { internal override fun v(): Int = c + 1 }; val b = object : G { internal override fun "
                           "v(): Int = c + 2 }; return a.v() * 10 + b.v() "
                           "}\npublic fun probe(): Int = mk() + 1\n",
                           "ambiguous", 23, 24);
    }
}

/* W02：共享泛型函数、泛型类方法及闭包捕获保留逻辑类型参数来源（<A, B> 区分，覆盖推断/显式/varbox/嵌套/返回类型/同实参实例化） */
void runSharedGenericParamOriginMatrix() {
    auto expectRejectWithFresh = [](const std::string& label, const std::string& mod, const std::string& v1, const std::string& badV2, const std::string& recV3, int32_t expectedFresh, int32_t expectedBefore, int32_t expectedRec,
                                    const std::string& mustContain) {
        // 先验证新空间直接装载 v2 的真实观察值（排除编译错误或无关检查导致拒绝）
        {
            YkSpace* sp = hosttest::newVmSpace();
            HOST_EXPECT(hosttest::loadVm(sp, mod, badV2) == YK_OK, label + " fresh v2 loads: " + hosttest::lastError(sp));
            HOST_EXPECT(hosttest::callInt(sp, mod.c_str(), "probe") == expectedFresh, label + " fresh v2 value");
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        expectRejectParity(label, mod, v1, badV2, recV3, mustContain, expectedBefore, expectedRec);
    };

    // 1. 六审原反例 write：泛型函数推断局部 x = a -> x = b 并写入 Cell<B>
    {
        const std::string head = "namespace hsb_w2w\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n";
        const std::string tail = "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(\"x\", Item(1), cell)\ninternal fun read(): Item = cell.v\npublic fun probe(): Int { held(); val o: AnyRef = read(); return "
                                 "if (o is String) 99 else if "
                                 "(o is Item) 2 else 0 }\n";
        const std::string v1 = head + "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int { val x = a; val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = y; 0 } }\n" + tail;
        const std::string v2 = head + "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int { val x = b; val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = x; 0 } }\n" + tail;
        const std::string v3 = head + "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int { val x = a; val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = y; 0 } }\n" +
                               "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(\"x\", Item(1), cell)\ninternal fun read(): Item = cell.v\npublic fun probe(): Int { held(); val o: AnyRef = read(); return if "
                               "(o is Item) 3 else 0 }\n";
        expectRejectWithFresh("W02 write generic func capture", "hsb_w2w", v1, v2, v3, 2, 2, 3, "lambda");
    }

    // 2. 六审原反例 write2：泛型类方法推断局部 x = a -> x = b 并写入 Cell<B>
    {
        const std::string head = "namespace hsb_w2w2\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n";
        const std::string tail = "internal val cell = Cell<Item>(Item(1))\ninternal val held = T<String, Item>(\"x\", Item(1), cell).make()\ninternal fun read(): Item = cell.v\npublic fun probe(): Int { held(); val o: AnyRef = read(); "
                                 "return if (o is String) 99 "
                                 "else if (o is Item) 2 else 0 }\n";
        const std::string v1 =
            head +
            "internal class T<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B, internal val c: Cell<B>) { internal fun make(): () -> Int { val x = a; val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = y; 0 } } }\n" +
            tail;
        const std::string v2 =
            head +
            "internal class T<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B, internal val c: Cell<B>) { internal fun make(): () -> Int { val x = b; val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = x; 0 } } }\n" +
            tail;
        const std::string v3 =
            head +
            "internal class T<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B, internal val c: Cell<B>) { internal fun make(): () -> Int { val x = a; val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = y; 0 } } }\n" +
            "internal val cell = Cell<Item>(Item(1))\ninternal val held = T<String, Item>(\"x\", Item(1), cell).make()\ninternal fun read(): Item = cell.v\npublic fun probe(): Int { held(); val o: AnyRef = read(); return if (o is Item) 3 "
            "else 0 }\n";
        expectRejectWithFresh("W02 write2 generic method capture", "hsb_w2w2", v1, v2, v3, 2, 2, 3, "lambda");
    }

    // 3. 六审原反例 generic：共享泛型函数返回类型从 A 改为 B
    {
        const std::string head = "namespace hsb_w2g\ninternal class Item(internal val id: Int)\n";
        const std::string v1 = head + "internal fun <A: AnyRef, B: AnyRef> get(a: A, b: B): A = a\npublic fun probe(): Int = if ((get<String, Item>(\"x\", Item(1)) as AnyRef) is Item) 2 else 1\n";
        const std::string v2 = head + "internal fun <A: AnyRef, B: AnyRef> get(a: A, b: B): B = b\npublic fun probe(): Int = if ((get<String, Item>(\"x\", Item(1)) as AnyRef) is Item) 2 else 1\n";
        const std::string v3 = head + "internal fun <A: AnyRef, B: AnyRef> get(a: A, b: B): A = a\npublic fun probe(): Int = if ((get<String, Item>(\"x\", Item(1)) as AnyRef) is Item) 2 else 3\n";
        expectRejectWithFresh("W02 generic return A->B", "hsb_w2g", v1, v2, v3, 2, 1, 3, "signature");
    }

    // 4. 六审原反例 method：泛型类方法返回类型从 A 改为 B
    {
        const std::string head = "namespace hsb_w2m\ninternal class Item(internal val id: Int)\n";
        const std::string v1 =
            head + "internal class T<A, B>(internal val a: A, internal val b: B) { internal fun read(): A = a }\ninternal val t = T<String, Item>(\"x\", Item(1))\npublic fun probe(): Int = if ((t.read() as AnyRef) is Item) 2 else 1\n";
        const std::string v2 =
            head + "internal class T<A, B>(internal val a: A, internal val b: B) { internal fun read(): B = b }\ninternal val t = T<String, Item>(\"x\", Item(1))\npublic fun probe(): Int = if ((t.read() as AnyRef) is Item) 2 else 1\n";
        const std::string v3 =
            head + "internal class T<A, B>(internal val a: A, internal val b: B) { internal fun read(): A = a }\ninternal val t = T<String, Item>(\"x\", Item(1))\npublic fun probe(): Int = if ((t.read() as AnyRef) is Item) 2 else 3\n";
        expectRejectWithFresh("W02 method return A->B", "hsb_w2m", v1, v2, v3, 2, 1, 3, "signature");
    }

    // 5. 同实参 <String, String> 下的逻辑参数位置变化（same）与泛型类拥有泛型方法返回 A->B
    {
        const std::string head = "namespace hsb_w2s\n";
        const std::string v1 =
            head + "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B): () -> AnyRef { val x = a; return { x } }\ninternal val held = make<String, String>(\"x\", \"y\")\npublic fun probe(): Int = if (held() == \"y\") 2 else 1\n";
        const std::string v2 =
            head + "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B): () -> AnyRef { val x = b; return { x } }\ninternal val held = make<String, String>(\"x\", \"y\")\npublic fun probe(): Int = if (held() == \"y\") 2 else 1\n";
        const std::string v3 =
            head + "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B): () -> AnyRef { val x = a; return { x } }\ninternal val held = make<String, String>(\"x\", \"y\")\npublic fun probe(): Int = if (held() == \"x\") 3 else 1\n";
        expectRejectWithFresh("W02 same concrete args A->B", "hsb_w2s", v1, v2, v3, 2, 1, 3, "lambda");
    }
    {
        const std::string head = "namespace hsb_w2om\ninternal class Item(internal val id: Int)\n";
        const std::string v1 =
            head +
            "internal class Outer<A: AnyRef>(internal val a: A) { internal fun <B: AnyRef> pick(b: B): A = a }\ninternal val o = Outer<String>(\"x\")\npublic fun probe(): Int = if ((o.pick<Item>(Item(1)) as AnyRef) is Item) 2 else 1\n";
        const std::string v2 =
            head +
            "internal class Outer<A: AnyRef>(internal val a: A) { internal fun <B: AnyRef> pick(b: B): B = b }\ninternal val o = Outer<String>(\"x\")\npublic fun probe(): Int = if ((o.pick<Item>(Item(1)) as AnyRef) is Item) 2 else 1\n";
        const std::string v3 =
            head +
            "internal class Outer<A: AnyRef>(internal val a: A) { internal fun <B: AnyRef> pick(b: B): A = a }\ninternal val o = Outer<String>(\"x\")\npublic fun probe(): Int = if ((o.pick<Item>(Item(1)) as AnyRef) is Item) 2 else 3\n";
        expectRejectWithFresh("W02 owner/method param A->B", "hsb_w2om", v1, v2, v3, 2, 1, 3, "signature");
    }
    // 6. 正例：共享泛型方法体兼容更新且不改变签名与捕获逻辑类型（含多实例共存）
    {
        const std::string v1 = "namespace hsb_w2ok\ninternal class Item(internal val id: Int)\ninternal class T<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B) { internal fun read(): A = a\n internal fun tag(): Int = 1 }\n"
                               "internal val t1 = T<String, Item>(\"x\", Item(1))\ninternal val t2 = T<Item, String>(Item(2), \"y\")\n"
                               "internal fun <A: AnyRef, B: AnyRef> get(a: A, b: B): A = a\n"
                               "public fun probe(): Int = t1.tag() + t2.tag() + (if ((get<String, Item>(\"s\", Item(3)) as AnyRef) is String) 10 else 0)\n";
        const std::string v2 = "namespace hsb_w2ok\ninternal class Item(internal val id: Int)\ninternal class T<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B) { internal fun read(): A = a\n internal fun tag(): Int = 5 }\n"
                               "internal val t1 = T<String, Item>(\"x\", Item(1))\ninternal val t2 = T<Item, String>(Item(2), \"y\")\n"
                               "internal fun <A: AnyRef, B: AnyRef> get(a: A, b: B): A { val tmp = a; return tmp }\n"
                               "public fun probe(): Int = t1.tag() + t2.tag() + (if ((get<String, Item>(\"s\", Item(3)) as AnyRef) is String) 20 else 0)\n";
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "hsb_w2ok", v1) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "hsb_w2ok", "probe") == 12, "W02 positive before");
        HOST_EXPECT(hosttest::hotReplace(sp, "hsb_w2ok", v2) == YK_OK, "W02 positive body edit allowed: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "hsb_w2ok", "probe") == 30, "W02 positive after");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

/* W03：兄弟作用域同名变量与绑定方法引用接收者来源区分 */
void runCaptureAndBoundRefOriginMatrix() {
    // 1. sibling2：两个 if/else 分支均声明同名 x，交换哪支捕获 x
    {
        const std::string v1 = "namespace hsb_w3s2\ninternal fun mk(p: Boolean): () -> Int { if (p) { val x = 1; return { x } } else { val x = 2; return { 7 } } }\ninternal val held = mk(true)\npublic fun probe(): Int = held()\n";
        const std::string v2 = "namespace hsb_w3s2\ninternal fun mk(p: Boolean): () -> Int { if (p) { val x = 1; return { 7 } } else { val x = 2; return { x + 100 } } }\ninternal val held = mk(true)\npublic fun probe(): Int = held()\n";
        const std::string v3 = "namespace hsb_w3s2\ninternal fun mk(p: Boolean): () -> Int { if (p) { val x = 1; return { x + 10 } } else { val x = 2; return { 7 } } }\ninternal val held = mk(true)\npublic fun probe(): Int = held()\n";
        {
            YkSpace* sp = hosttest::newVmSpace();
            HOST_REQUIRE(hosttest::loadVm(sp, "hsb_w3s2", v2) == YK_OK);
            HOST_EXPECT(hosttest::callInt(sp, "hsb_w3s2", "probe") == 7, "W03 sibling2 fresh v2 value");
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        expectRejectParity("W03 sibling2 if/else same name", "hsb_w3s2", v1, v2, v3, "lambda", 1, 11);
    }

    // 2. sibling：兄弟作用域 Lambda 与函数引用互换
    {
        const std::string v1 = "namespace hsb_w3s1\ninternal fun other(): Int = 7\ninternal fun mk(p: Boolean): () -> Int { if (p) { val x = 1; return { x } } else { val x = 2; return ::other } }\ninternal val held = mk(true)\npublic fun "
                               "probe(): Int = held()\n";
        const std::string v2 = "namespace hsb_w3s1\ninternal fun other(): Int = 7\ninternal fun mk(p: Boolean): () -> Int { if (p) { val x = 1; return ::other } else { val x = 2; return { x + 100 } } }\ninternal val held = "
                               "mk(true)\npublic fun probe(): Int = held()\n";
        const std::string v3 = "namespace hsb_w3s1\ninternal fun other(): Int = 7\ninternal fun mk(p: Boolean): () -> Int { if (p) { val x = 1; return { x + 20 } } else { val x = 2; return ::other } }\ninternal val held = mk(true)\npublic "
                               "fun probe(): Int = held()\n";
        expectRejectParity("W03 sibling lambda vs fref", "hsb_w3s1", v1, v2, v3, "lambda", 1, 21);
    }

    // 3. when 兄弟分支同名变量捕获来源变更
    {
        const std::string v1 = "namespace hsb_w3w\ninternal fun mk(k: Int): () -> Int { return when (k) { 1 -> { val x = 1; { x } }\n else -> { val x = 2; { 7 } } } }\ninternal val held = mk(1)\npublic fun probe(): Int = held()\n";
        const std::string v2 = "namespace hsb_w3w\ninternal fun mk(k: Int): () -> Int { return when (k) { 1 -> { val x = 1; { 7 } }\n else -> { val x = 2; { x + 100 } } } }\ninternal val held = mk(1)\npublic fun probe(): Int = held()\n";
        const std::string v3 = "namespace hsb_w3w\ninternal fun mk(k: Int): () -> Int { return when (k) { 1 -> { val x = 1; { x + 30 } }\n else -> { val x = 2; { 7 } } } }\ninternal val held = mk(1)\npublic fun probe(): Int = held()\n";
        expectRejectParity("W03 when sibling branches", "hsb_w3w", v1, v2, v3, "lambda", 1, 31);
    }

    // 4. bound / boundok：绑定方法引用 a::get -> b::get 拒绝；保持 a::get 仅改 get 方法体允许
    {
        const std::string v1 = "namespace hsb_w3b\ninternal class C(internal val n: Int) { internal fun get(): Int = n }\ninternal fun mk(): () -> Int { val a = C(1); val b = C(2); return a::get }\ninternal val held = mk()\npublic fun "
                               "probe(): Int = held()\n";
        const std::string v2Bad = "namespace hsb_w3b\ninternal class C(internal val n: Int) { internal fun get(): Int = n + 100 }\ninternal fun mk(): () -> Int { val a = C(1); val b = C(2); return b::get }\ninternal val held = "
                                  "mk()\npublic fun probe(): Int = held()\n";
        const std::string v2Ok = "namespace hsb_w3b\ninternal class C(internal val n: Int) { internal fun get(): Int = n + 100 }\ninternal fun mk(): () -> Int { val a = C(1); val b = C(2); return a::get }\ninternal val held = mk()\npublic "
                                 "fun probe(): Int = held()\n";
        {
            YkSpace* sp = hosttest::newVmSpace();
            HOST_REQUIRE(hosttest::loadVm(sp, "hsb_w3b", v2Bad) == YK_OK);
            HOST_EXPECT(hosttest::callInt(sp, "hsb_w3b", "probe") == 102, "W03 bound fresh v2 value");
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        expectRejectParity("W03 bound method ref a->b", "hsb_w3b", v1, v2Bad, v2Ok, "function reference adapter", 1, 101);
    }

    // 5. 嵌套 Lambda 内的绑定方法引用 a::get -> b::get
    {
        const std::string v1 = "namespace hsb_w3bn\ninternal class C(internal val n: Int) { internal fun get(): Int = n }\ninternal fun mk(): () -> Int { val a = C(1); val b = C(2); val f: () -> Int = { val r = a::get; r() }; return f "
                               "}\ninternal val held = mk()\npublic fun probe(): Int = held()\n";
        const std::string v2Bad = "namespace hsb_w3bn\ninternal class C(internal val n: Int) { internal fun get(): Int = n + 100 }\ninternal fun mk(): () -> Int { val a = C(1); val b = C(2); val f: () -> Int = { val r = b::get; r() }; "
                                  "return f }\ninternal val held = mk()\npublic fun "
                                  "probe(): Int = held()\n";
        const std::string v2Ok = "namespace hsb_w3bn\ninternal class C(internal val n: Int) { internal fun get(): Int = n + 100 }\ninternal fun mk(): () -> Int { val a = C(1); val b = C(2); val f: () -> Int = { val r = a::get; r() }; "
                                 "return f }\ninternal val held = mk()\npublic fun "
                                 "probe(): Int = held()\n";
        expectRejectParity("W03 nested bound method ref a->b", "hsb_w3bn", v1, v2Bad, v2Ok, "lambda", 1, 101);
    }

    // 6. 正例：插入无关局部变量不影响绑定方法引用 a::get 的匹配，也不影响同分支 { x } 改体
    {
        const std::string v1 =
            "namespace hsb_w3ok\ninternal class C(internal val n: Int) { internal fun get(): Int = n }\ninternal fun mk(): () -> Int { val a = C(1); return a::get }\ninternal val held = mk()\npublic fun probe(): Int = held()\n";
        const std::string v2 = "namespace hsb_w3ok\ninternal class C(internal val n: Int) { internal fun get(): Int = n + 50 }\ninternal fun mk(): () -> Int { val unused = 999; val a = C(1); return a::get }\ninternal val held = "
                               "mk()\npublic fun probe(): Int = held()\n";
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "hsb_w3ok", v1) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "hsb_w3ok", "probe") == 1, "W03 positive before");
        HOST_EXPECT(hosttest::hotReplace(sp, "hsb_w3ok", v2) == YK_OK, "W03 positive unrelated local allowed: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "hsb_w3ok", "probe") == 51, "W03 positive after");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }

    // 同签名闭包经局部函数分别捕获 a、b，调换位置后仍能凭来源唯一对应
    {
        const std::string head = R"(namespace hsb_move
internal fun mk(): () -> Int {
    val a = 1
    val b = 2
    fun left(): Int = a
    fun right(): Int = b
)";
        const std::string tail = R"(    return f
}
internal val held = mk()
public fun probe(): Int = held() * 100 + mk()()
)";
        const auto v1 = head + "    val f: () -> Int = { left() }\n    val g: () -> Int = { right() }\n" + tail;
        const auto v2 = head + "    val f: () -> Int = { right() + 20 }\n    val g: () -> Int = { left() + 10 }\n" + tail;
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "hsb_move", v1) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "hsb_move", "probe") == 101, "distinct captures before replacement");
        HOST_REQUIRE(hosttest::hotReplace(sp, "hsb_move", v2) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "hsb_move", "probe") == 1122, "old closure uses updated left body, new closure uses right body");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);

        sp = hosttest::newVmSpace();
        YkDevSession* dev = yk_dev_session_create(sp, nullptr);
        HOST_REQUIRE(dev != nullptr);
        YkSourceFile before{"Main.yk", v1.data(), v1.size()};
        YkSourceFile after{"Main.yk", v2.data(), v2.size()};
        YkDevModuleSpec spec{};
        spec.module_name = "hsb_move";
        spec.memory_files = &before;
        spec.memory_file_count = 1u;
        HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
        HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "hsb_move", "probe") == 101, "dev distinct captures before replacement");
        HOST_REQUIRE(yk_dev_set_module_sources(dev, "hsb_move", &after, 1u) == YK_OK);
        HOST_REQUIRE(yk_dev_wait_and_poll(dev, 60000u, nullptr) == YK_DEV_STATUS_APPLIED);
        HOST_EXPECT(hosttest::callInt(sp, "hsb_move", "probe") == 1122, "dev held follows a, fresh follows b");
        yk_dev_session_destroy(dev);
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

/* 同一泛型声明因重载导致推断字段类型不同的拆分实例在同空间共存，且与实例化顺序无关（W04） */
void runSplitGenericInstanceRepMatrix() {
    auto makeV1 = [](bool itemFirst) {
        std::string decls = itemFirst ? "internal val sItem = Split<Item>(Item(1))\ninternal val sStr = Split<String>(\"ok\")\n" : "internal val sStr = Split<String>(\"ok\")\ninternal val sItem = Split<Item>(Item(1))\n";
        return "namespace hsb_ri\n\ninternal class Item(internal val id: Int)\n\n"
               "internal fun pick(x: String): String = x\n"
               "internal fun pick(x: AnyRef): Item = Item(9)\n\n"
               "internal class Split<T : AnyRef>(internal val v: T) {\n"
               "    internal val chosen = pick(v)\n"
               "    internal fun kind(): Int = if (chosen is String) 1 else 2\n"
               "}\n\n" +
               decls + "\npublic fun probe(): Int = sStr.kind() * 10 + sItem.kind()\n";
    };
    for (bool itemFirst : {false, true}) {
        std::string label = itemFirst ? "W04 rep-inst (Item before String)" : "V01 rep-inst (String before Item)";
        const std::string v1 = makeV1(itemFirst);
        const std::string v2BadStr = R"(namespace hsb_ri

internal class Item(internal val id: Int)

internal fun pick(x: String): Item = Item(7)
internal fun pick(x: AnyRef): Item = Item(9)

internal class Split<T : AnyRef>(internal val v: T) {
    internal val chosen = pick(v)
    internal fun kind(): Int = if (chosen is String) 1 else 2
}

internal val sStr = Split<String>("ok")
internal val sItem = Split<Item>(Item(1))

public fun probe(): Int = sStr.kind() * 10 + sItem.kind()
)";
        const std::string v2BadItem = R"(namespace hsb_ri

internal class Item(internal val id: Int)

internal fun pick(x: String): String = x
internal fun pick(x: AnyRef): String = "changed"

internal class Split<T : AnyRef>(internal val v: T) {
    internal val chosen = pick(v)
    internal fun kind(): Int = if (chosen is String) 1 else 2
}

internal val sStr = Split<String>("ok")
internal val sItem = Split<Item>(Item(1))

public fun probe(): Int = sStr.kind() * 10 + sItem.kind()
)";
        const std::string v2Recover = R"(namespace hsb_ri

internal class Item(internal val id: Int)

internal fun pick(x: String): String = x
internal fun pick(x: AnyRef): Item = Item(9)

internal class Split<T : AnyRef>(internal val v: T) {
    internal val chosen = pick(v)
    internal fun kind(): Int = if (chosen is String) 3 else 4
}

internal val sStr = Split<String>("ok")
internal val sItem = Split<Item>(Item(1))

public fun probe(): Int = sStr.kind() * 10 + sItem.kind()
)";
        YkSpace* sp = hosttest::newVmSpace();
        HOST_EXPECT(hosttest::loadVm(sp, "hsb_ri", v1) == YK_OK, label + " fresh load succeeds: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "hsb_ri", "probe") == 12, label + " Split<String> and Split<Item> coexist");
        YkStatus badStrSt = hosttest::hotReplace(sp, "hsb_ri", v2BadStr);
        HOST_EXPECT(badStrSt == YK_ERR_BAD_MODULE, label + " incompatible inferred field on Split<String> rejected: " + hosttest::lastError(sp));
        YkStatus badItemSt = hosttest::hotReplace(sp, "hsb_ri", v2BadItem);
        HOST_EXPECT(badItemSt == YK_ERR_BAD_MODULE, label + " incompatible inferred field on Split<Item> rejected: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "hsb_ri", "probe") == 12, label + " old instances intact");
        YkStatus recSt = hosttest::hotReplace(sp, "hsb_ri", v2Recover);
        HOST_EXPECT(recSt == YK_OK, label + " compatible body edit allowed: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "hsb_ri", "probe") == 34, label + " updated bodies active");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    // 跨模块不同实例化顺序也不得产生虚假冲突
    {
        const std::string depSrc = R"(namespace w04dep

public class Item(public val id: Int)

public fun pick(x: String): String = x
public fun pick(x: AnyRef): Item = Item(9)

public class Split<T : AnyRef>(public val v: T) {
    public val chosen = pick(v)
    public fun kind(): Int = if (chosen is String) 1 else 2
}
)";
        const std::string appItem = "namespace w04a\nimport w04dep.*\ninternal val si = Split<Item>(Item(1))\npublic fun probe(): Int = si.kind()\n";
        const std::string appStr = "namespace w04b\nimport w04dep.*\ninternal val ss = Split<String>(\"ok\")\npublic fun probe(): Int = ss.kind()\n";
        for (bool itemFirst : {false, true}) {
            YkSpace* sp = hosttest::newVmSpace();
            HOST_REQUIRE(hosttest::loadVm(sp, "w04dep", depSrc) == YK_OK);
            if (itemFirst) {
                auto modA = hosttest::compileVmWithDep("w04a", appItem, "w04dep", depSrc);
                auto modB = hosttest::compileVmWithDep("w04b", appStr, "w04dep", depSrc);
                HOST_EXPECT(yk_space_load_module(sp, modA.data(), modA.size(), nullptr, 0u) == YK_OK, "W04 cross-mod item-first a: " + hosttest::lastError(sp));
                HOST_EXPECT(yk_space_load_module(sp, modB.data(), modB.size(), nullptr, 0u) == YK_OK, "W04 cross-mod item-first b: " + hosttest::lastError(sp));
            } else {
                auto modB = hosttest::compileVmWithDep("w04b", appStr, "w04dep", depSrc);
                auto modA = hosttest::compileVmWithDep("w04a", appItem, "w04dep", depSrc);
                HOST_EXPECT(yk_space_load_module(sp, modB.data(), modB.size(), nullptr, 0u) == YK_OK, "W04 cross-mod str-first b: " + hosttest::lastError(sp));
                HOST_EXPECT(yk_space_load_module(sp, modA.data(), modA.size(), nullptr, 0u) == YK_OK, "W04 cross-mod str-first a: " + hosttest::lastError(sp));
            }
            HOST_EXPECT(hosttest::callInt(sp, "w04a", "probe") == 2 && hosttest::callInt(sp, "w04b", "probe") == 1, "W04 cross-mod values match");
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }
}

/* X02：兄弟作用域去除出现序号后依赖结构路径、声明计数与歧义保守拒绝（同时允许无关兄弟插入并覆盖 var/VarBox、局部函数、对象表达式与绑定方法引用） */
void runStructuralCaptureIdentityMatrix() {
    // 1. 两个完整兄弟 if 重排（iffresh）：拒绝且保留旧回调 t()/f() 返回 1102
    {
        const std::string v1 = "namespace hsb_x2if\n"
                               "internal fun mk(p: Boolean): () -> Int {\n"
                               "    if (p) {\n        val x = 1\n        return { x + 0 }\n    }\n"
                               "    if (!p) {\n        val x = 2\n        return { x + 100 }\n    }\n"
                               "    return { 7 }\n"
                               "}\n"
                               "internal val t = mk(true)\ninternal val f = mk(false)\n"
                               "public fun probe(): Int = t() * 1000 + f()\n";
        const std::string v2Bad = "namespace hsb_x2if\n"
                                  "internal fun mk(p: Boolean): () -> Int {\n"
                                  "    if (!p) {\n        val x = 2\n        return { x + 100 }\n    }\n"
                                  "    if (p) {\n        val x = 1\n        return { x + 0 }\n    }\n"
                                  "    return { 7 }\n"
                                  "}\n"
                                  "internal val t = mk(true)\ninternal val f = mk(false)\n"
                                  "public fun probe(): Int = t() * 1000 + f()\n";
        const std::string v3Rec = "namespace hsb_x2if\n"
                                  "internal fun mk(p: Boolean): () -> Int {\n"
                                  "    if (p) {\n        val x = 1\n        return { x + 0 }\n    }\n"
                                  "    if (!p) {\n        val x = 2\n        return { x + 100 }\n    }\n"
                                  "    return { 7 }\n"
                                  "}\n"
                                  "internal val t = mk(true)\ninternal val f = mk(false)\n"
                                  "public fun probe(): Int = t() * 1000 + f() + 10000\n";
        expectRejectParity("X02 sibling if reorder", "hsb_x2if", v1, v2Bad, v3Rec, "ambiguous", 1102, 11102);
    }

    // 2. 参数条件 when 臂重排（paramwhen）：拒绝且保留旧回调返回 1
    {
        const std::string v1 = "namespace hsb_x2wh\n"
                               "internal fun mk(a: Boolean, b: Boolean): () -> Int {\n"
                               "    when {\n"
                               "        a -> {\n            val x = 1\n            return { x + 0 }\n        }\n"
                               "        b -> {\n            val x = 2\n            return { x + 100 }\n"
                               "        }\n"
                               "    }\n"
                               "    return { 7 }\n"
                               "}\n"
                               "internal val held = mk(true, false)\n"
                               "public fun probe(): Int = held()\n";
        const std::string v2Bad = "namespace hsb_x2wh\n"
                                  "internal fun mk(a: Boolean, b: Boolean): () -> Int {\n"
                                  "    when {\n"
                                  "        b -> {\n            val x = 2\n            return { x + 100 }\n        }\n"
                                  "        a -> {\n            val x = 1\n            return { x + 0 }\n        }\n"
                                  "    }\n"
                                  "    return { 7 }\n"
                                  "}\n"
                                  "internal val held = mk(true, false)\n"
                                  "public fun probe(): Int = held()\n";
        const std::string v3Rec = "namespace hsb_x2wh\n"
                                  "internal fun mk(a: Boolean, b: Boolean): () -> Int {\n"
                                  "    when {\n"
                                  "        a -> {\n            val x = 1\n            return { x + 0 }\n        }\n"
                                  "        b -> {\n            val x = 2\n            return { x + 100 }\n        }\n"
                                  "    }\n"
                                  "    return { 7 }\n"
                                  "}\n"
                                  "internal val held = mk(true, false)\n"
                                  "public fun probe(): Int = held() + 20\n";
        expectRejectParity("X02 param when arms reorder", "hsb_x2wh", v1, v2Bad, v3Rec, "ambiguous", 1, 21);
    }

    // 3. 正例：唯一捕获之前插入无关 if（含 vm 与 ykdev，并验证旧回调与新回调均进入新体返回 11）
    {
        const std::string v1 = "namespace hsb_x2ins\n"
                               "internal fun mk(p: Boolean): () -> Int {\n"
                               "    if (p) {\n        val x = 1\n        return { x + 0 }\n    }\n"
                               "    return { 7 }\n"
                               "}\n"
                               "internal val held = mk(true)\n"
                               "public fun probe(): Int = held() * 100 + mk(true)()\n";
        const std::string v2 = "namespace hsb_x2ins\n"
                               "internal fun mk(p: Boolean): () -> Int {\n"
                               "    if (!p) {\n        val y = 2\n    }\n"
                               "    if (p) {\n        val x = 1\n        return { x + 10 }\n    }\n"
                               "    return { 7 }\n"
                               "}\n"
                               "internal val held = mk(true)\n"
                               "public fun probe(): Int = held() * 100 + mk(true)()\n";
        for (bool viaDev : {false, true}) {
            YkSpace* sp = hosttest::newVmSpace();
            YkDevSession* dev = nullptr;
            if (viaDev) {
                dev = yk_dev_session_create(sp, nullptr);
                HOST_REQUIRE(dev != nullptr);
                YkSourceFile sf1{"Main.yk", v1.data(), v1.size()};
                YkDevModuleSpec spec{};
                spec.module_name = "hsb_x2ins";
                spec.memory_files = &sf1;
                spec.memory_file_count = 1u;
                HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
                HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
            } else {
                HOST_REQUIRE(hosttest::loadVm(sp, "hsb_x2ins", v1) == YK_OK);
            }
            HOST_EXPECT(hosttest::callInt(sp, "hsb_x2ins", "probe") == 101, "X02 insert before");
            if (viaDev) {
                YkSourceFile sf2{"Main.yk", v2.data(), v2.size()};
                HOST_REQUIRE(yk_dev_set_module_sources(dev, "hsb_x2ins", &sf2, 1u) == YK_OK);
                HOST_EXPECT(yk_dev_wait_and_poll(dev, 60000u, nullptr) == YK_DEV_STATUS_APPLIED, "X02 insert dev applied");
                yk_dev_session_destroy(dev);
            } else {
                HOST_EXPECT(hosttest::hotReplace(sp, "hsb_x2ins", v2) == YK_OK, "X02 insert vm applied: " + hosttest::lastError(sp));
            }
            HOST_EXPECT(hosttest::callInt(sp, "hsb_x2ins", "probe") == 1111, "X02 insert both old and fresh closures return 11");
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }

    // 4. 兄弟同名局部 val 插入引发声明计数歧义（scopeDeclCount 从 1 变为 2）-> 保守拒绝
    {
        const std::string v1 = "namespace hsb_x2dup\n"
                               "internal fun mk(p: Boolean): () -> Int {\n"
                               "    if (p) {\n        val x = 1\n        return { x + 0 }\n    }\n"
                               "    return { 7 }\n"
                               "}\n"
                               "internal val held = mk(true)\npublic fun probe(): Int = held()\n";
        const std::string v2Bad = "namespace hsb_x2dup\n"
                                  "internal fun mk(p: Boolean): () -> Int {\n"
                                  "    if (!p) {\n        val x = 2\n    }\n"
                                  "    if (p) {\n        val x = 1\n        return { x + 10 }\n    }\n"
                                  "    return { 7 }\n"
                                  "}\n"
                                  "internal val held = mk(true)\npublic fun probe(): Int = held()\n";
        const std::string v3Rec = "namespace hsb_x2dup\n"
                                  "internal fun mk(p: Boolean): () -> Int {\n"
                                  "    if (p) {\n        val x = 1\n        return { x + 10 }\n    }\n"
                                  "    return { 7 }\n"
                                  "}\n"
                                  "internal val held = mk(true)\npublic fun probe(): Int = held()\n";
        expectRejectParity("X02 duplicate sibling local val becomes ambiguous", "hsb_x2dup", v1, v2Bad, v3Rec, "cannot match or deleted", 1, 11);
    }

    // 5. 捕获 var / VarBox 的兄弟 if 重排：拒绝且旧回调保持返回 1；前置无关 if 插入允许
    {
        const std::string v1 = "namespace hsb_x2vb\n"
                               "internal fun mk(p: Boolean): () -> Int {\n"
                               "    if (p) {\n        var x = 1\n        val r: () -> Int = { x }\n        x = 2\n        return r\n    }\n"
                               "    if (!p) {\n        var x = 100\n        val r: () -> Int = { x }\n        x = 102\n        return r\n    }\n"
                               "    return { 7 }\n"
                               "}\n"
                               "internal val held = mk(true)\npublic fun probe(): Int = held()\n";
        const std::string v2Bad = "namespace hsb_x2vb\n"
                                  "internal fun mk(p: Boolean): () -> Int {\n"
                                  "    if (!p) {\n        var x = 100\n        val r: () -> Int = { x }\n        x = 102\n        return r\n    }\n"
                                  "    if (p) {\n        var x = 1\n        val r: () -> Int = { x }\n        x = 2\n        return r\n    }\n"
                                  "    return { 7 }\n"
                                  "}\n"
                                  "internal val held = mk(true)\npublic fun probe(): Int = held()\n";
        const std::string v3Rec = "namespace hsb_x2vb\n"
                                  "internal fun mk(p: Boolean): () -> Int {\n"
                                  "    if (p) {\n        var x = 1\n        val r: () -> Int = { x }\n        x = 2\n        return r\n    }\n"
                                  "    if (!p) {\n        var x = 100\n        val r: () -> Int = { x }\n        x = 102\n        return r\n    }\n"
                                  "    return { 7 }\n"
                                  "}\n"
                                  "internal val held = mk(true)\npublic fun probe(): Int = held() + 10\n";
        expectRejectParity("X02 sibling if varbox reorder", "hsb_x2vb", v1, v2Bad, v3Rec, "ambiguous", 2, 12);
    }

    // 6. 局部函数、对象表达式与绑定方法引用在兄弟 if 重排下的保守拒绝
    {
        const std::string v1Lf = "namespace hsb_x2lf\n"
                                 "internal fun mk(p: Boolean): () -> Int {\n"
                                 "    if (p) {\n        val x = 1\n        fun f(): Int = x\n        return ::f\n    }\n"
                                 "    if (!p) {\n        val x = 2\n        fun f(): Int = x + 100\n        return ::f\n    }\n"
                                 "    return { 7 }\n"
                                 "}\n"
                                 "internal val held = mk(true)\npublic fun probe(): Int = held()\n";
        const std::string v2Lf = "namespace hsb_x2lf\n"
                                 "internal fun mk(p: Boolean): () -> Int {\n"
                                 "    if (!p) {\n        val x = 2\n        fun f(): Int = x + 100\n        return ::f\n    }\n"
                                 "    if (p) {\n        val x = 1\n        fun f(): Int = x\n        return ::f\n    }\n"
                                 "    return { 7 }\n"
                                 "}\n"
                                 "internal val held = mk(true)\npublic fun probe(): Int = held()\n";
        const std::string v3Lf = "namespace hsb_x2lf\n"
                                 "internal fun mk(p: Boolean): () -> Int {\n"
                                 "    if (p) {\n        val x = 1\n        fun f(): Int = x\n        return ::f\n    }\n"
                                 "    if (!p) {\n        val x = 2\n        fun f(): Int = x + 100\n        return ::f\n    }\n"
                                 "    return { 7 }\n"
                                 "}\n"
                                 "internal val held = mk(true)\npublic fun probe(): Int = held() + 10\n";
        expectRejectParity("X02 sibling if local fn reorder", "hsb_x2lf", v1Lf, v2Lf, v3Lf, "ambiguous", 1, 11);

        const std::string v1Obj = "namespace hsb_x2obj\ninternal interface G { internal fun v(): Int }\n"
                                  "internal fun mk(p: Boolean): G {\n"
                                  "    if (p) {\n        val x = 1\n        return object : G { internal override fun v(): Int = x }\n    }\n"
                                  "    if (!p) {\n        val x = 2\n        return object : G { internal override fun v(): Int = x + 100 }\n    }\n"
                                  "    return object : G { internal override fun v(): Int = 7 }\n"
                                  "}\n"
                                  "internal val held = mk(true)\npublic fun probe(): Int = held.v()\n";
        const std::string v2Obj = "namespace hsb_x2obj\ninternal interface G { internal fun v(): Int }\n"
                                  "internal fun mk(p: Boolean): G {\n"
                                  "    if (!p) {\n        val x = 2\n        return object : G { internal override fun v(): Int = x + 100 }\n    }\n"
                                  "    if (p) {\n        val x = 1\n        return object : G { internal override fun v(): Int = x }\n    }\n"
                                  "    return object : G { internal override fun v(): Int = 7 }\n"
                                  "}\n"
                                  "internal val held = mk(true)\npublic fun probe(): Int = held.v()\n";
        const std::string v3Obj = "namespace hsb_x2obj\ninternal interface G { internal fun v(): Int }\n"
                                  "internal fun mk(p: Boolean): G {\n"
                                  "    if (p) {\n        val x = 1\n        return object : G { internal override fun v(): Int = x }\n    }\n"
                                  "    if (!p) {\n        val x = 2\n        return object : G { internal override fun v(): Int = x + 100 }\n    }\n"
                                  "    return object : G { internal override fun v(): Int = 7 }\n"
                                  "}\n"
                                  "internal val held = mk(true)\npublic fun probe(): Int = held.v() + 10\n";
        expectRejectParity("X02 sibling if anon object reorder", "hsb_x2obj", v1Obj, v2Obj, v3Obj, "ambiguous", 1, 11);

        const std::string v1Bref = "namespace hsb_x2br\ninternal class C(internal val n: Int) { internal fun get(): Int = n }\n"
                                   "internal fun mk(p: Boolean): () -> Int {\n"
                                   "    if (p) {\n        val c = C(1)\n        return c::get\n    }\n"
                                   "    if (!p) {\n        val c = C(102)\n        return c::get\n    }\n"
                                   "    return { 7 }\n"
                                   "}\n"
                                   "internal val held = mk(true)\npublic fun probe(): Int = held()\n";
        const std::string v2Bref = "namespace hsb_x2br\ninternal class C(internal val n: Int) { internal fun get(): Int = n }\n"
                                   "internal fun mk(p: Boolean): () -> Int {\n"
                                   "    if (!p) {\n        val c = C(102)\n        return c::get\n    }\n"
                                   "    if (p) {\n        val c = C(1)\n        return c::get\n    }\n"
                                   "    return { 7 }\n"
                                   "}\n"
                                   "internal val held = mk(true)\npublic fun probe(): Int = held()\n";
        const std::string v3Bref = "namespace hsb_x2br\ninternal class C(internal val n: Int) { internal fun get(): Int = n }\n"
                                   "internal fun mk(p: Boolean): () -> Int {\n"
                                   "    if (p) {\n        val c = C(1)\n        return c::get\n    }\n"
                                   "    if (!p) {\n        val c = C(102)\n        return c::get\n    }\n"
                                   "    return { 7 }\n"
                                   "}\n"
                                   "internal val held = mk(true)\npublic fun probe(): Int = held() + 10\n";
        expectRejectParity("X02 sibling if bound method ref reorder", "hsb_x2br", v1Bref, v2Bref, v3Bref, "ambiguous", 1, 11);
    }
}

/* Y01：推断捕获类型来源与未知契约不能相等（直接 VM 与 ykdev 双路径验证、零 Cell<Item> 污染、零初始化、代数不变与恢复） */
// 正例：VM 与 ykdev 均放行，且更新前后分别取到期望值
void expectAllowParity(const std::string& label, const std::string& v1, const std::string& v2, int32_t beforeVal, int32_t afterVal) {
    for (bool viaDev : {false, true}) {
        YkSpace* sp = hosttest::newVmSpace();
        if (viaDev) {
            YkDevSessionOptions opts{};
            opts.enable_file_watcher = 0;
            YkDevSession* dev = yk_dev_session_create(sp, &opts);
            HOST_REQUIRE(dev != nullptr);
            YkSourceFile sf1{"zz.yk", v1.data(), v1.size()};
            YkDevModuleSpec spec{};
            spec.module_name = "zz";
            spec.memory_files = &sf1;
            spec.memory_file_count = 1u;
            HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
            HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
            uint64_t g0 = yk_dev_generation(dev);
            HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == beforeVal, label + " dev before");
            YkSourceFile sf2{"zz.yk", v2.data(), v2.size()};
            HOST_REQUIRE(yk_dev_set_module_sources(dev, "zz", &sf2, 1u) == YK_OK);
            const YkDevEvent* ev = nullptr;
            YkDevStatus dst = yk_dev_wait_and_poll(dev, 60000u, &ev);
            HOST_EXPECT(dst == YK_DEV_STATUS_APPLIED && yk_dev_generation(dev) == g0 + 1u, label + " dev allowed");
            HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == afterVal, label + " dev after");
            yk_dev_session_destroy(dev);
        } else {
            HOST_REQUIRE(hosttest::loadVm(sp, "zz", v1) == YK_OK);
            HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == beforeVal, label + " vm before");
            HOST_EXPECT(hosttest::hotReplace(sp, "zz", v2) == YK_OK, label + " vm allowed: " + hosttest::lastError(sp));
            HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == afterVal, label + " vm after");
        }
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void runInferredCaptureOriginMatrix() {
    // 固定两版构造所需的 A、B 槽，让反例实际走到捕获来源检查
    const std::string bothContexts = "    val keepA = Cell(a)\n    val keepB = Cell(b)\n";
    auto makeCapSrc = [&](const std::string& extraDecls, const std::string& makeParams, const std::string& xDecl, const std::string& callArgs, const std::string& lamBody) {
        return "namespace zz\n"
               "internal class Item(internal val id: Int)\n"
               "internal class Cell<T>(internal var v: T)\n" +
               extraDecls + "internal fun <A: AnyRef, B: AnyRef> make(" + makeParams + "): () -> Int {\n" + xDecl + "    val y = b\n    return { " + lamBody + " }\n}\n" +
               "internal val cell = Cell<Item>(Item(1))\n"
               "internal val held = make<String, Item>(" +
               callArgs + ")\n" +
               "internal fun read(): Item = cell.v\n"
               "public fun probe(): Int {\n"
               "    held()\n"
               "    val o: AnyRef = read()\n"
               "    return if (o is String) 99 else if (o is Item) 2 else 0\n"
               "}\n";
    };
    const std::string identDecl = "internal fun <Z> ident(z: Z): Z = z\n";
    const std::string twoLayerDecl = "internal fun <U> innerWrap(u: U): List<U> = listOf(u)\ninternal fun <V> outerUnwrap(vs: List<V>): V = vs[0]\n";
    const std::string genMethodDecl = "internal class IdBox { internal fun <Z> id(z: Z): Z = z }\ninternal val idBox = IdBox()\n";
    const std::string genExtDecl = "internal fun <Z> Z.extId(): Z = this\n";
    const std::string genClassMethodDecl = "internal class Box<U>(internal val u: U) { internal fun <R> pickU(r: R): U = u }\n";
    const std::string genSubIfaceDecl = "internal fun <Z> firstOf(xs: List<Z>): Z = xs[0]\n";

    auto expectCapReject = [&](const std::string& label, const std::string& v1, const std::string& v2Bad, const std::string& v3Rec, const std::string& mustContain, int32_t expectedBefore = 2, int32_t expectedRec = 2) {
        // 给恢复版追加独立辅助函数以确保与已加载 v1 源码字节不同，从而让 ykdev 真实执行热替换恢复
        expectRejectParity(label, "zz", v1, v2Bad, v3Rec + "\ninternal fun okRecovered(): Int = 1\n", mustContain, expectedBefore, expectedRec);
    };
    const auto expectCapAllow = expectAllowParity;

    const std::string pBase = "a: A, b: B, c: Cell<B>";
    const std::string pFlag = "flag: Boolean, a: A, b: B, c: Cell<B>";
    const std::string aBase = "\"x\", Item(1), cell";
    const std::string aFlag = "true, \"x\", Item(1), cell";
    const std::string lamY = "val u: AnyRef = x; val w: AnyRef = y; c.v = y; 0";
    const std::string lamX = "val u: AnyRef = x; val w: AnyRef = y; c.v = x; 0";

    // 1. 直接捕获 a -> b
    expectCapReject("Y01 direct a->b", makeCapSrc("", pBase, "    val x = a\n", aBase, lamY), makeCapSrc("", pBase, "    val x = b\n", aBase, lamX),
                    makeCapSrc("", pBase, "    val x = a\n", aBase, "val u: AnyRef = x; val w: AnyRef = y; c.v = y; 0"), "cannot match");
    // 2. 泛型实参推断 ident(a) -> ident(b)
    expectCapReject("Y01 ident(a)->ident(b)", makeCapSrc(identDecl, pBase, "    val x = ident(a)\n", aBase, lamY), makeCapSrc(identDecl, pBase, "    val x = ident(b)\n", aBase, lamX),
                    makeCapSrc(identDecl, pBase, "    val x = ident(a)\n", aBase, lamY), "cannot match");
    // 3. 显式泛型实参 ident<A>(a) -> ident<B>(b)
    expectCapReject("Y01 ident<A>(a)->ident<B>(b)", makeCapSrc(identDecl, pBase, "    val x = ident<A>(a)\n", aBase, lamY), makeCapSrc(identDecl, pBase, "    val x = ident<B>(b)\n", aBase, lamX),
                    makeCapSrc(identDecl, pBase, "    val x = ident<A>(a)\n", aBase, lamY), "cannot match");
    // 4. 显式局部标注 val x: A -> val x: B
    expectCapReject("Y01 explicit x:A->x:B", makeCapSrc("", pBase, "    val x: A = a\n", aBase, lamY), makeCapSrc("", pBase, "    val x: B = b\n", aBase, lamX), makeCapSrc("", pBase, "    val x: A = a\n", aBase, lamY), "cannot match");
    // 5. if 两臂共同来源 A -> B
    expectCapReject("Y01 if common a->b", makeCapSrc("", pFlag, "    val x = if (flag) a else a\n", aFlag, lamY), makeCapSrc("", pFlag, "    val x = if (flag) b else b\n", aFlag, lamX),
                    makeCapSrc("", pFlag, "    val x = if (flag) a else a\n", aFlag, lamY), "cannot match");
    // 6. when 两臂共同来源 A -> B（真实 Boolean 参数 flag）
    expectCapReject("Y01 when common a->b", makeCapSrc("", pFlag, "    val x = when (flag) { true -> a; else -> a }\n", aFlag, lamY), makeCapSrc("", pFlag, "    val x = when (flag) { true -> b; else -> b }\n", aFlag, lamX),
                    makeCapSrc("", pFlag, "    val x = when (flag) { true -> a; else -> a }\n", aFlag, lamY), "cannot match");
    // 7. 两层泛型调用 outerUnwrap(innerWrap(a)) -> outerUnwrap(innerWrap(b))
    expectCapReject("Y01 two-layer generic call", makeCapSrc(twoLayerDecl, pBase, bothContexts + "    val x = outerUnwrap(innerWrap(a))\n", aBase, lamY),
                    makeCapSrc(twoLayerDecl, pBase, bothContexts + "    val x = outerUnwrap(innerWrap(b))\n", aBase, lamX), makeCapSrc(twoLayerDecl, pBase, bothContexts + "    val x = outerUnwrap(innerWrap(a))\n", aBase, lamY),
                    "cannot match");
    // 8. 泛型成员方法与泛型扩展方法及 Box<A>.pickU(b) -> Box<B>.pickU(a)
    expectCapReject("Y01 generic method id(a)->id(b)", makeCapSrc(genMethodDecl, pBase, "    val x = idBox.id(a)\n", aBase, lamY), makeCapSrc(genMethodDecl, pBase, "    val x = idBox.id(b)\n", aBase, lamX),
                    makeCapSrc(genMethodDecl, pBase, "    val x = idBox.id(a)\n", aBase, lamY), "cannot match");
    expectCapReject("Y01 generic ext extId a->b", makeCapSrc(genExtDecl, pBase, "    val x = a.extId()\n", aBase, lamY), makeCapSrc(genExtDecl, pBase, "    val x = b.extId()\n", aBase, lamX),
                    makeCapSrc(genExtDecl, pBase, "    val x = a.extId()\n", aBase, lamY), "cannot match");
    expectCapReject("Y01 generic ctor+field Cell(a).v->Cell(b).v", makeCapSrc("", pBase, bothContexts + "    val x = Cell(a).v\n", aBase, lamY), makeCapSrc("", pBase, bothContexts + "    val x = Cell(b).v\n", aBase, lamX),
                    makeCapSrc("", pBase, bothContexts + "    val x = Cell(a).v\n", aBase, lamY), "cannot match");
    expectCapReject("Y01 owner+method Box(a).pickU(b)->Box(b).pickU(a)", makeCapSrc(genClassMethodDecl, pBase, bothContexts + "    val x = Box(a).pickU(b)\n", aBase, lamY),
                    makeCapSrc(genClassMethodDecl, pBase, bothContexts + "    val x = Box(b).pickU(a)\n", aBase, lamX), makeCapSrc(genClassMethodDecl, pBase, bothContexts + "    val x = Box(a).pickU(b)\n", aBase, lamY), "cannot match");
    expectCapReject("Y01 sub-iface ArrayList<A> to List<Z>", makeCapSrc(genSubIfaceDecl, pBase, bothContexts + "    val x = firstOf(arrayListOf(a))\n", aBase, lamY),
                    makeCapSrc(genSubIfaceDecl, pBase, bothContexts + "    val x = firstOf(arrayListOf(b))\n", aBase, lamX), makeCapSrc(genSubIfaceDecl, pBase, bothContexts + "    val x = firstOf(arrayListOf(a))\n", aBase, lamY),
                    "cannot match");
    // 9. var / VarBox 推断来源变化
    expectCapReject("Y01 varbox ident(a)->ident(b)", makeCapSrc(identDecl, pBase, "    internal var x = ident(a)\n", aBase, "val u: AnyRef = x; val w: AnyRef = y; x = a; c.v = y; 0"),
                    makeCapSrc(identDecl, pBase, "    internal var x = ident(b)\n", aBase, "val u: AnyRef = x; val w: AnyRef = y; x = b; c.v = x; 0"),
                    makeCapSrc(identDecl, pBase, "    internal var x = ident(a)\n", aBase, "val u: AnyRef = x; val w: AnyRef = y; x = a; c.v = y; 0"), "cannot match");
    // 10. 表达式体无显式返回类型的泛型恒等函数
    const std::string identExprDecl = "internal fun <Z> identE(z: Z) = z\n";
    expectCapReject("Y01 expr-body identE(a)->identE(b)", makeCapSrc(identExprDecl, pBase, "    val x = identE(a)\n", aBase, lamY), makeCapSrc(identExprDecl, pBase, "    val x = identE(b)\n", aBase, lamX),
                    makeCapSrc(identExprDecl, pBase, "    val x = identE(a)\n", aBase, lamY), "cannot match");
    // 11. 不同来源但最终具体实参均为 Item（按声明位置判定）
    {
        const std::string sameConcreteV1 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n" + identDecl +
                                           "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int { val x = ident(a); val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = y; 0 } }\n"
                                           "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<Item, Item>(Item(9), Item(1), cell)\n"
                                           "public fun probe(): Int { held(); return cell.v.id }\n";
        const std::string sameConcreteV2 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n" + identDecl +
                                           "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int { val x = ident(b); val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = x; 0 } }\n"
                                           "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<Item, Item>(Item(9), Item(1), cell)\n"
                                           "public fun probe(): Int { held(); return cell.v.id }\n";
        expectCapReject("Y01 same concrete Item A->B", sameConcreteV1, sameConcreteV2, sameConcreteV1, "cannot match", 1, 1);
    }
    // 12. 未知 / 无实例证据的实例依赖捕获：不得因 #inst-dep == #inst-dep 放行（即使同源重替也须保守拒绝）
    {
        const std::string ovDecl = "internal fun pick(x: String): String = x\ninternal fun pick(x: AnyRef): Item = Item(9)\ninternal fun other(x: String): Item = Item(5)\ninternal fun other(x: AnyRef): Item = Item(9)\ninternal fun "
                                   "other(x: Item): String = \"s\"\n";
        const std::string unkV1 = makeCapSrc(ovDecl, pBase, "    val x = pick(a)\n", aBase, "val u: AnyRef = x; val w: AnyRef = y; c.v = y; 0");
        const std::string unkV2 = makeCapSrc(ovDecl, pBase, "    val x = other(a)\n", aBase, "val u: AnyRef = x; val w: AnyRef = y; c.v = y; 0");
        for (int pairIdx = 0; pairIdx < 2; ++pairIdx) {
            const std::string& candBody = (pairIdx == 0) ? unkV2 : unkV1;
            const std::string label = (pairIdx == 0) ? "Y01 unproven inst-dep pick->other" : "Y01 unproven inst-dep pick->pick";
            const std::string cand = candBody + "\n@Native(\"zz.tick_init\")\ninternal fun tickInit(): Int\ninternal val shouldNeverRun = tickInit()\n";
            std::string vmReason;
            std::string devReason;
            for (bool viaDev : {false, true}) {
                YkSpace* sp = hosttest::newVmSpace();
                bindTickInit(sp, "zz");
                if (viaDev) {
                    YkDevSessionOptions opts{};
                    opts.enable_file_watcher = 0;
                    YkDevSession* dev = yk_dev_session_create(sp, &opts);
                    HOST_REQUIRE(dev != nullptr);
                    YkSourceFile sf1{"Main.yk", unkV1.data(), unkV1.size()};
                    YkDevModuleSpec spec{};
                    spec.module_name = "zz";
                    spec.memory_files = &sf1;
                    spec.memory_file_count = 1u;
                    HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
                    HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
                    uint64_t g0 = yk_dev_generation(dev);
                    HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 2, label + " dev before");
                    g_initHits = 0;
                    YkSourceFile sf2{"Main.yk", cand.data(), cand.size()};
                    HOST_REQUIRE(yk_dev_set_module_sources(dev, "zz", &sf2, 1u) == YK_OK);
                    const YkDevEvent* ev = nullptr;
                    YkDevStatus dst = yk_dev_wait_and_poll(dev, 60000u, &ev);
                    devReason = (ev != nullptr && ev->message != nullptr) ? std::string(ev->message) : std::string();
                    HOST_EXPECT(dst == YK_DEV_STATUS_RESTART_REQUIRED && yk_dev_generation(dev) == g0 && g_initHits == 0, label + " dev rejected: " + devReason);
                    HOST_EXPECT(devReason.find("unproven") != std::string::npos, label + " dev reason contains 'unproven': " + devReason);
                    HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 2, label + " dev old intact");
                    yk_dev_session_destroy(dev);
                } else {
                    HOST_REQUIRE(hosttest::loadVm(sp, "zz", unkV1) == YK_OK);
                    HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 2, label + " vm before");
                    g_initHits = 0;
                    YkStatus st = hosttest::hotReplace(sp, "zz", cand);
                    vmReason = hosttest::lastError(sp);
                    HOST_EXPECT(st == YK_ERR_BAD_MODULE && g_initHits == 0, label + " vm rejected: " + vmReason);
                    HOST_EXPECT(vmReason.find("unproven") != std::string::npos, label + " vm reason contains 'unproven': " + vmReason);
                    HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 2, label + " vm old intact");
                }
                HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
            }
            HOST_EXPECT(!devReason.empty() && vmReason.find(devReason) != std::string::npos, label + " vm/dev reason parity");
        }
    }
    // 13. 正例：固定来源仅改闭包实现，及等价显式/推断转换
    {
        const std::string posV1 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n" + identDecl +
                                  "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int { val x = ident(b); val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = y; 1 } }\n"
                                  "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(\"x\", Item(1), cell)\n"
                                  "internal fun read(): Item = cell.v\n"
                                  "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string posV2 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n" + identDecl +
                                  "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int { val x: B = ident<B>(b); val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = x; 5 } }\n"
                                  "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(\"x\", Item(1), cell)\n"
                                  "internal fun read(): Item = cell.v\n"
                                  "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        expectCapAllow("Y01 fixed source & inferred==explicit", posV1, posV2, 1, 5);
    }
    // 14. 正例：when 推断与 if 显式等价
    {
        const std::string eqV1 =
            "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
            "internal fun <A: AnyRef, B: AnyRef> make(flag: Boolean, a: A, b: B, c: Cell<B>): () -> Int { val x = when (flag) { true -> b; else -> b }; val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = y; 3 } }\n"
            "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(true, \"x\", Item(1), cell)\n"
            "internal fun read(): Item = cell.v\n"
            "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string eqV2 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                 "internal fun <A: AnyRef, B: AnyRef> make(flag: Boolean, a: A, b: B, c: Cell<B>): () -> Int { val x: B = if (flag) b else b; val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = x; 7 } }\n"
                                 "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(true, \"x\", Item(1), cell)\n"
                                 "internal fun read(): Item = cell.v\n"
                                 "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        expectCapAllow("Y01 when inferred == if explicit", eqV1, eqV2, 3, 7);
    }
}

std::string replaceAll(std::string text, const std::string& from, const std::string& to) {
    for (size_t pos = 0; (pos = text.find(from, pos)) != std::string::npos; pos += to.size()) {
        text.replace(pos, from.size(), to);
    }
    return text;
}

// Z01：接收者经 when 主体、for 循环变量或解构绑定后调用所属泛型类的方法，返回值须取得接收者实参的来源，
// 被调声明的 O0/F0 不得留在调用方闭包的捕获契约中
void runReceiverOriginMatrix() {
    const std::string decls = "namespace zz\n"
                              "internal class Item(internal val id: Int)\n"
                              "internal class Hold<V>(internal val value: V) {\n"
                              "    internal fun <Z> get(z: Z): V = value\n"
                              "    internal fun plain(z: Int): V = value\n"
                              "    internal fun <Z> all(z: Z): List<V> = listOf(value)\n"
                              "    internal fun <Z> pair(z: Z): Both<V, Z> = Both(value, z)\n"
                              "    internal fun <Z> echo(z: Z): Z = z\n"
                              "}\n"
                              "internal class Cell<T>(internal var v: T)\n"
                              "internal data class Duo<Z>(internal val one: Z, internal val two: Int)\n"
                              "internal data class Both<K, L>(internal val k: K, internal val l: L)\n"
                              "internal fun <Z: AnyRef> Z?.orElse(q: Z): Z = this ?: q\n"
                              "internal class Keep {\n"
                              "    internal fun text(): String = Hold(\"k\").get(1)\n"
                              "    internal fun item(): Item = Hold(Item(2)).get(1)\n"
                              "}\n";
    const std::string probe = "internal fun read(): Item = cell.v\n"
                              "public fun probe(): Int {\n"
                              "    val r = held()\n"
                              "    val o: AnyRef = read()\n"
                              "    return if (o is String) 99 else if (o is Item) r else 0\n"
                              "}\n";
    const std::string bareMake = "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int {\n";
    const std::string topMake = bareMake + "val keepA = Cell(a)\nval keepB = Cell(b)\n";
    const std::string topHeld = "}\ninternal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(\"x\", Item(1), cell)\n";
    // 调用方自身也有 0 号所有者形参：旧闭包来自 a，新来源为真正的 #tp:O0
    const std::string ownerMake = "internal class Own<P: AnyRef, Q: AnyRef>(internal val b: P, internal val a: Q) {\ninternal fun make(c: Cell<P>): () -> Int {\n";
    const std::string ownerHeld = "}\n}\ninternal val cell = Cell<Item>(Item(1))\ninternal val held = Own<Item, String>(Item(1), \"x\").make(cell)\n";
    // $S 为接收者的来源实参，$T 为其类型形参（仅顶层 make 使用），$L 为捕获 x 的闭包
    auto source = [&](const std::string& make, const std::string& held, const std::string& bind, const std::string& origin, const std::string& stored, int ret) {
        const std::string lambda = "val y = b\nreturn { val u: AnyRef = x; val w: AnyRef = y; c.v = " + stored + "; " + std::to_string(ret) + " }\n";
        return decls + make + replaceAll(replaceAll(replaceAll(bind, "$L", lambda), "$S", origin), "$T", origin == "a" ? "A" : "B") + held + probe;
    };
    struct BindCase {
        const char* label;
        const char* bind;
        const char* stored = "x";
        bool ownerCaller = false;
    };
    const std::vector<BindCase> cases = {
        {"val generic method", "val h = Hold($S)\nval x = h.get(1)\n$L"},
        {"when subject", "when (val h = Hold($S)) { else -> {\nval x = h.get(1)\n$L} }\n"},
        {"for element", "for (h in listOf(Hold($S))) {\nval x = h.get(1)\n$L}\nreturn { 7 }\n"},
        {"destructuring", "val (h, _) = Duo(Hold($S), 7)\nval x = h.get(1)\n$L"},
        {"for destructuring", "for ((h, _) in listOf(Duo(Hold($S), 7))) {\nval x = h.get(1)\n$L}\nreturn { 7 }\n"},
        {"when non-generic method", "when (val h = Hold($S)) { else -> {\nval x = h.plain(1)\n$L} }\n"},
        {"for non-generic method", "for (h in listOf(Hold($S))) {\nval x = h.plain(1)\n$L}\nreturn { 7 }\n"},
        {"nested owner result", "when (val h = Hold($S)) { else -> {\nval x = h.all(1)\n$L} }\n", "x[0]"},
        {"owner and method params", "for (h in listOf(Hold($S))) {\nval x = h.pair(b)\n$L}\nreturn { 7 }\n", "x.k"},
        {"nested receiver", "val (h, _) = Duo(Hold(Hold($S)), 7)\nval x = h.get(1).get(2)\n$L"},
        {"type test", "val r: AnyRef = $S\nval ka = r is A\nval kb = r is B\nval x = if (r is $T) r else panic(\"n\")\n$L"},
        {"when type test", "val r: AnyRef = $S\nval ka = r is A\nval kb = r is B\nwhen (val e = r) { is $T -> {\nval x = e\n$L}\nelse -> return { 7 } }\n"},
        {"nullable receiver", "val x = $S.orElse($S)\n$L"},
        {"caller owner when", "when (val h = Hold($S)) { else -> {\nval x = h.get(1)\n$L} }\n", "x", true},
        {"caller owner for", "for (h in listOf(Hold($S))) {\nval x = h.get(1)\n$L}\nreturn { 7 }\n", "x", true},
        {"caller owner destructuring", "val (h, _) = Duo(Hold($S), 7)\nval x = h.get(1)\n$L", "x", true},
    };
    for (const auto& bc : cases) {
        const std::string label = std::string("Z01 ") + bc.label;
        const std::string& make = bc.ownerCaller ? ownerMake : topMake;
        const std::string& held = bc.ownerCaller ? ownerHeld : topHeld;
        // 负例：来源由 a 改为 b 且新闭包把 x 写入 Cell<Item>，旧闭包环境中的 x 实为 String
        expectRejectParity(label + " origin change", "zz", source(make, held, bc.bind, "a", "y", 1), source(make, held, bc.bind, "b", bc.stored, 2), source(make, held, bc.bind, "a", "y", 3), "cannot match or deleted anonymous lambda", 1,
                           3);
        // 正例：来源不变仅改闭包体
        expectAllowParity(label + " same origin", source(make, held, bc.bind, "b", "y", 1), source(make, held, bc.bind, "b", bc.stored, 2), 1, 2);
    }

    auto top = [&](const std::string& bind, const std::string& stored, int ret) { return source(topMake, topHeld, bind, "b", stored, ret); };
    // 不固定槽时，只构造 Hold<A> 改为只构造 Hold<B> 会改变隐藏槽的逻辑绑定，须在匹配闭包前拒绝
    auto changedSlot = [&](const std::string& origin, int ret) { return source(bareMake, topHeld, "val h = Hold($S)\nval x = h.echo(b)\n$L", origin, "y", ret); };
    expectRejectParity("Z01 changed construction context", "zz", changedSlot("a", 1), changedSlot("b", 2), changedSlot("a", 3), "incompatible signature or witness contract", 1, 3);
    // 固定 A、B 两个槽后，只使用方法自身形参的返回值与接收者来源无关，更换接收者不得误拒
    expectAllowParity("Z01 method-only param ignores receiver", top("when (val h = Hold(a)) { else -> {\nval x = h.echo(b)\n$L} }\n", "y", 1), top("when (val h = Hold(b)) { else -> {\nval x = h.echo(b)\n$L} }\n", "x", 2), 1, 2);
    // 显式与推断实参、标注与未标注主体等价
    expectAllowParity("Z01 inferred equals explicit", top("when (val h = Hold(b)) { else -> {\nval x = h.get(1)\n$L} }\n", "y", 1), top("when (val h = Hold<B>(b)) { else -> {\nval x: B = h.get<Int>(1)\n$L} }\n", "x", 2), 1, 2);
    // 部分替换：方法形参换成调用方形参后仍与所属形参一同保留
    expectAllowParity("Z01 partial substitution", top("for (h in listOf(Hold(1))) {\nval x = h.pair(b)\n$L}\nreturn { 7 }\n", "y", 1), top("for (h in listOf(Hold(1))) {\nval x = h.pair<B>(b)\n$L}\nreturn { 7 }\n", "x.l", 2), 1, 2);
    // inline 函数体内的闭包展开后属于调用方，捕获键须写成调用方的来源
    {
        auto inlined = [&](const std::string& origin, const std::string& stored, int ret) {
            const std::string snap = "internal inline fun <Z: AnyRef, W: AnyRef> snap(x: Z, y: W, c: Cell<W>): () -> Int = { val u: AnyRef = x; val w: AnyRef = y; c.v = " + stored + "; " + std::to_string(ret) + " }\n";
            return decls + snap + topMake + "return snap(" + origin + ", b, c)\n" + topHeld + probe;
        };
        auto inlinedSame = [&](const std::string& stored, int ret) { return replaceAll(inlined("b", stored, ret), "<Z: AnyRef, W: AnyRef> snap(x: Z,", "<W: AnyRef> snap(x: W,"); };
        expectRejectParity("Z01 inline closure origin change", "zz", inlined("a", "y", 1), replaceAll(inlined("b", "y", 2), "c.v = y", "c.v = y; val z: AnyRef = x"), inlined("a", "y", 3), "cannot match or deleted anonymous lambda", 1, 3);
        expectAllowParity("Z01 inline closure same origin", inlinedSame("y", 1), inlinedSame("x", 2), 1, 2);
    }
    // 形参可绑定可空类型时，去空前后的捕获不是同一契约，旧闭包中的 null 不得进入按非空编译的新体
    {
        auto nullable = [&](const std::string& value, int ret) {
            return "namespace zz\ninternal class Item(internal val id: Int)\ninternal fun <A> make(a: A, d: A): () -> Int {\nval k = d!!\nval x = " + value + "\nreturn { val u = x; " + std::to_string(ret) +
                   " }\n}\ninternal val held = make<Item?>(null, Item(1))\npublic fun probe(): Int = held()\n";
        };
        expectRejectParity("Z01 null check origin", "zz", nullable("a", 1), nullable("if (a != null) a else panic(\"n\")", 2), nullable("a", 3), "cannot match or deleted anonymous lambda", 1, 3);
        expectAllowParity("Z01 null kept", nullable("a", 1), nullable("a", 2), 1, 2);
    }
    // 两版的 x 在共享实例中类型相同，在实际实例中不同；旧容器里的值不符合新体对元素类型的假定
    {
        struct StoredCase {
            const char* label;
            const char* params;
            const char* common;
            const char* oldBind;
            const char* newBind;
            const char* held;
            bool isProven = true;
        };
        const std::string types = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\ninternal interface P\ninternal class PP : P\ninternal class P2 : P\ninternal fun <Z> same(z: Z): Z = "
                                  "z\ninternal fun <Z: AnyRef> Z?.sure(): Z = this!!\ninternal fun <Z> put(c: Cell<Z>, v: Z) { c.v = v }\n";
        const std::vector<StoredCase> stored = {
            // 对非空值检查可空目标不收窄，旧容器实为 Cell<AnyRef>
            {"nullable test target", "<A: AnyRef, B: AnyRef> make(a: A, b: B, r: AnyRef, c: Cell<B>)", "val k = r is B?", "if (r !is B?) panic(\"n\")\nval x = Cell(r)\nx.v = a", "val x = Cell(b)",
             "make<String, Item>(\"s\", Item(2), Item(3), Cell<Item>(Item(1)))"},
            // 收窄只在部分实例生效，经泛型调用后不得重新变成具体类型
            {"unproven argument", "<A: AnyRef> make(a: A, p: P, c: Cell<A>)", "val k = p is A", "val x = Cell(if (a is P) same(p) else panic(\"n\"))", "val x = Cell(if (a is P) same(a) else panic(\"n\"))",
             "make<PP>(PP(), P2(), Cell<PP>(PP()))", false},
            // 与 null 比较不收窄 AnyRef?，旧容器仍可存入 null
            {"null comparison", "<A> make(a: A, b: A, c: Cell<AnyRef>)", "if (a == null) panic(\"n\")\nval y = a.sure()", "val x = Cell(a)\nput(x, b)", "val x = Cell(y)\nput(x, y)", "make<AnyRef?>(\"s\", null, Cell<AnyRef>(\"t\"))"},
        };
        for (const StoredCase& sc : stored) {
            auto build = [&](const char* bind, const char* store, int ret) {
                return types + "internal fun " + sc.params + ": () -> Int {\n" + sc.common + "\n" + bind + "\nreturn { val u: AnyRef = x; val w: AnyRef = c; " + store + std::to_string(ret) + " }\n}\ninternal val held = " + sc.held +
                       "\npublic fun probe(): Int = held()\n";
            };
            const std::string label = std::string("Z01 stored ") + sc.label;
            expectRejectParity(label, "zz", build(sc.oldBind, "", 1), build(sc.newBind, "c.v = x.v; ", 2), build(sc.oldBind, "", 3), "cannot match or deleted anonymous lambda", 1, 3);
            if (sc.isProven) {
                expectAllowParity(label + " same origin", build(sc.newBind, "", 1), build(sc.newBind, "c.v = x.v; ", 2), 1, 2);
            }
        }
    }
    // 接收者实参来源无法证明：来源相同也不得以两侧同为未知放行
    {
        const std::string pick = "internal fun pick(x: String): String = x\ninternal fun pick(x: AnyRef): Item = Item(9)\n";
        auto unproven = [&](int ret) { return source(topMake, topHeld, "when (val h = Hold(pick(a))) { else -> {\nval x = h.get(1)\n$L} }\n", "a", "y", ret) + pick; };
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "zz", unproven(1)) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 1, "Z01 unproven receiver cold load");
        HOST_EXPECT(hosttest::hotReplace(sp, "zz", unproven(2)) == YK_ERR_BAD_MODULE, "Z01 unproven receiver rejected");
        HOST_EXPECT(hosttest::lastError(sp).find("unproven") != std::string::npos, "Z01 unproven receiver reason: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 1, "Z01 unproven receiver old intact");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

// P0：共享泛型函数体更新须对仍可进入该共享体的旧实例安全（涵盖直接路径 v1->v3、三版 GC 路径 v1->v2->GC->v3、
// 闭包与接口双入口、间接流向、嵌套/内联/局部入口、无关安全改体、实例换序与跨模块共享调用）
void runSharedGenericBodySafetyMatrix() {
    auto compileFailMsg = [](const std::string& mod, const std::string& src) -> std::string {
        std::string filePath = mod + ".yk";
        YkCompileOptions opts{};
        opts.module_name = mod.c_str();
        opts.file_path = filePath.c_str();
        opts.source_utf8 = src.data();
        opts.source_len = src.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        YkCompileResult* res = yk_compile(&opts);
        HOST_REQUIRE(res != nullptr);
        std::string msg;
        if (!yk_compile_succeeded(res)) {
            for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
                const YkDiagnostic* d = yk_compile_diag_at(res, i);
                if (d != nullptr && d->message != nullptr) {
                    if (!msg.empty()) {
                        msg += "\n";
                    }
                    msg += d->message;
                }
            }
        }
        yk_compile_result_destroy(res);
        return msg;
    };

    auto withTickDecl = [](const std::string& mod, const std::string& src, bool appendSentinelInit) -> std::string {
        const std::string tickDecl = "@Native(\"" + mod + ".tick_init\")\ninternal fun tickInit(): Int\n";
        std::string out = src;
        size_t nl = out.find('\n');
        if (out.rfind("namespace ", 0) == 0 && nl != std::string::npos) {
            out = out.substr(0, nl + 1) + "\n" + tickDecl + "\n" + out.substr(nl + 1);
        } else {
            out = tickDecl + "\n" + out;
        }
        if (appendSentinelInit) {
            out += "\ninternal val shouldNeverRun = tickInit()\n";
        }
        return out;
    };

    // 验证两版直接路径（v1->v3）与三版 GC 路径（v1->v2->GC->v3）在直接 VM 与 ykdev 下均拒绝、零初始化、旧值与代数不变，且拒绝后仍可继续安全更新
    auto checkDirectAndThreeStep = [&](const std::string& label, const std::string& v1, const std::string& v2, const std::string& v3, const std::string& invalidSrc, const std::string& recoverV4) {
        // 0. 冷装 v3 必须成功并读到 2；invalid 必须静态编译报错 expected Item, got String
        {
            YkSpace* sp = hosttest::newVmSpace();
            HOST_REQUIRE(hosttest::loadVm(sp, "zz", v3) == YK_OK);
            HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 2, label + " cold v3 probe == 2");
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        if (!invalidSrc.empty()) {
            const std::string err = compileFailMsg("zz", invalidSrc);
            HOST_EXPECT(err.find("Item") != std::string::npos && err.find("String") != std::string::npos, label + " invalid compile error mentions Item/String: " + err);
        }

        const std::string f1 = withTickDecl("zz", v1, false);
        const std::string f2 = withTickDecl("zz", v2, false);
        const std::string f3 = withTickDecl("zz", v3, true);
        const std::string f4 = withTickDecl("zz", recoverV4, false);

        // 1. 直接路径 v1 -> v3（VM 与 ykdev）
        expectRejectParity(label + " direct v1->v3", "zz", v1, v3, recoverV4, "unproven", 2, 5);

        // 2. 三版路径 v1 -> v2 -> GC -> v3（VM 与 ykdev）
        std::string vmReason;
        std::string devReason;
        for (bool viaDev : {false, true}) {
            YkSpace* sp = hosttest::newVmSpace();
            bindTickInit(sp, "zz");
            if (!viaDev) {
                HOST_REQUIRE(hosttest::loadVm(sp, "zz", f1) == YK_OK);
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 2, label + " three vm v1 == 2");
                HOST_EXPECT(hosttest::hotReplace(sp, "zz", f2) == YK_OK, label + " three vm v1->v2 allowed: " + hosttest::lastError(sp));
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 2, label + " three vm v2 == 2");
                HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
                g_initHits = 0;
                YkStatus st = hosttest::hotReplace(sp, "zz", f3);
                vmReason = hosttest::lastError(sp);
                HOST_EXPECT(st == YK_ERR_BAD_MODULE, label + " three vm v2->v3 rejected: " + vmReason);
                HOST_EXPECT(g_initHits == 0, label + " three vm v3 candidate init never ran");
                HOST_EXPECT(vmReason.find("unproven") != std::string::npos, label + " three vm reason contains unproven: " + vmReason);
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 2, label + " three vm old still 2");
                HOST_EXPECT(hosttest::hotReplace(sp, "zz", f4) == YK_OK, label + " three vm recovery ok: " + hosttest::lastError(sp));
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 5, label + " three vm recovered == 5");
            } else {
                YkDevSessionOptions opts{};
                opts.enable_file_watcher = 0;
                YkDevSession* dev = yk_dev_session_create(sp, &opts);
                HOST_REQUIRE(dev != nullptr);
                YkSourceFile sf1{"Main.yk", f1.data(), f1.size()};
                YkDevModuleSpec spec{};
                spec.module_name = "zz";
                spec.memory_files = &sf1;
                spec.memory_file_count = 1u;
                HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
                HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 2, label + " three dev v1 == 2");
                uint64_t g1 = yk_dev_generation(dev);

                YkSourceFile sf2{"Main.yk", f2.data(), f2.size()};
                HOST_REQUIRE(yk_dev_set_module_sources(dev, "zz", &sf2, 1u) == YK_OK);
                const YkDevEvent* ev = nullptr;
                YkDevStatus st2 = yk_dev_wait_and_poll(dev, 60000u, &ev);
                HOST_EXPECT(st2 == YK_DEV_STATUS_APPLIED && yk_dev_generation(dev) == g1 + 1u, label + " three dev v1->v2 applied");
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 2, label + " three dev v2 == 2");
                uint64_t g2 = yk_dev_generation(dev);

                HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
                g_initHits = 0;
                YkSourceFile sf3{"Main.yk", f3.data(), f3.size()};
                HOST_REQUIRE(yk_dev_set_module_sources(dev, "zz", &sf3, 1u) == YK_OK);
                YkDevStatus st3 = yk_dev_wait_and_poll(dev, 60000u, &ev);
                devReason = (ev != nullptr && ev->message != nullptr) ? std::string(ev->message) : std::string();
                HOST_EXPECT(st3 == YK_DEV_STATUS_RESTART_REQUIRED, label + " three dev v2->v3 rejected: " + devReason);
                HOST_EXPECT(yk_dev_generation(dev) == g2, label + " three dev generation unchanged");
                HOST_EXPECT(g_initHits == 0, label + " three dev v3 candidate init never ran");
                HOST_EXPECT(devReason.find("unproven") != std::string::npos, label + " three dev reason contains unproven: " + devReason);
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 2, label + " three dev old still 2");

                YkSourceFile sf4{"Main.yk", f4.data(), f4.size()};
                HOST_REQUIRE(yk_dev_set_module_sources(dev, "zz", &sf4, 1u) == YK_OK);
                YkDevStatus st4 = yk_dev_wait_and_poll(dev, 60000u, &ev);
                HOST_EXPECT(st4 == YK_DEV_STATUS_APPLIED && yk_dev_generation(dev) == g2 + 1u, label + " three dev recovery applied");
                HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 5, label + " three dev recovered == 5");
                yk_dev_session_destroy(dev);
            }
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        HOST_EXPECT(!devReason.empty() && vmReason.find(devReason) != std::string::npos, label + " three vm/dev reason parity");
    };

    // 1. 独立反例 A：closure 入口（无额外签名变化，完整对应 handoff/closure v1/v2/v3/invalid）
    {
        const std::string cV1 = "namespace zz\n"
                                "internal class Item(internal val id: Int)\n"
                                "internal class Cell<T>(internal var v:T)\n"
                                "internal fun <A:AnyRef,B:AnyRef> make(a:A,b:B,c:Cell<B>):()->Int {\n"
                                "    return { val u:AnyRef=a; val w:AnyRef=b; c.v=b; 0 }\n"
                                "}\n"
                                "internal val cell=Cell<Item>(Item(1))\n"
                                "internal val held=make<String,Item>(\"x\",Item(1),cell)\n"
                                "internal fun read():Item=cell.v\n"
                                "public fun probe():Int { held(); val o:AnyRef=read(); return if(o is String) 99 else if(o is Item) 2 else 0 }\n";
        const std::string cV2 = replaceAll(cV1, "make<String,Item>(\"x\",Item(1),cell)", "make<Item,Item>(Item(7),Item(1),cell)");
        const std::string cV3 = replaceAll(cV2, "c.v=b;", "c.v=a;");
        const std::string cInvalid = replaceAll(cV1, "c.v=b;", "c.v=a;");
        const std::string cRec = replaceAll(replaceAll(cV2, "c.v=b; 0", "c.v=b; 5"), "if(o is Item) 2", "if(o is Item) 5");
        checkDirectAndThreeStep("shared body closure", cV1, cV2, cV3, cInvalid, cRec);

        // 精度对照：冷装 v2 后更新到 v3 同样保守拒绝
        expectRejectParity("shared body closure cold v2->v3", "zz", cV2, cV3, cRec, "unproven", 2, 5);

        // 正例：冷装 v3 后只改同模块无关函数（make 与闭包体未改），应放行
        const std::string cUnrel1 = cV3 + "public fun tag(): Int = 10\n";
        const std::string cUnrel2 = cV3 + "public fun tag(): Int = 20\n";
        {
            const std::string u1 = replaceAll(cUnrel1, "public fun probe():Int", "internal fun probeInner():Int") + "public fun probe(): Int = probeInner() + tag()\n";
            const std::string u2 = replaceAll(cUnrel2, "public fun probe():Int", "internal fun probeInner():Int") + "public fun probe(): Int = probeInner() + tag()\n";
            expectAllowParity("shared body closure cold v3 unrelated edit", u1, u2, 12, 22);
        }

        // 正例：普通共享泛型安全改体，确认旧闭包确实执行新逻辑
        const std::string cSafeV1 = replaceAll(cV1, "held(); val o:AnyRef=read(); return if(o is String) 99 else if(o is Item) 2 else 0", "val r=held(); val o:AnyRef=read(); return if(o is String) 99 else if(o is Item) r else 0");
        const std::string cSafeV2 = replaceAll(cSafeV1, "c.v=b; 0", "c.v=b; 7");
        expectAllowParity("shared body closure safe body update runs new logic", cSafeV1, cSafeV2, 0, 7);
    }

    // 2. 独立反例 B：interface 入口（无 Lambda，完整对应 handoff/interface v1/v2/v3/invalid）
    {
        const std::string iV1 = "namespace zz\n"
                                "internal class Item(internal val id: Int)\n"
                                "internal interface Job { internal fun run():Int }\n"
                                "internal class Cell<T>(internal var v:T)\n"
                                "internal class Worker<A:AnyRef,B:AnyRef>(internal val a:A,internal val b:B,internal val c:Cell<B>):Job {\n"
                                "    internal override fun run():Int { c.v=b; return 0 }\n"
                                "}\n"
                                "internal val cell=Cell<Item>(Item(1))\n"
                                "internal val held:Job=Worker<String,Item>(\"x\",Item(1),cell)\n"
                                "internal fun read():Item=cell.v\n"
                                "public fun probe():Int { held.run(); val o:AnyRef=read(); return if(o is String) 99 else if(o is Item) 2 else 0 }\n";
        const std::string iV2 = replaceAll(iV1, "Worker<String,Item>(\"x\",Item(1),cell)", "Worker<Item,Item>(Item(7),Item(1),cell)");
        const std::string iV3 = replaceAll(iV2, "c.v=b;", "c.v=a;");
        const std::string iInvalid = replaceAll(iV1, "c.v=b;", "c.v=a;");
        const std::string iRec = replaceAll(replaceAll(iV2, "return 0", "return 5"), "if(o is Item) 2", "if(o is Item) 5");
        checkDirectAndThreeStep("shared body interface", iV1, iV2, iV3, iInvalid, iRec);
        const std::string relayDecl = "fun <X:AnyRef,Y:AnyRef> relay(x:X,t:Cell<Y>){ t.v=x }\n";
        const std::string relay = "internal " + relayDecl;
        auto via = [&](std::string src, std::string call) { return replaceAll(src, "c.v=b;", call + ";") + relay; };
        const auto p1 = via(iV1, "relay<B,B>(b,c)");
        const auto p2 = via(iV2, "relay<B,B>(b,c)");
        const auto p3 = via(iV2, "relay<A,B>(a,c)");
        checkDirectAndThreeStep("transitive paired", p1, p2, p3, via(iV1, "relay<A,B>(a,c)"), via(iRec, "relay<B,B>(b,c)"));
        // 定义模块保留同一共享实现，仅使用方重编，旧对象仍能通过接口进入调用方
        {
            const std::string lib = "namespace lib\npublic class Cell<T>(public var v:T)\npublic " + relayDecl + "public fun force(){ relay<String,String>(\"x\",Cell<String>(\"y\")) }\n";
            auto app = [&](const std::string& src) { return replaceAll(replaceAll(replaceAll(src, relay, ""), "internal class Cell<T>(internal var v:T)", ""), "namespace zz", "namespace zz\nimport lib.*"); };
            auto v1 = app(p1), v2 = app(p2), v3 = app(p3);
            auto provider = hosttest::compileVm("lib", lib);
            auto a = hosttest::compileVmWithDep("zz", v1, "lib", lib);
            auto b = hosttest::compileVmWithDep("zz", v2, "lib", lib);
            auto c = hosttest::compileVmWithDep("zz", v3, "lib", lib);
            auto* sp = hosttest::newVmSpace();
            HOST_REQUIRE(yk_space_load_module(sp, provider.data(), provider.size(), nullptr, 0u) == YK_OK);
            HOST_REQUIRE(yk_space_load_module(sp, a.data(), a.size(), nullptr, 0u) == YK_OK);
            HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 2, "transitive imported relay initial");
            HOST_EXPECT(yk_space_hot_replace_module(sp, b.data(), b.size()) == YK_OK, "transitive imported relay unchanged call: " + hosttest::lastError(sp));
            HOST_EXPECT(yk_space_hot_replace_module(sp, c.data(), c.size()) == YK_ERR_BAD_MODULE, "transitive imported relay changed call");
            HOST_EXPECT(hosttest::lastError(sp).find("unproven") != std::string::npos, "transitive imported relay reason: " + hosttest::lastError(sp));
            HOST_EXPECT(hosttest::callInt(sp, "zz", "probe") == 2, "transitive imported relay preserved");
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
            sp = hosttest::newVmSpace();
            YkDevSessionOptions opts{};
            opts.enable_file_watcher = 0;
            auto* dev = yk_dev_session_create(sp, &opts);
            HOST_REQUIRE(dev != nullptr);
            YkSourceFile lf{"Lib.yk", lib.data(), lib.size()};
            YkDevModuleSpec spec{};
            spec.module_name = "lib";
            spec.memory_files = &lf;
            spec.memory_file_count = 1u;
            HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
            YkDevDepSpec dep{"lib", 0};
            YkSourceFile initial{"zz.yk", v1.data(), v1.size()};
            spec.module_name = "zz";
            spec.memory_files = &initial;
            spec.deps = &dep;
            spec.dep_count = 1u;
            HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
            HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
            const YkDevEvent* ev = nullptr;
            auto update = [&](const std::string& src) {
                YkSourceFile file{"zz.yk", src.data(), src.size()};
                HOST_EXPECT(yk_dev_set_module_sources(dev, "zz", &file, 1u) == YK_OK, "transitive imported relay set sources");
                return yk_dev_wait_and_poll(dev, 60000u, &ev);
            };
            HOST_EXPECT(update(v2) == YK_DEV_STATUS_APPLIED, "transitive imported relay dev unchanged");
            auto gen = yk_dev_generation(dev);
            HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
            HOST_EXPECT(update(v3) == YK_DEV_STATUS_RESTART_REQUIRED, "transitive imported relay dev rejected");
            HOST_EXPECT(ev && ev->message && std::string(ev->message).find("unproven") != std::string::npos, "transitive imported relay dev reason");
            HOST_EXPECT(yk_dev_generation(dev) == gen && hosttest::callInt(sp, "zz", "probe") == 2, "transitive imported relay dev preserved");
            yk_dev_session_destroy(dev);
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
        checkDirectAndThreeStep("transitive relay", iV1, iV2, p3, "", iRec);
        auto observeRun = [&](std::string src) { return replaceAll(replaceAll(src, "held.run();", "val result=held.run();"), "if(o is Item) 2", "if(o is Item) result+2"); };
        expectAllowParity("transitive paired unchanged requirement", observeRun(p1), observeRun(replaceAll(p2, "return 0", "return 7")), 2, 9);
        auto inlineRelay = [&](const std::string& src) { return replaceAll(src, relay, "inline " + replaceAll(relay, "t.v=x", "val dest=t; dest.v=x")); };
        expectAllowParity("transitive inline discharged requirement", inlineRelay(observeRun(p1)), inlineRelay(observeRun(replaceAll(p2, "return 0", "return 7"))), 2, 9);
        expectRejectParity("transitive inline open requirement", "zz", inlineRelay(p1), inlineRelay(p3), inlineRelay(via(iRec, "relay<B,B>(b,c)")), "unproven", 2, 5);
        auto nestedRelay = [&](const std::string& src) { return replaceAll(inlineRelay(src), "relay<", "wrap<") + "internal inline fun <M:AnyRef,N:AnyRef> wrap(x:M,t:Cell<N>){ relay<M,N>(x,t) }\n"; };
        expectAllowParity("transitive nested inline discharged requirement", nestedRelay(observeRun(p1)), nestedRelay(observeRun(replaceAll(p2, "return 0", "return 7"))), 2, 9);
        expectRejectParity("transitive nested inline open requirement", "zz", nestedRelay(p1), nestedRelay(p3), nestedRelay(via(iRec, "relay<B,B>(b,c)")), "unproven", 2, 5);
        const std::string safeHelper = "internal fun <T:AnyRef> store(x:T,t:Cell<T>){ t.v=x }\n";
        expectAllowParity("transitive safe new helper", observeRun(iV1), observeRun(replaceAll(iV2, "c.v=b; return 0", "store(b,c); return 7") + safeHelper), 2, 9);
        const std::string forward = "internal fun <Y:AnyRef,X:AnyRef> forward(t:Cell<Y>,x:X){ relay(x,t) }\n";
        auto chain = [&](std::string src, bool bad) { return replaceAll(src, "c.v=b;", bad ? "forward<B,A>(c,a);" : "forward<B,B>(c,b);") + forward + relay; };
        expectRejectParity("transitive inferred swapped relay", "zz", chain(iV1, false), chain(iV2, true), chain(iRec, false), "unproven", 2, 5);
        const auto inner = replaceAll(iV2, "c.v=b;", "transfer<A,B>(a,b,c);") + "internal fun <X:AnyRef,Y:AnyRef> transfer(x:X,y:Y,t:Cell<Y>){ t.v=y }\n";
        expectRejectParity("transitive unchanged outer", "zz", inner, replaceAll(inner, "t.v=y", "t.v=x"), replaceAll(inner, "if(o is Item) 2", "if(o is Item) 5"), "unproven", 2, 5);
        auto callback = [&](std::string src, bool bad) { return via(src, bad ? "val f={ relay<A,B>(a,c); 0 }; f()" : "val f={ relay<B,B>(b,c); 0 }; f()"); };
        // 保持捕获集合与签名不变，防止先被闭包身份判据挡住
        auto captureBoth = [&](std::string src) { return replaceAll(src, "val f={ ", "val f={ val u:AnyRef=a; val w:AnyRef=b; "); };
        expectRejectParity("transitive indirect relay", "zz", captureBoth(callback(iV1, false)), captureBoth(callback(iV2, true)), captureBoth(callback(iRec, false)), "unproven", 2, 5);
        checkDirectAndThreeStep("transitive extra", iV1, iV2, replaceAll(iV2, "c.v=b;", "val f={ c.v=a; 0 }; f();"), "", iRec);

        // 正例：冷装 v3 后只改无关函数（Worker.run 未改），应放行
        {
            const std::string u1 = replaceAll(iV3, "public fun probe():Int", "internal fun probeInner():Int") + "public fun tag(): Int = 10\npublic fun probe(): Int = probeInner() + tag()\n";
            const std::string u2 = replaceAll(iV3, "public fun probe():Int", "internal fun probeInner():Int") + "public fun tag(): Int = 20\npublic fun probe(): Int = probeInner() + tag()\n";
            expectAllowParity("shared body interface cold v3 unrelated edit", u1, u2, 12, 22);
        }

        // 正例：普通共享泛型类安全改体，确认旧接口对象执行新逻辑
        const std::string iSafeV1 = replaceAll(iV1, "held.run(); val o:AnyRef=read(); return if(o is String) 99 else if(o is Item) 2 else 0", "val r=held.run(); val o:AnyRef=read(); return if(o is String) 99 else if(o is Item) r else 0");
        const std::string iSafeV2 = replaceAll(iSafeV1, "return 0", "return 9");
        expectAllowParity("shared body interface safe body update runs new logic", iSafeV1, iSafeV2, 0, 9);
    }

    // 3. 代表性间接流向与结构边界（返回流向、泛型辅助调用、泛型接口调用、闭包传参、局部函数、inline 展开、相同/子接口上界、具体上界逆流、容器不变性、可空性、实例换序）
    {
        // 3a. 返回流向：fun <A: AnyRef, B: AnyRef> pick(a: A, b: B): B = b -> = a（经旧闭包间接调）
        const std::string retV1 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                  "internal fun <A: AnyRef, B: AnyRef> retB(a: A, b: B): B = b\n"
                                  "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int = { val u: AnyRef = a; val w: AnyRef = b; c.v = retB<A, B>(a, b); 2 }\n"
                                  "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(\"x\", Item(1), cell)\n"
                                  "internal fun read(): Item = cell.v\n"
                                  "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string retV2 = replaceAll(retV1, "make<String, Item>(\"x\", Item(1), cell)", "make<Item, Item>(Item(7), Item(1), cell)");
        const std::string retV3 = replaceAll(retV2, "internal fun <A: AnyRef, B: AnyRef> retB(a: A, b: B): B = b", "internal fun <A: AnyRef, B: AnyRef> retB(a: A, b: B): B = a");
        const std::string retRec = replaceAll(retV2, "c.v = retB<A, B>(a, b); 2", "c.v = retB<A, B>(a, b); 5");
        expectRejectParity("shared body return flow", "zz", retV1, retV3, retRec, "unproven", 2, 5);

        // 3b. 泛型函数传参流向（隐式推断 put(c, a) 与显式 put<B>(c, a)）
        const std::string argV1 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                  "internal fun <T: AnyRef> put(c: Cell<T>, v: T) { c.v = v }\n"
                                  "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int = { val u: AnyRef = a; val w: AnyRef = b; put(c, b); 2 }\n"
                                  "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(\"x\", Item(1), cell)\n"
                                  "internal fun read(): Item = cell.v\n"
                                  "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string argV2 = replaceAll(argV1, "make<String, Item>(\"x\", Item(1), cell)", "make<Item, Item>(Item(7), Item(1), cell)");
        const std::string argV3Inf = replaceAll(argV2, "put(c, b);", "put(c, a);");
        const std::string argV3Exp = replaceAll(argV2, "put(c, b);", "put<B>(c, a);");
        const std::string argRec = replaceAll(argV2, "put(c, b); 2", "put(c, b); 5");
        expectRejectParity("shared body generic call inferred arg flow", "zz", argV1, argV3Inf, argRec, "unproven", 2, 5);
        expectRejectParity("shared body generic call explicit arg flow", "zz", argV1, argV3Exp, argRec, "unproven", 2, 5);

        // 3c. 泛型接口调用流向：Sink<B>.put(a)
        const std::string ifaceCallV1 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal interface Sink<T> { internal fun put(x: T) }\n"
                                        "internal class CellSink<T>(internal var v: T) : Sink<T> { internal override fun put(x: T) { v = x } }\n"
                                        "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, s: Sink<B>): () -> Int = { val u: AnyRef = a; val w: AnyRef = b; s.put(b); 2 }\n"
                                        "internal val sink = CellSink<Item>(Item(1))\ninternal val held = make<String, Item>(\"x\", Item(1), sink)\n"
                                        "internal fun read(): Item = sink.v\n"
                                        "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string ifaceCallV2 = replaceAll(ifaceCallV1, "make<String, Item>(\"x\", Item(1), sink)", "make<Item, Item>(Item(7), Item(1), sink)");
        const std::string ifaceCallV3 = replaceAll(ifaceCallV2, "s.put(b);", "s.put(a);");
        const std::string ifaceCallRec = replaceAll(ifaceCallV2, "s.put(b); 2", "s.put(b); 5");
        expectRejectParity("shared body generic interface call arg flow", "zz", ifaceCallV1, ifaceCallV3, ifaceCallRec, "unproven", 2, 5);

        // 3d. 局部函数、匿名对象方法与内联展开（inline fun pickY、run { c.v = a }、local fun、object : Job）
        const std::string inlV1 =
            "namespace zz\ninternal interface Job { internal fun run(): Int }\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
            "internal inline fun <X: AnyRef, Y: AnyRef> pickY(x: X, y: Y): Y = y\n"
            "internal class Worker<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B, internal val c: Cell<B>) : Job { internal override fun run(): Int { val u: AnyRef = a; val w: AnyRef = b; c.v = pickY(a, b); return 2 } }\n"
            "internal val cell = Cell<Item>(Item(1))\ninternal val held: Job = Worker<String, Item>(\"x\", Item(1), cell)\n"
            "internal fun read(): Item = cell.v\n"
            "public fun probe(): Int { val r = held.run(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string inlV2 = replaceAll(inlV1, "Worker<String, Item>(\"x\", Item(1), cell)", "Worker<Item, Item>(Item(7), Item(1), cell)");
        const std::string inlV3 = replaceAll(inlV2, "pickY(x: X, y: Y): Y = y", "pickY(x: X, y: Y): Y = x");
        const std::string inlRec = replaceAll(inlV2, "c.v = pickY(a, b); return 2", "c.v = pickY(a, b); return 5");
        expectRejectParity("shared body inline helper body flow", "zz", inlV1, inlV3, inlRec, "unproven", 2, 5);

        const std::string runV1 =
            "namespace zz\ninternal interface Job { internal fun exec(): Int }\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
            "internal class Worker<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B, internal val c: Cell<B>) : Job { internal override fun exec(): Int { val u: AnyRef = a; val w: AnyRef = b; run { c.v = b }; return 2 } }\n"
            "internal val cell = Cell<Item>(Item(1))\ninternal val held: Job = Worker<String, Item>(\"x\", Item(1), cell)\n"
            "internal fun read(): Item = cell.v\n"
            "public fun probe(): Int { val r = held.exec(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string runV2 = replaceAll(runV1, "Worker<String, Item>(\"x\", Item(1), cell)", "Worker<Item, Item>(Item(7), Item(1), cell)");
        const std::string runV3 = replaceAll(runV2, "c.v = b", "c.v = a");
        const std::string runRec = replaceAll(runV2, "run { c.v = b }; return 2", "run { c.v = b }; return 5");
        expectRejectParity("shared body inlined lambda body flow", "zz", runV1, runV3, runRec, "unproven", 2, 5);

        const std::string lfnV1 = "namespace zz\ninternal interface Job { internal fun run(): Int }\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                  "internal class Worker<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B, internal val c: Cell<B>) : Job { internal override fun run(): Int { fun step() { val u: AnyRef = a; val w: AnyRef = b; "
                                  "c.v = b }; step(); return 2 } }\n"
                                  "internal val cell = Cell<Item>(Item(1))\ninternal val held: Job = Worker<String, Item>(\"x\", Item(1), cell)\n"
                                  "internal fun read(): Item = cell.v\n"
                                  "public fun probe(): Int { val r = held.run(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string lfnV2 = replaceAll(lfnV1, "Worker<String, Item>(\"x\", Item(1), cell)", "Worker<Item, Item>(Item(7), Item(1), cell)");
        const std::string lfnV3 = replaceAll(lfnV2, "c.v = b", "c.v = a");
        const std::string lfnRec = replaceAll(lfnV2, "step(); return 2", "step(); return 5");
        expectRejectParity("shared body local func body flow", "zz", lfnV1, lfnV3, lfnRec, "unproven", 2, 5);

        const std::string anonV1 = "namespace zz\ninternal interface Job { internal fun run(): Int }\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                   "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): Job = object : Job { internal override fun run(): Int { val u: AnyRef = a; val w: AnyRef = b; c.v = b; return 2 } }\n"
                                   "internal val cell = Cell<Item>(Item(1))\ninternal val held: Job = make<String, Item>(\"x\", Item(1), cell)\n"
                                   "internal fun read(): Item = cell.v\n"
                                   "public fun probe(): Int { val r = held.run(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string anonV2 = replaceAll(anonV1, "make<String, Item>(\"x\", Item(1), cell)", "make<Item, Item>(Item(7), Item(1), cell)");
        const std::string anonV3 = replaceAll(anonV2, "c.v = b;", "c.v = a;");
        const std::string anonRec = replaceAll(anonV1, "public fun probe(): Int { val r = held.run();", "public fun probe(): Int { val r = held.run() + 3;");
        expectRejectParity("shared body anon object method body flow", "zz", anonV1, anonV3, anonRec, "cannot match or deleted anonymous object", 2, 5);

        // 3e. 相同/子接口上界：A : Sub, B : Base（合法上界流向 val x: Base = a 允许；c.v = a 拒绝）
        const std::string bndV1 = "namespace zz\ninternal interface Base { internal fun tag(): Int }\ninternal interface Sub : Base\n"
                                  "internal class ImplA : Sub { internal override fun tag(): Int = 1 }\n"
                                  "internal class ImplB : Base { internal override fun tag(): Int = 2 }\n"
                                  "internal class Cell<T>(internal var v: T)\n"
                                  "internal fun <A: Sub, B: Base> make(a: A, b: B, c: Cell<B>): () -> Int = { val u: Base = a; val w: Base = b; c.v = b; u.tag() + w.tag() }\n"
                                  "internal val cell = Cell<ImplB>(ImplB())\ninternal val held = make<ImplA, ImplB>(ImplA(), ImplB(), cell)\n"
                                  "internal fun read(): ImplB = cell.v\n"
                                  "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is ImplA) 99 else if (o is ImplB) r else 0 }\n";
        const std::string bndPosV2 = replaceAll(bndV1, "u.tag() + w.tag()", "u.tag() + w.tag() + 1");
        expectAllowParity("shared body legal upper bound flow A:Sub -> Base", bndV1, bndPosV2, 3, 4);

        const std::string bndBadV3 = replaceAll(replaceAll(bndV1, "make<ImplA, ImplB>(ImplA(), ImplB(), cell)", "make<ImplA, ImplA>(ImplA(), ImplA(), Cell<ImplA>(ImplA()))"), "c.v = b;", "c.v = a;");
        const std::string bndRec = replaceAll(bndV1, "u.tag() + w.tag()", "5");
        expectRejectParity("shared body sub/base bound A->B rejected", "zz", bndV1, bndBadV3, bndRec, "cannot delete", 3, 5);

        // 3f. 具体上界逆流（AnyRef -> A）与容器不变性（Cell<A> -> Cell<AnyRef>）
        const std::string revV1 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                  "internal fun <A: AnyRef> make(a: A, raw: AnyRef, c: Cell<A>): () -> Int = { val u: AnyRef = a; val w: AnyRef = raw; c.v = a; 2 }\n"
                                  "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<Item>(Item(1), \"boom\", cell)\n"
                                  "internal fun read(): Item = cell.v\n"
                                  "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string revV3 = replaceAll(replaceAll(revV1, "make<Item>(Item(1), \"boom\", cell)", "make<AnyRef>(Item(1), \"boom\", Cell<AnyRef>(Item(1)))"), "c.v = a;", "c.v = raw;");
        const std::string revRec = replaceAll(revV1, "c.v = a; 2", "c.v = a; 5");
        expectRejectParity("shared body AnyRef -> A reverse flow", "zz", revV1, revV3, revRec, "unproven", 2, 5);

        const std::string invV1 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                  "internal fun poison(x: Cell<AnyRef>) { x.v = \"boom\" }\n"
                                  "internal fun <A: AnyRef> make(a: A, c: Cell<A>): () -> Int = { val u: AnyRef = a; c.v = a; 2 }\n"
                                  "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<Item>(Item(1), cell)\n"
                                  "internal fun read(): Item = cell.v\n"
                                  "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string invV3 = replaceAll(replaceAll(invV1, "make<Item>(Item(1), cell)", "make<AnyRef>(Item(1), Cell<AnyRef>(Item(1)))"), "c.v = a;", "poison(c);");
        const std::string invRec = replaceAll(invV1, "c.v = a; 2", "c.v = a; 5");
        expectRejectParity("shared body Cell<A> -> Cell<AnyRef> invariance", "zz", invV1, invV3, invRec, "unproven", 2, 5);

        // 3g. 实例顺序不变性（<Item, Item> 与 <Other, Other> 互换实例化顺序，结论不变）
        const std::string ordV1 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Other(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                  "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int = { val u: AnyRef = a; val w: AnyRef = b; c.v = b; 2 }\n"
                                  "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(\"x\", Item(1), cell)\n"
                                  "internal fun read(): Item = cell.v\n"
                                  "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string ordV3A = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Other(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                   "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int = { val u: AnyRef = a; val w: AnyRef = b; c.v = a; 2 }\n"
                                   "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<Item, Item>(Item(7), Item(1), cell)\ninternal val h2 = make<Other, Other>(Other(1), Other(2), Cell<Other>(Other(3)))\n"
                                   "internal fun read(): Item = cell.v\n"
                                   "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string ordV3B = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Other(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                   "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int = { val u: AnyRef = a; val w: AnyRef = b; c.v = a; 2 }\n"
                                   "internal val cell = Cell<Item>(Item(1))\ninternal val h2 = make<Other, Other>(Other(1), Other(2), Cell<Other>(Other(3)))\ninternal val held = make<Item, Item>(Item(7), Item(1), cell)\n"
                                   "internal fun read(): Item = cell.v\n"
                                   "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string ordRec = replaceAll(ordV1, "c.v = b; 2", "c.v = b; 5");
        expectRejectParity("shared body inst order A", "zz", ordV1, ordV3A, ordRec, "unproven", 2, 5);
        expectRejectParity("shared body inst order B", "zz", ordV1, ordV3B, ordRec, "unproven", 2, 5);

        // 3h. 闭包参数流向（fn: (B) -> Unit，传 a）与无约束形参可空性（null -> Cell<A>.v）
        const std::string fnV1 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                 "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, fn: (B) -> Unit): () -> Int = { val u: AnyRef = a; val w: AnyRef = b; fn(b); 2 }\n"
                                 "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(\"x\", Item(1), { it -> cell.v = it })\n"
                                 "internal fun read(): Item = cell.v\n"
                                 "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string fnV3 = replaceAll(replaceAll(fnV1, "make<String, Item>(\"x\", Item(1),", "make<Item, Item>(Item(7), Item(1),"), "fn(b);", "fn(a);");
        const std::string fnRec = replaceAll(fnV1, "fn(b); 2", "fn(b); 5");
        expectRejectParity("shared body closure call arg flow", "zz", fnV1, fnV3, fnRec, "unproven", 2, 5);

        const std::string nullV1 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                   "internal fun <A> make(a: A, c: Cell<A>): () -> Int = { val u = a; c.v = a; 2 }\n"
                                   "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<Item>(Item(1), cell)\n"
                                   "public fun probe(): Int { val r = held(); val o: AnyRef = cell.v; return if (o is Item) r else 0 }\n";
        const std::string nullV3 = replaceAll(replaceAll(nullV1, "make<Item>(Item(1), cell)", "make<Item?>(Item(1), Cell<Item?>(Item(1)))"), "c.v = a;", "c.v = null;");
        const std::string nullRec = replaceAll(nullV1, "c.v = a; 2", "c.v = a; 5");
        expectRejectParity("shared body null into unconstrained erased T", "zz", nullV1, nullV3, nullRec, "cannot delete", 2, 5);

        const std::string nnV1 = "namespace zz\ninternal class Item(internal val id: Int)\n"
                                 "internal fun takeNonNull(x: AnyRef): Int = 2\n"
                                 "internal fun <A> make(a: A): () -> Int = { val u = a; 2 }\n"
                                 "internal val held = make<Item?>(null)\n"
                                 "public fun probe(): Int = held()\n";
        const std::string nnV3 = replaceAll(replaceAll(nnV1, "make<Item?>(null)", "make<Item>(Item(1))"), "val u = a; 2", "val u = a; takeNonNull(a)");
        const std::string nnRec = replaceAll(nnV1, "val u = a; 2", "val u = a; 5");
        expectRejectParity("shared body unconstrained T into non-null AnyRef", "zz", nnV1, nnV3, nnRec, "unproven", 2, 5);
    }

    // 4. 跨模块共享调用依赖（B8-2）：lib 导出共享泛型 make，app 经 v1 -> v2 -> GC -> v3 保留旧 String,Item 闭包，lib 改不安全体时直接 VM 与 ykdev 均拒绝，安全改体放行
    {
        const std::string libV1 = "namespace lib\n"
                                  "public class Cell<T>(public var v: T)\n"
                                  "public fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int = { val u: AnyRef = a; val w: AnyRef = b; c.v = b; 2 }\n";
        const std::string libSafeV2 = replaceAll(libV1, "c.v = b; 2", "c.v = b; 5");
        const std::string libBadV3 = "namespace lib\n"
                                     "public class Cell<T>(public var v: T)\n"
                                     "internal class LocalItem(internal val id: Int)\n"
                                     "public fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int = { val u: AnyRef = a; val w: AnyRef = b; c.v = a; 2 }\n"
                                     "internal val localProbe = make<LocalItem, LocalItem>(LocalItem(1), LocalItem(2), Cell<LocalItem>(LocalItem(3)))\n";
        const std::string appV1 = "namespace app\nimport lib.*\n"
                                  "internal class Item(internal val id: Int)\n"
                                  "internal val cell = Cell<Item>(Item(1))\n"
                                  "internal val held = make<String, Item>(\"x\", Item(1), cell)\n"
                                  "internal fun read(): Item = cell.v\n"
                                  "public fun probe(): Int { val r = held(); val o: AnyRef = read(); return if (o is String) 99 else if (o is Item) r else 0 }\n";
        const std::string appV2 = replaceAll(appV1, "make<String, Item>(\"x\", Item(1), cell)", "make<Item, Item>(Item(7), Item(1), cell)");

        // 4a. ykdev 路径：先允许 lib 安全改体（2 -> 5），再更新 app 到 <Item, Item> + GC，最后尝试把 lib 改为不安全体（必须拒绝，旧 held 仍得 5）
        {
            YkSpace* sp = hosttest::newVmSpace();
            YkDevSessionOptions opts{};
            opts.enable_file_watcher = 0;
            YkDevSession* dev = yk_dev_session_create(sp, &opts);
            HOST_REQUIRE(dev != nullptr);

            YkSourceFile libSf1{"Lib.yk", libV1.data(), libV1.size()};
            YkDevModuleSpec libSpec{};
            libSpec.module_name = "lib";
            libSpec.memory_files = &libSf1;
            libSpec.memory_file_count = 1u;
            HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &libSpec) == YK_OK);

            YkDevDepSpec dep{"lib", 0};
            YkSourceFile appSf1{"App.yk", appV1.data(), appV1.size()};
            YkDevModuleSpec appSpec{};
            appSpec.module_name = "app";
            appSpec.deps = &dep;
            appSpec.dep_count = 1u;
            appSpec.memory_files = &appSf1;
            appSpec.memory_file_count = 1u;
            HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &appSpec) == YK_OK);
            HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
            HOST_EXPECT(hosttest::callInt(sp, "app", "probe") == 2, "shared body xmod dev v1 == 2");

            // 安全改体：lib 2 -> 5，app 不需重编，旧闭包执行新逻辑
            YkSourceFile libSf2{"Lib.yk", libSafeV2.data(), libSafeV2.size()};
            HOST_REQUIRE(yk_dev_set_module_sources(dev, "lib", &libSf2, 1u) == YK_OK);
            const YkDevEvent* ev = nullptr;
            HOST_EXPECT(yk_dev_wait_and_poll(dev, 60000u, &ev) == YK_DEV_STATUS_APPLIED, "shared body xmod dev safe lib update");
            HOST_EXPECT(hosttest::callInt(sp, "app", "probe") == 5, "shared body xmod dev safe lib update == 5");

            // app 切到 <Item, Item> 并 GC
            YkSourceFile appSf2{"App.yk", appV2.data(), appV2.size()};
            HOST_REQUIRE(yk_dev_set_module_sources(dev, "app", &appSf2, 1u) == YK_OK);
            HOST_EXPECT(yk_dev_wait_and_poll(dev, 60000u, &ev) == YK_DEV_STATUS_APPLIED, "shared body xmod dev app v2 applied");
            HOST_EXPECT(hosttest::callInt(sp, "app", "probe") == 5, "shared body xmod dev app v2 == 5");
            HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
            uint64_t genBeforeBad = yk_dev_generation(dev);

            // lib 改为不安全体（仅含 <LocalItem, LocalItem> 与 app v2 的 <Item, Item> 均碰巧合法）-> 必须拒绝
            YkSourceFile libSf3{"Lib.yk", libBadV3.data(), libBadV3.size()};
            HOST_REQUIRE(yk_dev_set_module_sources(dev, "lib", &libSf3, 1u) == YK_OK);
            YkDevStatus badSt = yk_dev_wait_and_poll(dev, 60000u, &ev);
            std::string badMsg = (ev != nullptr && ev->message != nullptr) ? std::string(ev->message) : std::string();
            HOST_EXPECT(badSt == YK_DEV_STATUS_RESTART_REQUIRED, "shared body xmod dev bad lib rejected: " + badMsg);
            HOST_EXPECT(yk_dev_generation(dev) == genBeforeBad, "shared body xmod dev generation unchanged");
            HOST_EXPECT(hosttest::callInt(sp, "app", "probe") == 5, "shared body xmod dev old held intact == 5");

            yk_dev_session_destroy(dev);
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }

        // 4b. 直接 VM 路径：同批把 libBadV3 与 appV2 一起热替换进旧 (libV1, appV1) 空间 -> 必须拒绝
        {
            YkSpace* sp = hosttest::newVmSpace();
            auto libBc1 = hosttest::compileVm("lib", libV1);
            auto appBc1 = hosttest::compileVmWithDep("app", appV1, "lib", libV1);
            HOST_REQUIRE(yk_space_load_module(sp, libBc1.data(), libBc1.size(), nullptr, 0u) == YK_OK);
            HOST_REQUIRE(yk_space_load_module(sp, appBc1.data(), appBc1.size(), nullptr, 0u) == YK_OK);
            HOST_EXPECT(hosttest::callInt(sp, "app", "probe") == 2, "shared body xmod vm v1 == 2");

            auto libBc3 = hosttest::compileVm("lib", libBadV3);
            auto appBc2 = hosttest::compileVmWithDep("app", appV2, "lib", libBadV3);
            YkBytecodePatch patches[2] = {{libBc3.data(), libBc3.size()}, {appBc2.data(), appBc2.size()}};
            YkStatus st = yk_space_hot_replace_modules(sp, patches, 2u);
            HOST_EXPECT(st == YK_ERR_BAD_MODULE, "shared body xmod vm bad batch rejected: " + hosttest::lastError(sp));
            HOST_EXPECT(hosttest::lastError(sp).find("unproven") != std::string::npos, "shared body xmod vm reason contains unproven: " + hosttest::lastError(sp));
            HOST_EXPECT(hosttest::callInt(sp, "app", "probe") == 2, "shared body xmod vm old held intact == 2");
            HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        }
    }
}

} // namespace

int runHotSwapBMatrixTests() {
    int before = hosttest::failures();
    runPositiveMatrix();
    runNegativeMatrix();
    runAnonymousAndCaptureMatrix();
    runSharedGenericParamOriginMatrix();
    runCaptureAndBoundRefOriginMatrix();
    runSplitGenericInstanceRepMatrix();
    runStructuralCaptureIdentityMatrix();
    runInferredCaptureOriginMatrix();
    runReceiverOriginMatrix();
    runSharedGenericBodySafetyMatrix();
    int n = hosttest::failures() - before;
    std::cerr << "[hotswap-b] matrix failures: " << n << "\n";
    return n;
}
