#include "batch7_common.hpp"
#include "batch7r_tests.h"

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
 * - 分派拆分实例表示（rep-inst:）：同一泛型声明因重载导致推断字段类型不同的多实例合法共存，修改其一仍被拒绝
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
    B7_REQUIRE(yk_space_bind_native(sp, sym.c_str(), nativeTickInit, &sig) == YK_OK);
}

/* 在直接 VM 与 ykdev 两条路径上断言同一不兼容修改被静态拒绝且英文原因一致、候选零初始化、代数不变、后续合法编辑可恢复 */
void expectRejectParity(const std::string& label, const std::string& mod, const std::string& v1, const std::string& badV2, const std::string& recoverV3, const std::string& mustContain, int32_t expectedBefore, int32_t expectedRecovered,
                        bool gcBefore = false, bool bindAddedVal = false) {
    std::string tickDecl = "@Native(\"" + mod + ".tick_init\")\nfun tickInit(): Int\n";
    auto withHeader = [&](const std::string& body) {
        size_t nl = body.find('\n');
        if (body.rfind("namespace ", 0) == 0 && nl != std::string::npos) {
            return body.substr(0, nl + 1) + "\n" + tickDecl + "\n" + body.substr(nl + 1);
        }
        return tickDecl + "\n" + body;
    };
    std::string fullV1 = withHeader(v1);
    std::string badWithInit = withHeader(badV2) + "\nval shouldNeverRun = tickInit()\n";
    std::string recWithInit = withHeader(recoverV3);
    std::string vmReason;
    std::string devReason;

    // 1. 直接 VM 路径
    {
        YkSpace* sp = b7::newVmSpace();
        bindTickInit(sp, mod.c_str());
        if (bindAddedVal) {
            int32_t val = 77;
            B7_REQUIRE(yk_space_provide_val(sp, (mod + ".added_val").c_str(), "Int", &val, sizeof(val)) == YK_OK);
        }
        B7_REQUIRE(b7::loadVm(sp, mod, fullV1) == YK_OK);
        B7_EXPECT(b7::callInt(sp, mod.c_str(), "probe") == expectedBefore, label + " vm before");
        if (gcBefore) {
            B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
        }
        g_initHits = 0;
        YkStatus st = b7::hotReplace(sp, mod, badWithInit);
        vmReason = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_MODULE, label + " vm rejected: " + vmReason);
        B7_EXPECT(g_initHits == 0, label + " vm candidate init never ran");
        B7_EXPECT(vmReason.find(mustContain) != std::string::npos, label + " vm reason contains '" + mustContain + "': " + vmReason);
        B7_EXPECT(b7::callInt(sp, mod.c_str(), "probe") == expectedBefore, label + " vm old version intact");
        YkStatus rst = b7::hotReplace(sp, mod, recWithInit);
        B7_EXPECT(rst == YK_OK, label + " vm recovery: " + b7::lastError(sp));
        B7_EXPECT(b7::callInt(sp, mod.c_str(), "probe") == expectedRecovered, label + " vm recovered value");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }

    // 2. ykdev 会话路径
    {
        YkSpace* sp = b7::newVmSpace();
        bindTickInit(sp, mod.c_str());
        if (bindAddedVal) {
            int32_t val = 77;
            B7_REQUIRE(yk_space_provide_val(sp, (mod + ".added_val").c_str(), "Int", &val, sizeof(val)) == YK_OK);
        }
        YkDevSessionOptions opts{};
        opts.enable_file_watcher = 0;
        YkDevSession* dev = yk_dev_session_create(sp, &opts);
        B7_REQUIRE(dev != nullptr);
        YkSourceFile sf1{"Main.yk", fullV1.data(), fullV1.size()};
        YkDevModuleSpec spec{};
        spec.module_name = mod.c_str();
        spec.memory_files = &sf1;
        spec.memory_file_count = 1u;
        B7_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
        B7_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
        uint64_t g0 = yk_dev_generation(dev);
        B7_EXPECT(b7::callInt(sp, mod.c_str(), "probe") == expectedBefore, label + " dev before");
        if (gcBefore) {
            B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
        }
        g_initHits = 0;
        YkSourceFile sfBad{"Main.yk", badWithInit.data(), badWithInit.size()};
        B7_REQUIRE(yk_dev_set_module_sources(dev, mod.c_str(), &sfBad, 1u) == YK_OK);
        const YkDevEvent* ev = nullptr;
        YkDevStatus dst = yk_dev_wait_and_poll(dev, 60000u, &ev);
        devReason = (ev != nullptr && ev->message != nullptr) ? std::string(ev->message) : std::string();
        B7_EXPECT(dst == YK_DEV_STATUS_RESTART_REQUIRED, label + " dev rejected: " + devReason);
        B7_EXPECT(yk_dev_generation(dev) == g0, label + " dev generation unchanged");
        B7_EXPECT(g_initHits == 0, label + " dev candidate init never ran");
        B7_EXPECT(devReason.find(mustContain) != std::string::npos, label + " dev reason contains '" + mustContain + "': " + devReason);
        B7_EXPECT(b7::callInt(sp, mod.c_str(), "probe") == expectedBefore, label + " dev old version intact");

        YkSourceFile sfRec{"Main.yk", recWithInit.data(), recWithInit.size()};
        B7_REQUIRE(yk_dev_set_module_sources(dev, mod.c_str(), &sfRec, 1u) == YK_OK);
        YkDevStatus rst = yk_dev_wait_and_poll(dev, 60000u, &ev);
        B7_EXPECT(rst == YK_DEV_STATUS_APPLIED, label + " dev recovery: " + ((ev != nullptr && ev->message != nullptr) ? std::string(ev->message) : std::string()));
        B7_EXPECT(yk_dev_generation(dev) == g0 + 1u, label + " dev generation incremented");
        B7_EXPECT(b7::callInt(sp, mod.c_str(), "probe") == expectedRecovered, label + " dev recovered value");
        yk_dev_session_destroy(dev);
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }

    // 直接 VM 报错在共享理由外仅多出模块前缀，验证两者核心英文原因严格同源一致
    B7_EXPECT(!devReason.empty() && vmReason.find(devReason) != std::string::npos, label + " vm/dev reason parity: vm='" + vmReason + "' dev='" + devReason + "'");
}

void runPositiveMatrix() {
    std::string label = "B2 positive matrix";
    const std::string v1 = R"(namespace hsb_pos

class Box(val v: Int) {
    fun value(): Int = v + 1
}

fun helper(x: Int): Int = x * 2

var state: Int = 10

fun makeUnique(): () -> Int {
    val cap = 5
    return { cap + 1 }
}

fun makePair(): Int {
    val base = 3
    val f1: () -> Int = { base + 1 }
    val f2: () -> Int = { base + 2 }
    return f1() + f2()
}

val held = makeUnique()
val box = Box(4)

public fun probe(): Int = helper(box.value()) + held() + state + makePair()
public fun bumpState(delta: Int): Int {
    state = state + delta
    return state
}
)";
    const std::string v2 = R"(namespace hsb_pos

@Native("hsb_pos.extra_seed")
val EXTRA_SEED: Int

class AddedType(val k: Int) {
    fun get(): Int = k * 3
}

object ExtraObj {
    val base: Int = 100
}

class Box(val v: Int) {
    fun value(): Int {
        val unused = 99
        return v + 10 + unused - unused
    }
    fun nonVirtualExtra(): Int = v + 7
}

fun helper(x: Int): Int = x * 3
fun newHelper(x: Int): Int = x + 1

var state: Int = 999
val addedVal: Int = ExtraObj.base + EXTRA_SEED + AddedType(2).get()

fun makeUnique(): () -> Int {
    val cap = 5
    val extraLocal = 123
    val distinctLam: (Int) -> Int = { d: Int -> d + extraLocal }
    if (distinctLam(0) != 123) {
        panic("unexpected")
    }
    return { cap + 20 }
}

fun makePair(): Int {
    val base = 3
    val f1: () -> Int = { base + 1 }
    val f2: () -> Int = { base + 2 }
    return f1() + f2()
}

val held = makeUnique()
val box = Box(4)

public fun probe(): Int = helper(box.value()) + held() + state + makePair() + newHelper(0) + box.nonVirtualExtra()
public fun bumpState(delta: Int): Int {
    state = state + delta
    return state
}
public fun readAdded(): Int = addedVal
)";

    // 同时验证直接 VM 与 ykdev
    auto runOne = [&](bool viaDev) {
        YkSpace* sp = b7::newVmSpace();
        int32_t seed = 7;
        B7_REQUIRE(yk_space_provide_val(sp, "hsb_pos.extra_seed", "Int", &seed, sizeof(seed)) == YK_OK);
        YkDevSession* dev = nullptr;
        if (viaDev) {
            YkDevSessionOptions opts{};
            opts.enable_file_watcher = 0;
            dev = yk_dev_session_create(sp, &opts);
            B7_REQUIRE(dev != nullptr);
            YkSourceFile sf{"Main.yk", v1.data(), v1.size()};
            YkDevModuleSpec spec{};
            spec.module_name = "hsb_pos";
            spec.memory_files = &sf;
            spec.memory_file_count = 1u;
            B7_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
            B7_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
        } else {
            B7_REQUIRE(b7::loadVm(sp, "hsb_pos", v1) == YK_OK);
        }

        // 修改运行态 state: 10 -> 42
        const char* intT = "Int";
        const YkHostFuncSig bumpSig{0u, 1u, &intT, "Int"};
        int32_t d = 32;
        int32_t s = 0;
        B7_REQUIRE(yk_space_call(sp, "hsb_pos", "bumpState", &bumpSig, &d, &s) == YK_OK);
        B7_EXPECT(s == 42, label + " state bumped");
        // v1: helper(4+1)=10, held()=6, state=42, makePair()=(4+5)=9 => 67
        B7_EXPECT(b7::callInt(sp, "hsb_pos", "probe") == 67, label + " v1 probe");

        if (viaDev) {
            YkSourceFile sf2{"Main.yk", v2.data(), v2.size()};
            B7_REQUIRE(yk_dev_set_module_sources(dev, "hsb_pos", &sf2, 1u) == YK_OK);
            const YkDevEvent* ev = nullptr;
            YkDevStatus dst = yk_dev_wait_and_poll(dev, 60000u, &ev);
            B7_EXPECT(dst == YK_DEV_STATUS_APPLIED, label + " dev apply: " + ((ev != nullptr && ev->message != nullptr) ? std::string(ev->message) : std::string()));
            B7_EXPECT(yk_dev_generation(dev) == 2u, label + " dev gen 2");
        } else {
            YkStatus st = b7::hotReplace(sp, "hsb_pos", v2);
            B7_EXPECT(st == YK_OK, label + " vm apply: " + b7::lastError(sp));
        }

        // v2: helper(4+10)=42, held()=25, state=42(保留!), makePair()=9, newHelper(0)=1, nonVirtualExtra()=11 => 130
        B7_EXPECT(b7::callInt(sp, "hsb_pos", "probe") == 130, label + (viaDev ? " dev" : " vm") + " v2 probe keeps state and enters new bodies");
        B7_EXPECT(b7::callInt(sp, "hsb_pos", "readAdded") == 113, label + (viaDev ? " dev" : " vm") + " added singleton/native/type initialized");
        if (dev != nullptr) {
            yk_dev_session_destroy(dev);
        }
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    };
    runOne(false);
    runOne(true);
}

void runNegativeMatrix() {
    // 1. 删除未使用私有函数
    expectRejectParity("B3 delete private fn", "hsb_df", "namespace hsb_df\nprivate fun dead(): Int = 7\npublic fun probe(): Int = 1\n", "namespace hsb_df\npublic fun probe(): Int = 1\n",
                       "namespace hsb_df\nprivate fun dead(): Int = 8\npublic fun probe(): Int = 2\n", "function", 1, 2);

    // 2. 删除成员方法（0 存活对象且 GC 后）
    expectRejectParity("B3 delete member no live obj", "hsb_dm", "namespace hsb_dm\nclass Item(val v: Int) { fun m(): Int = v }\npublic fun probe(): Int = 1\n", "namespace hsb_dm\nclass Item(val v: Int)\npublic fun probe(): Int = 1\n",
                       "namespace hsb_dm\nclass Item(val v: Int) { fun m(): Int = v + 1 }\npublic fun probe(): Int = 2\n", "function", 1, 2, true);

    // 3. 删除未调用闭包 / Lambda
    expectRejectParity("B3 delete unused lambda", "hsb_dl", "namespace hsb_dl\nfun unused(): Int { val f: () -> Int = { 5 }; return f() }\npublic fun probe(): Int = 1\n",
                       "namespace hsb_dl\nfun unused(): Int = 5\npublic fun probe(): Int = 1\n", "namespace hsb_dl\nfun unused(): Int { val f: () -> Int = { 6 }; return f() }\npublic fun probe(): Int = 2\n",
                       "cannot match or deleted anonymous lambda", 1, 2, true);

    // 4. 删除局部函数
    expectRejectParity("B3 delete local fn", "hsb_dlf", "namespace hsb_dlf\npublic fun probe(): Int { fun loc(): Int = 3; return loc() }\n", "namespace hsb_dlf\npublic fun probe(): Int = 3\n",
                       "namespace hsb_dlf\npublic fun probe(): Int { fun loc(): Int = 4; return loc() }\n", "cannot match or deleted local function", 3, 4);

    // 5. 删除局部名义类型
    expectRejectParity("B3 delete local nominal", "hsb_dlt", "namespace hsb_dlt\npublic fun probe(): Int { class Loc(val v: Int); return Loc(3).v }\n", "namespace hsb_dlt\npublic fun probe(): Int = 3\n",
                       "namespace hsb_dlt\npublic fun probe(): Int { class Loc(val v: Int); return Loc(4).v }\n", "type", 3, 4);

    // 6. 删除匿名对象表达式
    expectRejectParity("B3 delete anon object", "hsb_dao", "namespace hsb_dao\ninterface G { fun v(): Int }\npublic fun probe(): Int { val o = object : G { override fun v(): Int = 3 }; return o.v() }\n",
                       "namespace hsb_dao\ninterface G { fun v(): Int }\npublic fun probe(): Int = 3\n",
                       "namespace hsb_dao\ninterface G { fun v(): Int }\npublic fun probe(): Int { val o = object : G { override fun v(): Int = 4 }; return o.v() }\n", "anonymous object expression", 3, 4);

    // 7. 删除顶层变量
    expectRejectParity("B3 delete global", "hsb_dg", "namespace hsb_dg\nvar dead: Int = 9\npublic fun probe(): Int = 1\n", "namespace hsb_dg\npublic fun probe(): Int = 1\n",
                       "namespace hsb_dg\nvar dead: Int = 9\npublic fun probe(): Int = 2\n", "cannot delete existing top-level variable", 1, 2);

    // 8. 删除未初始化单例
    expectRejectParity("B3 delete uninit singleton", "hsb_ds", "namespace hsb_ds\nobject NeverUsed { val v: Int = 5 }\npublic fun probe(): Int = 1\n", "namespace hsb_ds\npublic fun probe(): Int = 1\n",
                       "namespace hsb_ds\nobject NeverUsed { val v: Int = 6 }\npublic fun probe(): Int = 2\n", "cannot delete existing type", 1, 2, true);

    // 9. 改变顶层变量 val <-> var
    expectRejectParity("B3 global val to var", "hsb_gv", "namespace hsb_gv\nval g: Int = 5\npublic fun probe(): Int = g\n", "namespace hsb_gv\nvar g: Int = 5\npublic fun probe(): Int = g\n",
                       "namespace hsb_gv\nval g: Int = 5\npublic fun probe(): Int = g + 1\n", "incompatible type or kind change", 5, 6);

    // 10. 改变见证槽绑定（x is A -> x is B）
    expectRejectParity("B3 witness slot change", "hsb_ws", "namespace hsb_ws\nclass Tag(val n: Int)\nfun <A : AnyRef, B : AnyRef> check(x: AnyRef): Boolean = x is A\npublic fun probe(): Int = if (check<String, Tag>(\"a\")) 1 else 0\n",
                       "namespace hsb_ws\nclass Tag(val n: Int)\nfun <A : AnyRef, B : AnyRef> check(x: AnyRef): Boolean = x is B\npublic fun probe(): Int = if (check<String, Tag>(\"a\")) 1 else 0\n",
                       "namespace hsb_ws\nclass Tag(val n: Int)\nfun <A : AnyRef, B : AnyRef> check(x: AnyRef): Boolean = x is A\npublic fun probe(): Int = if (check<String, Tag>(\"a\")) 2 else 0\n", "signature", 1, 2);

    // 11. 改变接口集合
    expectRejectParity("B3 interface set change", "hsb_is", "namespace hsb_is\ninterface Ia { fun a(): Int }\nclass Impl : Ia { override fun a(): Int = 1 }\npublic fun probe(): Int = Impl().a()\n",
                       "namespace hsb_is\ninterface Ia { fun a(): Int }\ninterface Ib { fun b(): Int }\nclass Impl : Ia, Ib { override fun a(): Int = 1; override fun b(): Int = 2 }\npublic fun probe(): Int = Impl().a()\n",
                       "namespace hsb_is\ninterface Ia { fun a(): Int }\nclass Impl : Ia { override fun a(): Int = 2 }\npublic fun probe(): Int = Impl().a()\n", "layout", 1, 2);

    // 12. 改变接口槽位顺序
    expectRejectParity("B3 interface slot order", "hsb_io", "namespace hsb_io\ninterface Ia { fun a(): Int; fun b(): Int }\nclass Impl : Ia { override fun a(): Int = 1; override fun b(): Int = 2 }\npublic fun probe(): Int = Impl().a()\n",
                       "namespace hsb_io\ninterface Ia { fun b(): Int; fun a(): Int }\nclass Impl : Ia { override fun b(): Int = 2; override fun a(): Int = 1 }\npublic fun probe(): Int = Impl().a()\n",
                       "namespace hsb_io\ninterface Ia { fun a(): Int; fun b(): Int }\nclass Impl : Ia { override fun a(): Int = 3; override fun b(): Int = 2 }\npublic fun probe(): Int = Impl().a()\n",
                       "incompatible interface contract change", 1, 3);

    // 13. 泛型分派拆分改变（0 存活对象且 GC 后）
    expectRejectParity("B3 generic split change", "hsb_gs", "namespace hsb_gs\nfun tag(x: AnyRef): Int = 2\nclass Split<T : AnyRef>(val v: T) { fun run(): Int = tag(v) }\npublic fun probe(): Int = Split<String>(\"a\").run()\n",
                       "namespace hsb_gs\nfun tag(x: AnyRef): Int = 2\nfun tag(x: String): Int = 1\nclass Split<T : AnyRef>(val v: T) { fun run(): Int = tag(v) }\npublic fun probe(): Int = Split<String>(\"a\").run()\n",
                       "namespace hsb_gs\nfun tag(x: AnyRef): Int = 2\nclass Split<T : AnyRef>(val v: T) { fun run(): Int = tag(v) }\npublic fun probe(): Int = Split<String>(\"a\").run() + 1\n", "cannot delete existing type 'Split<*>'", 2,
                       3, true);
}

void runAnonymousAndCaptureMatrix() {
    // 枚举变体和具体类型见证都参与判定，即使两个闭包的值类型与调用目标相同
    auto checkSwap = [](const std::string& label, const std::string& declarations, const std::string& a, const std::string& b) {
        auto source = [&](const std::string& first, const std::string& second) {
            return "namespace hsb_test\n" + declarations + "\nfun mk(): () -> Int {\n    val f: () -> Int = { " + first + " }\n    val g: () -> Int = { " + second + " }\n    return f\n}\nval held = mk()\npublic fun probe(): Int = held()";
        };
        expectRejectParity(label, "hsb_test", source(a, b) + "\n", source(b, a) + "\n", source(a, b) + " + 10\n", "ambiguous", 1, 11);
    };
    const std::string colors = "enum Color { Red, Green }\nval c = Color.Red";
    checkSwap("B4 enum test", colors, "if (c is Red) 1 else 2", "if (c is Green) 1 else 2");
    checkSwap("B4 enum when", colors, "when (c) { is Red -> 1; else -> 2 }", "when (c) { is Green -> 1; else -> 2 }");
    checkSwap("B4 witness", "class Item(val id: Int)\nfun <T: AnyRef> check(o: AnyRef): Int = if (o is T) 1 else 2", "check<String>(\"x\")", "check<Item>(\"x\")");

    // 同签名同捕获的闭包只在写操作上不同，互换后不能让旧回调执行相反操作
    for (bool incDec : {false, true}) {
        auto source = [incDec](bool swapped) {
            std::string plus = incDec ? "n++" : "n += 1";
            std::string minus = incDec ? "n--" : "n -= 1";
            std::string src = "namespace hsb_op\nfun mk(): () -> Int {\n";
            src += "    val f: () -> Int = { var n = 4; " + (swapped ? minus : plus) + "; n }\n";
            src += "    val g: () -> Int = { var n = 4; " + (swapped ? plus : minus) + "; n }\n";
            return src + "    return f\n}\nval held = mk()\npublic fun probe(): Int = held()";
        };
        expectRejectParity(incDec ? "B4 reorder inc/dec" : "B4 reorder compound assignments", "hsb_op", source(false) + "\n", source(true) + "\n", source(false) + " + 10\n", "ambiguous", 5, 15);
    }

    // 初始化器创建闭包时只引用后声明的顶层变量，实际读取发生在模块就绪之后
    {
        const std::string head = "namespace hsb_forward\nfun take(f: () -> Int, g: () -> Int): () -> Int = f\n";
        const std::string tail = "val x: Int = 1\nval y: Int = 2\npublic fun probe(): Int = held()";
        const std::string original = head + "val held = take({ x }, { y })\n" + tail;
        const std::string swapped = head + "val held = take({ y }, { x })\n" + tail;
        expectRejectParity("B4 reorder forward global reads", "hsb_forward", original + "\n", swapped + "\n", original + " + 10\n", "ambiguous", 1, 11, true);
    }

    // 1. 同签名同捕获 Lambda 前置插入新 Lambda -> 歧义拒绝
    expectRejectParity("B4 insert before same-sig lambda", "hsb_li", "namespace hsb_li\nfun mk(): Int { val c = 1; val f: () -> Int = { c + 1 }; return f() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_li\nfun mk(): Int { val c = 1; val g: () -> Int = { c + 99 }; val f: () -> Int = { c + 1 }; return g() + f() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_li\nfun mk(): Int { val c = 1; val f: () -> Int = { c + 2 }; return f() }\npublic fun probe(): Int = mk()\n", "ambiguous", 2, 3);

    // 2. 两个同签名同捕获 Lambda 重排 -> 歧义拒绝
    expectRejectParity("B4 reorder same-sig lambdas", "hsb_lr", "namespace hsb_lr\nfun mk(): Int { val c = 1; val f1: () -> Int = { c + 1 }; val f2: () -> Int = { c + 2 }; return f1() * 10 + f2() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_lr\nfun mk(): Int { val c = 1; val f1: () -> Int = { c + 2 }; val f2: () -> Int = { c + 1 }; return f1() * 10 + f2() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_lr\nfun mk(): Int { val c = 1; val f1: () -> Int = { c + 1 }; val f2: () -> Int = { c + 2 }; return f1() * 10 + f2() }\npublic fun probe(): Int = mk() + 1\n", "ambiguous", 23, 24);

    // 3. 删除一对中的一个 Lambda -> 拒绝
    expectRejectParity("B4 delete one lambda", "hsb_ld", "namespace hsb_ld\nfun mk(): Int { val c = 1; val f1: () -> Int = { c + 1 }; val f2: () -> Int = { c + 2 }; return f1() + f2() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_ld\nfun mk(): Int { val c = 1; val f1: () -> Int = { c + 1 }; return f1() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_ld\nfun mk(): Int { val c = 1; val f1: () -> Int = { c + 1 }; val f2: () -> Int = { c + 2 }; return f1() + f2() }\npublic fun probe(): Int = mk() + 1\n", "ambiguous", 5, 6);

    // 4. 捕获来源改变但类型和大小相同（a: Int -> b: Int）
    expectRejectParity("B4 capture source change", "hsb_cs", "namespace hsb_cs\nfun mk(): Int { val a = 1; val b = 2; val f: () -> Int = { a }; return f() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_cs\nfun mk(): Int { val a = 1; val b = 2; val f: () -> Int = { b }; return f() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_cs\nfun mk(): Int { val a = 1; val b = 2; val f: () -> Int = { a + 10 }; return f() }\npublic fun probe(): Int = mk()\n", "cannot match or deleted anonymous lambda", 1, 11);

    // 5. 同名变量遮蔽改变（shadowRank 0 -> 1）
    expectRejectParity("B4 shadowRank change", "hsb_sr", "namespace hsb_sr\nfun mk(): Int { val x = 1; val f: () -> Int = { x }; return f() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_sr\nfun mk(): Int { val x = 1; val r = { val x = 2; val f: () -> Int = { x }; f() }(); return r + x }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_sr\nfun mk(): Int { val x = 1; val f: () -> Int = { x + 5 }; return f() }\npublic fun probe(): Int = mk()\n", "cannot match or deleted anonymous lambda", 1, 6);

    // 6. val 捕获与 varbox (var) 捕获改变
    expectRejectParity("B4 val to varbox capture", "hsb_vb", "namespace hsb_vb\nfun mk(): Int { val x = 1; val f: () -> Int = { x }; return f() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_vb\nfun mk(): Int { var x = 1; x = 2; val f: () -> Int = { x }; return f() }\npublic fun probe(): Int = mk()\n",
                       "namespace hsb_vb\nfun mk(): Int { val x = 1; val f: () -> Int = { x + 4 }; return f() }\npublic fun probe(): Int = mk()\n", "cannot match or deleted anonymous lambda", 1, 5);

    // 7. 嵌套 Lambda（外层改体允许；内层捕获改变拒绝）
    {
        std::string label = "B4 nested lambda";
        const std::string v1 = "namespace hsb_nl\nfun mk(): () -> Int { val a = 2; val b = 3; return { val g: () -> Int = { a + 1 }; g() + 10 } }\nval h = mk()\npublic fun probe(): Int = h()\n";
        const std::string v2Ok = "namespace hsb_nl\nfun mk(): () -> Int { val a = 2; val b = 3; return { val g: () -> Int = { a + 5 }; g() + 20 } }\nval h = mk()\npublic fun probe(): Int = h()\n";
        YkSpace* sp = b7::newVmSpace();
        B7_REQUIRE(b7::loadVm(sp, "hsb_nl", v1) == YK_OK);
        B7_EXPECT(b7::callInt(sp, "hsb_nl", "probe") == 13, label + " before");
        B7_EXPECT(b7::hotReplace(sp, "hsb_nl", v2Ok) == YK_OK, label + " unique body edit ok: " + b7::lastError(sp));
        B7_EXPECT(b7::callInt(sp, "hsb_nl", "probe") == 27, label + " after");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);

        expectRejectParity("B4 nested capture change", "hsb_nc", "namespace hsb_nc\nfun mk(): () -> Int { val a = 2; val b = 3; return { val g: () -> Int = { a + 1 }; g() } }\nval h = mk()\npublic fun probe(): Int = h()\n",
                           "namespace hsb_nc\nfun mk(): () -> Int { val a = 2; val b = 3; return { val g: () -> Int = { b + 1 }; g() } }\nval h = mk()\npublic fun probe(): Int = h()\n",
                           "namespace hsb_nc\nfun mk(): () -> Int { val a = 2; val b = 3; return { val g: () -> Int = { a + 8 }; g() } }\nval h = mk()\npublic fun probe(): Int = h()\n", "cannot match or deleted anonymous lambda", 3, 10);
    }

    // 8. SAM Lambda（唯一改体允许；前置插入同签名 SAM 拒绝）
    {
        std::string label = "B4 sam lambda";
        const std::string v1 = "namespace hsb_sam\nfun interface Adder { fun add(x: Int): Int }\nfun use(a: Adder, v: Int): Int = a.add(v)\nfun mk(): Int { val c = 5; return use({ x: Int -> x + c }, 2) }\npublic fun probe(): Int = mk()\n";
        const std::string v2Ok =
            "namespace hsb_sam\nfun interface Adder { fun add(x: Int): Int }\nfun use(a: Adder, v: Int): Int = a.add(v)\nfun mk(): Int { val c = 5; return use({ x: Int -> x * 2 + c }, 2) }\npublic fun probe(): Int = mk()\n";
        YkSpace* sp = b7::newVmSpace();
        B7_REQUIRE(b7::loadVm(sp, "hsb_sam", v1) == YK_OK);
        B7_EXPECT(b7::callInt(sp, "hsb_sam", "probe") == 7, label + " before");
        B7_EXPECT(b7::hotReplace(sp, "hsb_sam", v2Ok) == YK_OK, label + " unique edit ok: " + b7::lastError(sp));
        B7_EXPECT(b7::callInt(sp, "hsb_sam", "probe") == 9, label + " after");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);

        expectRejectParity("B4 sam insert before", "hsb_si",
                           "namespace hsb_si\nfun interface Adder { fun add(x: Int): Int }\nfun use(a: Adder, v: Int): Int = a.add(v)\nfun mk(): Int { val c = 5; return use({ x: Int -> x + c }, 2) }\npublic fun probe(): Int = mk()\n",
                           "namespace hsb_si\nfun interface Adder { fun add(x: Int): Int }\nfun use(a: Adder, v: Int): Int = a.add(v)\nfun mk(): Int { val c = 5; return use({ x: Int -> x + c + 1 }, 1) + use({ x: Int -> x + c }, 2) "
                           "}\npublic fun probe(): Int = mk()\n",
                           "namespace hsb_si\nfun interface Adder { fun add(x: Int): Int }\nfun use(a: Adder, v: Int): Int = a.add(v)\nfun mk(): Int { val c = 5; return use({ x: Int -> x + c + 3 }, 2) }\npublic fun probe(): Int = mk()\n",
                           "ambiguous", 7, 10);
    }

    // 9. 对象表达式（唯一改体允许；重排同签名同捕获对象表达式拒绝）
    {
        std::string label = "B4 object expression";
        const std::string v1 = "namespace hsb_obj\ninterface G { fun v(): Int }\nfun mk(): G { val c = 3; return object : G { override fun v(): Int = c + 1 } }\nval h = mk()\npublic fun probe(): Int = h.v()\n";
        const std::string v2Ok = "namespace hsb_obj\ninterface G { fun v(): Int }\nfun mk(): G { val c = 3; return object : G { override fun v(): Int = c + 10 } }\nval h = mk()\npublic fun probe(): Int = h.v()\n";
        YkSpace* sp = b7::newVmSpace();
        B7_REQUIRE(b7::loadVm(sp, "hsb_obj", v1) == YK_OK);
        B7_EXPECT(b7::callInt(sp, "hsb_obj", "probe") == 4, label + " before");
        B7_EXPECT(b7::hotReplace(sp, "hsb_obj", v2Ok) == YK_OK, label + " unique edit ok: " + b7::lastError(sp));
        B7_EXPECT(b7::callInt(sp, "hsb_obj", "probe") == 13, label + " after");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);

        expectRejectParity("B4 reorder object exprs", "hsb_or",
                           "namespace hsb_or\ninterface G { fun v(): Int }\nfun mk(): Int { val c = 1; val a = object : G { override fun v(): Int = c + 1 }; val b = object : G { override fun v(): Int = c + 2 }; return a.v() * 10 + b.v() "
                           "}\npublic fun probe(): Int = mk()\n",
                           "namespace hsb_or\ninterface G { fun v(): Int }\nfun mk(): Int { val c = 1; val a = object : G { override fun v(): Int = c + 2 }; val b = object : G { override fun v(): Int = c + 1 }; return a.v() * 10 + b.v() "
                           "}\npublic fun probe(): Int = mk()\n",
                           "namespace hsb_or\ninterface G { fun v(): Int }\nfun mk(): Int { val c = 1; val a = object : G { override fun v(): Int = c + 1 }; val b = object : G { override fun v(): Int = c + 2 }; return a.v() * 10 + b.v() "
                           "}\npublic fun probe(): Int = mk() + 1\n",
                           "ambiguous", 23, 24);
    }
}

/* rep-inst: 同一泛型声明因重载导致推断字段类型不同的拆分实例在同空间共存，篡改其中某个实例的推断字段类型仍被拒绝 */
void runSplitGenericInstanceRepMatrix() {
    std::string label = "V01 rep-inst split coexistence";
    const std::string v1 = R"(namespace hsb_ri

class Item(val id: Int)

fun pick(x: String): String = x
fun pick(x: AnyRef): Item = Item(9)

class Split<T : AnyRef>(val v: T) {
    val chosen = pick(v)
    fun kind(): Int = if (chosen is String) 1 else 2
}

val sStr = Split<String>("ok")
val sItem = Split<Item>(Item(1))

public fun probe(): Int = sStr.kind() * 10 + sItem.kind()
)";
    const std::string v2Bad = R"(namespace hsb_ri

class Item(val id: Int)

fun pick(x: String): Item = Item(7)
fun pick(x: AnyRef): Item = Item(9)

class Split<T : AnyRef>(val v: T) {
    val chosen = pick(v)
    fun kind(): Int = if (chosen is String) 1 else 2
}

val sStr = Split<String>("ok")
val sItem = Split<Item>(Item(1))

public fun probe(): Int = sStr.kind() * 10 + sItem.kind()
)";
    const std::string v2Recover = R"(namespace hsb_ri

class Item(val id: Int)

fun pick(x: String): String = x
fun pick(x: AnyRef): Item = Item(9)

class Split<T : AnyRef>(val v: T) {
    val chosen = pick(v)
    fun kind(): Int = if (chosen is String) 3 else 4
}

val sStr = Split<String>("ok")
val sItem = Split<Item>(Item(1))

public fun probe(): Int = sStr.kind() * 10 + sItem.kind()
)";
    YkSpace* sp = b7::newVmSpace();
    B7_REQUIRE(b7::loadVm(sp, "hsb_ri", v1) == YK_OK);
    B7_EXPECT(b7::callInt(sp, "hsb_ri", "probe") == 12, label + " Split<String> and Split<Item> coexist");
    YkStatus badSt = b7::hotReplace(sp, "hsb_ri", v2Bad);
    B7_EXPECT(badSt == YK_ERR_BAD_MODULE, label + " incompatible inferred field on Split<String> rejected: " + b7::lastError(sp));
    B7_EXPECT(b7::callInt(sp, "hsb_ri", "probe") == 12, label + " old instances intact");
    YkStatus recSt = b7::hotReplace(sp, "hsb_ri", v2Recover);
    B7_EXPECT(recSt == YK_OK, label + " compatible body edit allowed: " + b7::lastError(sp));
    B7_EXPECT(b7::callInt(sp, "hsb_ri", "probe") == 34, label + " updated bodies active");
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

} // namespace

int runHotSwapBMatrixTests() {
    int before = b7::failures();
    runPositiveMatrix();
    runNegativeMatrix();
    runAnonymousAndCaptureMatrix();
    runSplitGenericInstanceRepMatrix();
    int n = b7::failures() - before;
    std::cerr << "[hotswap-b] matrix failures: " << n << "\n";
    return n;
}
