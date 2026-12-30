#include "module_support.hpp"

YK_TEST(generic_specialization_keeps_internal_visibility) {
    const std::string api = R"(
namespace library

public class Cell<T> {
    @PublishedApi
    internal val value: T

    @PublishedApi
    internal constructor(item: T) { value = item }

    @PublishedApi
    internal fun read(): T = value
}

public fun <T> through(item: T): T = Cell<T>(item).read()
public inline fun first(): Int = Cell<Int>(1).value
)";
    auto check = [&](const std::string& source, const std::string& expected = {}) {
        DiagnosticEngine diag("App.yk");
        checkWithStd("app", "App.yk", {{"library", "Library.yk", true, true, api}, {"app", "App.yk", false, true, "import library.*\n" + source}}, diag);
        if (expected.empty()) {
            if (diag.hasErrors())
                throw test::TestFailure(diag.items().front().message);
        } else {
            YK_ASSERT_TRUE(diag.hasErrors());
            YK_ASSERT_CONTAINS(diag.items().front().message, expected);
        }
    };
    check("internal fun main(): Int = through(first()) + through(\"a\").length");
    check("public inline fun create(): Cell<Int> = Cell<Int>(1)", "internal constructor");
    check("internal fun read(x: Cell<Int>): Int = x.read()", "internal method");
    check("public inline fun read(x: Cell<Int>): Int = x.value", "internal property");
    check("public fun <T> read(x: Cell<T>): T = x.value\ninternal fun use(x: Cell<Int>): Int = read(x)", "internal property");
}

YK_TEST(cross_module_multihop_witness_sharing_and_cast_messages) {
    const std::string libaSrc = R"(
namespace liba

public interface Greeter {
    public fun greet(): String
}

public class Person(public val name: String) : Greeter {
    public override fun greet(): String = name
}

public class Other

public fun <T> isInst(x: AnyRef?): Boolean = x is T
public fun <T> isNotInst(x: AnyRef?): Boolean = x !is T
public fun <T> castInst(x: AnyRef?): T = x as T
public fun <T> tryCastInst(x: AnyRef?): T? = x as? T
public fun <T> whenInst(x: AnyRef?): Int = when (x) {
    is T -> 11
    else -> 22
}
public fun <T> checkSiteNullable(x: AnyRef?): Boolean = x is T?
public fun <T> castSiteNullable(x: AnyRef?): T? = x as T?
public fun <T> checkOnFinal(p: Person): Boolean = p is T
public fun <T> isListInst(xs: List<String>): Boolean = xs is T
public fun <T> castListInst(xs: List<String>): T = xs as T

public class Holder {
    public fun <U> matchMethod(x: AnyRef?): Boolean = x is U
    public fun <U> castMethod(x: AnyRef?): U = x as U
}

public class SharedBox<T>(public val item: T) {
    public fun <U> matchWithBox(x: AnyRef?): Boolean = x is U
}

public class SpecClassBox<T>(public val item: AnyRef?) {
    public fun checkClassParam(): Boolean = item is T
}
)";

    const std::string libbSrc = R"(
namespace libb
import liba.*

public fun <T> hopCheck(x: AnyRef?): Boolean = isInst<T>(x)
public fun <T> hopForwardNullable(x: AnyRef?): Boolean = isInst<T?>(x)
public fun <T> hopCastNullable(x: AnyRef?): T? = castInst<T?>(x)
)";

    const std::string appSrc = R"(
import liba.*
import libb.*

internal fun main(): Int {
    var score = 0
    if (hopCheck<String>("abc")) score += 1
    if (!hopCheck<String>(null)) score += 1
    if (hopCheck<String?>(null)) score += 1
    if (hopForwardNullable<String>(null)) score += 1
    if (hopForwardNullable<String?>(null)) score += 1
    if (hopCastNullable<String?>(null) == null) score += 1
    if (hopCastNullable<String>("ok") == "ok") score += 1
    if (isNotInst<String>(Other())) score += 1
    if (tryCastInst<Greeter>(Person("ada"))?.greet() == "ada") score += 1
    if (tryCastInst<Greeter>(Other()) == null) score += 1
    if (whenInst<Greeter>(Person("grace")) == 11) score += 1
    if (whenInst<Greeter>(Other()) == 22) score += 1
    if (checkSiteNullable<Person>(null)) score += 1
    if (castSiteNullable<Person>(null) == null) score += 1
    if (!checkOnFinal<Other>(Person("x"))) score += 1
    if (checkOnFinal<Greeter>(Person("x"))) score += 1

    val h = Holder()
    if (h.matchMethod<Greeter>(Person("m")) && h.castMethod<String>("hm") == "hm") score += 1
    val sb = SharedBox<String>("box")
    if (sb.matchWithBox<Person>(Person("sb"))) score += 1

    val cb1 = SpecClassBox<String>("str")
    val cb2 = SpecClassBox<Person>("str")
    if (cb1.checkClassParam() && !cb2.checkClassParam()) score += 1

    val listRef: List<String> = arrayListOf("u", "v", "w")
    if (isListInst<ArrayList<String>>(listRef) && castListInst<ArrayList<String>>(listRef).size == 3) score += 1

    return score
}
)";

    // 1. 核对三模块 HIR 实例归属与见证槽数量：liba 与 libb 仅各导出 1 份共享实现，app 中 0 份引用克隆
    {
        DiagnosticEngine diagA("LibA.yk");
        auto modA = checkWithStd("liba", "LibA.yk", {{"liba", "LibA.yk", false, true, libaSrc}}, diagA);
        if (diagA.hasErrors()) {
            throw test::TestFailure(diagA.items().front().message);
        }
        for (const char* fnName : {"isInst", "isNotInst", "castInst", "tryCastInst", "whenInst", "checkSiteNullable", "castSiteNullable", "checkOnFinal", "isListInst", "castListInst", "matchMethod", "castMethod", "matchWithBox"}) {
            YK_ASSERT_EQ(countLocalBodiesForTemplate(modA, fnName, false), 1u);
            bool checkedSlot = false;
            for (const auto& t : modA.templates) {
                if (!t.typeDeclaration && !t.dependency && t.name == fnName) {
                    YK_ASSERT_EQ(t.instances.size(), 1u);
                    const auto& fn = modA.functions[t.instances[0]];
                    YK_ASSERT_TRUE(fn.isExported);
                    YK_ASSERT_EQ(fn.witnessSlots.size(), 1u);
                    YK_ASSERT_EQ(fn.witnessSlots[0].logicalTypeParamIndex, 0u);
                    checkedSlot = true;
                }
            }
            YK_ASSERT_TRUE(checkedSlot);
        }

        DiagnosticEngine diagB("LibB.yk");
        auto modB = checkWithStd("libb", "LibB.yk", {{"liba", "LibA.yk", true, true, libaSrc}, {"libb", "LibB.yk", false, true, libbSrc}}, diagB);
        if (diagB.hasErrors()) {
            throw test::TestFailure(diagB.items().front().message);
        }
        for (const char* fnName : {"hopCheck", "hopForwardNullable", "hopCastNullable"}) {
            YK_ASSERT_EQ(countLocalBodiesForTemplate(modB, fnName, false), 1u);
        }
        YK_ASSERT_EQ(countLocalBodiesForTemplate(modB, "isInst", true), 0u);
        YK_ASSERT_EQ(countLocalBodiesForTemplate(modB, "castInst", true), 0u);

        DiagnosticEngine diagApp("Main.yk");
        auto modApp = checkWithStd("app", "Main.yk", {{"liba", "LibA.yk", true, true, libaSrc}, {"libb", "LibB.yk", true, true, libbSrc}, {"app", "Main.yk", false, true, appSrc}}, diagApp);
        if (diagApp.hasErrors()) {
            throw test::TestFailure(diagApp.items().front().message);
        }
        for (const char* fnName : {"isInst", "isNotInst", "castInst", "tryCastInst", "whenInst", "checkSiteNullable", "castSiteNullable", "checkOnFinal", "isListInst", "castListInst", "matchMethod", "castMethod", "matchWithBox", "hopCheck",
                                   "hopForwardNullable", "hopCastNullable"}) {
            YK_ASSERT_EQ(countLocalBodiesForTemplate(modApp, fnName, true), 0u);
        }
        // 成员从接收者读取实参，定义方共享，使用方无需再特化
        size_t specBoxChecks = 0;
        for (const auto& fn : modApp.functions) {
            if (fn.name.find("SpecClassBox$") != std::string::npos && fn.name.find(".checkClassParam") != std::string::npos && fn.body != nullptr) {
                ++specBoxChecks;
            }
        }
        YK_ASSERT_EQ(specBoxChecks, 0u);
        size_t ownerChecks = 0;
        for (const auto& fn : modA.functions) {
            if (fn.name.find("SpecClassBox$") != std::string::npos && fn.name.find(".checkClassParam") != std::string::npos && fn.body) {
                ++ownerChecks;
                YK_ASSERT_TRUE(fn.witnessSlots.empty());
            }
        }
        YK_ASSERT_EQ(ownerChecks, 1u);
    }

    // 2. 构建 .ykb 与 .ykn 并在 yani-host 中验证跨模块混合运行及失败转换诊断（绝不产生 String??）
    TempDirGuard tmp("multihop");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";
    fs::path hostExe = binDir / "yani-host.exe";
    fs::path stdYkb = fs::path(YK_STD_YKB_PATH);

    writeLfFile(tmp.dir / "liba/yaniko.module.yaml", "name: liba\n");
    writeLfFile(tmp.dir / "liba/src/LibA.yk", libaSrc);
    writeLfFile(tmp.dir / "libb/yaniko.module.yaml", "name: libb\ndependencies:\n  liba:\n    path: ../liba\n    api: true\n");
    writeLfFile(tmp.dir / "libb/src/LibB.yk", libbSrc);
    writeLfFile(tmp.dir / "app/yaniko.module.yaml", "name: app\ndependencies:\n  libb:\n    path: ../libb\n");
    writeLfFile(tmp.dir / "app/src/Main.yk", appSrc);

    fs::path outDir = tmp.dir / "out";
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);

    const wchar_t* exts[] = {L".ykb", L".ykn"};
    for (const wchar_t* extA : exts) {
        for (const wchar_t* extB : exts) {
            for (const wchar_t* extApp : exts) {
                std::wstring cmd =
                    L"\"" + hostExe.wstring() + L"\" \"" + stdYkb.wstring() + L"\" \"" + (outDir / "liba").wstring() + extA + L"\" \"" + (outDir / "libb").wstring() + extB + L"\" \"" + (outDir / "app").wstring() + extApp + L"\"";
                ProcOut r = runCmdCapture(cmd);
                YK_ASSERT_EQ(r.exitCode, 20);
            }
        }
    }

    // 验证 T = String? 再派生 T? 时转换失败报错为 'String?' 而非 'String??'
    const std::string failSrc = R"(
import liba.*
import libb.*

internal fun main(): Int {
    val bad = hopCastNullable<String?>(Other())
    return if (bad == null) 0 else 1
}
)";
    writeLfFile(tmp.dir / "app/src/Main.yk", failSrc);
    fs::path failOut = tmp.dir / "fail_out";
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + failOut.wstring() + L"\"").exitCode, 0);
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + failOut.wstring() + L"\"").exitCode, 0);

    for (const wchar_t* ext : exts) {
        std::wstring cmd = L"\"" + hostExe.wstring() + L"\" \"" + stdYkb.wstring() + L"\" \"" + (failOut / "liba").wstring() + ext + L"\" \"" + (failOut / "libb").wstring() + ext + L"\" \"" + (failOut / "app").wstring() + ext + L"\"";
        ProcOut r = runCmdCapture(cmd);
        YK_ASSERT_EQ(r.exitCode, 102);
        YK_ASSERT_CONTAINS(r.err, "cannot cast 'Other' to 'String?'");
        YK_ASSERT_TRUE(r.err.find("String??") == std::string::npos);
    }
}

YK_TEST(plugin_hidden_context_and_type_witness_coexistence) {
    const std::string libaSrc = R"(
namespace liba

public annotation class Trace
public var traceAcc: Int = 0
public fun context(): Int = 5
public fun enter(v: Int) {
    traceAcc += v
}
public fun leave(v: Int) {
    traceAcc += v * 2
}

@Trace
public fun <T> tracedMatch(x: AnyRef?, bonus: Int = 3): Int = if (x is T) (100 + bonus) else bonus

@Trace
public fun <T> tracedCast(x: AnyRef?): T = x as T
)";

    const std::string appSrc = R"(
import liba.*

internal class BoxItem

@Trace
internal fun <U> appForward(x: AnyRef?): Int {
    val fnRef: (AnyRef?) -> String? = ::tracedCast
    val lam = { v: AnyRef? -> tracedMatch<U?>(v) }
    val s = fnRef("ok")
    val base = if (s == "ok") tracedMatch<U>(x) else 0
    return base + lam(null)
}

internal fun main(): Int {
    val r1 = appForward<BoxItem>(BoxItem())
    val r2 = tracedMatch<String>("hi", 7)
    return r1 + r2 + traceAcc
}
)";

    TempDirGuard tmp("plugin_witness");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";
    fs::path hostExe = binDir / "yani-host.exe";
    fs::path stdYkb = fs::path(YK_STD_YKB_PATH);
    std::wstring pluginFlag = L"--plugin=" + (binDir / "yk_plugin_context.dll").wstring();

    writeLfFile(tmp.dir / "liba/yaniko.module.yaml", "name: liba\n");
    writeLfFile(tmp.dir / "liba/src/LibA.yk", libaSrc);
    writeLfFile(tmp.dir / "app/yaniko.module.yaml", "name: app\ndependencies:\n  liba:\n    path: ../liba\n");
    writeLfFile(tmp.dir / "app/src/Main.yk", appSrc);

    fs::path outDir = tmp.dir / "out";
    ProcOut b1 = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + pluginFlag + L"\" \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outDir.wstring() + L"\"");
    if (b1.exitCode != 0) {
        throw test::TestFailure("bytecode plugin build failed: " + b1.err);
    }
    ProcOut b2 = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + pluginFlag + L"\" \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outDir.wstring() + L"\"");
    if (b2.exitCode != 0) {
        throw test::TestFailure("aot plugin build failed: " + b2.err);
    }

    // 计算期望值：
    // r1 = appForward<BoxItem>(BoxItem()):
    //   appForward 1 次追踪 (+15)
    //   fnRef("ok") -> tracedCast 1 次追踪 (+15)
    //   tracedMatch<BoxItem>(BoxItem()) 默认参数 bonus=3 -> 103 (+15)
    //   lam(null) -> tracedMatch<BoxItem?>(null) 默认参数 bonus=3 -> 103 (+15)
    //   r1 = 206, traceAcc = 60
    // r2 = tracedMatch<String>("hi", 7) -> 107 (+15), traceAcc = 75
    // 总和 = 206 + 107 + 75 = 388
    const wchar_t* exts[] = {L".ykb", L".ykn"};
    for (const wchar_t* extA : exts) {
        for (const wchar_t* extApp : exts) {
            std::wstring cmd = L"\"" + hostExe.wstring() + L"\" \"" + stdYkb.wstring() + L"\" \"" + (outDir / "liba").wstring() + extA + L"\" \"" + (outDir / "app").wstring() + extApp + L"\"";
            ProcOut r = runCmdCapture(cmd);
            YK_ASSERT_EQ(r.exitCode, 388);
        }
    }
}

YK_TEST(overload_divergence_compound_fallback_and_static_checks) {
    const std::string src = R"(
internal class Alpha
internal class Beta

internal fun pick(x: AnyRef): Int = 10
internal fun pick(x: String): Int = 40

internal fun <T : AnyRef> checkAndPick(x: T, probe: AnyRef?): Int = (if (probe is T) 1 else 0) + pick(x)

internal fun <U> castTarget(x: List<String>): U = x as U
internal fun <T> forwardCompound(xs: List<T>): ArrayList<T> = xs as ArrayList<T>

internal fun main(): Int {
    val a = checkAndPick(Alpha(), Alpha())
    val b = checkAndPick(Beta(), Alpha())
    val s = checkAndPick("str", "str")
    val l1: List<String> = arrayListOf("p", "q")
    val l2: List<Alpha> = arrayListOf(Alpha())
    return a + b + s + forwardCompound(l1).size + forwardCompound(l2).size
}
)";

    DiagnosticEngine diag("Fallback.yk");
    auto mod = checkWithStd("probe", "Fallback.yk", {{"probe", "Fallback.yk", false, true, src}}, diag);
    if (diag.hasErrors()) {
        throw test::TestFailure(diag.items().front().message);
    }

    // checkAndPick：Alpha 与 Beta 共享 1 份带见证实现，String 因重载绑定差异回退特化为无见证实现（共 2 份实例）
    size_t capShared = 0;
    size_t capSpecString = 0;
    // 复合判定目标 ArrayList<T> 使用一个 T 上下文即可共享
    size_t compoundInsts = 0;
    for (const auto& t : mod.templates) {
        if (t.typeDeclaration || t.dependency) {
            continue;
        }
        if (t.name == "checkAndPick") {
            YK_ASSERT_EQ(t.instances.size(), 2u);
            for (uint32_t fid : t.instances) {
                const auto& fn = mod.functions[fid];
                if (fn.canonicalArguments.at(0) == mod.types.anyRefType()) {
                    ++capShared;
                    YK_ASSERT_EQ(fn.witnessSlots.size(), 1u);
                } else if (fn.canonicalArguments.at(0) == mod.types.stringType()) {
                    ++capSpecString;
                    YK_ASSERT_TRUE(fn.witnessSlots.empty());
                }
            }
        } else if (t.name == "forwardCompound") {
            YK_ASSERT_TRUE(!t.paramNeedsRuntimeType.empty() && !t.paramNeedsRuntimeType[0]);
            compoundInsts = t.instances.size();
            for (uint32_t fid : t.instances) {
                YK_ASSERT_EQ(mod.functions[fid].witnessSlots.size(), 1u);
            }
        }
    }
    YK_ASSERT_EQ(capShared, 1u);
    YK_ASSERT_EQ(capSpecString, 1u);
    YK_ASSERT_EQ(compoundInsts, 1u);

    Lowering lowering;
    auto bytes = emitBytecode(lowering.lower(mod), diag);
    YK_ASSERT_FALSE(diag.hasErrors());
    yk_vm_install();
    std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> space(yk_space_create(), yk_space_destroy);
    yk_space_register_std_natives(space.get());
    YK_ASSERT_EQ(yk_space_load_module_file(space.get(), YK_STD_YKB_PATH, nullptr, 0), YK_OK);
    YK_ASSERT_EQ(yk_space_load_module(space.get(), bytes.data(), bytes.size(), nullptr, 0), YK_OK);
    int32_t ret = 0;
    YK_ASSERT_EQ(yk_space_call_main(space.get(), "probe", &ret), YK_OK);
    // a = 11, b = 10, s = 41, l1.size = 2, l2.size = 1 => 65
    YK_ASSERT_EQ(ret, 65);

    // 函数目标及不相容 final 类转换仍禁止，完整泛型可从 AnyRef 核验
    {
        DiagnosticEngine d1("Err1.yk");
        checkWithStd("e1", "Err1.yk", {{"e1", "Err1.yk", false, true, "internal fun <T> m(x: AnyRef?): Boolean = x is T\ninternal fun main(): Int = if (m<(Int) -> Int>(null)) 1 else 0"}}, d1);
        YK_ASSERT_TRUE(d1.hasErrors());
        YK_ASSERT_CONTAINS(d1.items().front().message, "function type");
    }
    {
        DiagnosticEngine d2("Err2.yk");
        checkWithStd("e2", "Err2.yk", {{"e2", "Err2.yk", false, true, "internal fun <T> m(x: AnyRef): Boolean = x is T\ninternal fun main(): Int = if (m<ArrayList<String>>(\"a\")) 1 else 0"}}, d2);
        YK_ASSERT_FALSE(d2.hasErrors());
    }
    {
        DiagnosticEngine d3("Err3.yk");
        checkWithStd("e3", "Err3.yk", {{"e3", "Err3.yk", false, true, "internal class A\ninternal class B\ninternal fun <T> c(a: A): T = a as T\ninternal fun main(): Int { val b = c<B>(A()); return 0 }"}}, d3);
        YK_ASSERT_TRUE(d3.hasErrors());
        YK_ASSERT_CONTAINS(d3.items().front().message, "impossible cast");
    }
}

YK_TEST(nested_generic_exports_share_constructor_contract_after_specialization) {
    const std::string lib = R"(
namespace library
public class Cell<T>(public val value: T)
public class View<T>(public val layer: Cell<Cell<T>>) {
    public suspend fun get(): T = layer.value.value
}
)";
    // 使用方还需保留依赖 String 成员的特化，不能强制生成 TextSize<AnyRef>
    const std::string app = R"(
import library.*
public class TextSize<T>(public val value: T) {
    public fun length(): Int = value.length
}
public suspend fun run(): Int {
    val fn: suspend (Int) -> Int = { x -> x + 1 }
    val view = View(Cell(Cell(fn)))
    val read = view.get()
    return read(TextSize("ok").length())
}
)";
    DiagnosticEngine dl("Library.yk");
    auto provider = checkWithStd("library", "Library.yk", {{"library", "Library.yk", false, true, lib}}, dl);
    YK_ASSERT_FALSE(dl.hasErrors());
    DiagnosticEngine da("App.yk");
    auto consumer = checkWithStd("app", "App.yk", {{"library", "Library.yk", true, true, lib}, {"app", "App.yk", false, true, app}}, da);
    YK_ASSERT_FALSE(da.hasErrors());
    auto ctorHash = [](const HirModule& mod, bool imported) {
        for (const auto& fn : mod.functions) {
            if (fn.isCtor && (imported ? fn.isImported : fn.isExported) && mod.types.get(fn.ownerStructType).genericBaseName == "View")
                return fn.sigHash;
        }
        return uint64_t{0};
    };
    const auto contract = ctorHash(provider, false);
    YK_ASSERT_TRUE(contract != 0);
    YK_ASSERT_EQ(ctorHash(consumer, true), contract);
}

YK_TEST(witness_slot_sighash_contract_rejection) {
    const std::string libV1 = R"(
namespace liba
public fun <A, B> pickWitness(x: AnyRef?): Boolean = x is A
)";
    const std::string libV2 = R"(
namespace liba
public fun <A, B> pickWitness(x: AnyRef?): Boolean = x is B
)";
    const std::string appSrc = R"(
import liba.*
internal class Marker
internal fun main(): Int = if (pickWitness<String, Marker>("abc")) 17 else 3
)";

    // 1. 验证 <A, B> 从 x is A 改为 x is B 后，尽管物理参数列表同为 (AnyRef?, $TypeContext)，sigHash 必须改变
    DiagnosticEngine d1("Lib1.yk");
    auto mod1 = checkWithStd("liba", "Lib1.yk", {{"liba", "Lib1.yk", false, true, libV1}}, d1);
    YK_ASSERT_FALSE(d1.hasErrors());
    DiagnosticEngine d2("Lib2.yk");
    auto mod2 = checkWithStd("liba", "Lib2.yk", {{"liba", "Lib2.yk", false, true, libV2}}, d2);
    YK_ASSERT_FALSE(d2.hasErrors());

    uint64_t hash1 = 0;
    uint64_t hash2 = 0;
    for (const auto& fn : mod1.functions) {
        if (fn.isExported && fn.name.find("pickWitness") != std::string::npos) {
            YK_ASSERT_EQ(fn.witnessSlots.size(), 1u);
            YK_ASSERT_EQ(fn.witnessSlots[0].logicalTypeParamIndex, 0u);
            hash1 = fn.sigHash;
        }
    }
    for (const auto& fn : mod2.functions) {
        if (fn.isExported && fn.name.find("pickWitness") != std::string::npos) {
            YK_ASSERT_EQ(fn.witnessSlots.size(), 1u);
            YK_ASSERT_EQ(fn.witnessSlots[0].logicalTypeParamIndex, 1u);
            hash2 = fn.sigHash;
        }
    }
    YK_ASSERT_TRUE(hash1 != 0u && hash2 != 0u);
    YK_ASSERT_TRUE(hash1 != hash2);

    // 2. 验证冷装载四向组合（ykb/ykn）下未重编下游混装全部被拒绝
    TempDirGuard tmp("sighash_slot");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";
    fs::path hostExe = binDir / "yani-host.exe";
    fs::path stdYkb = fs::path(YK_STD_YKB_PATH);

    writeLfFile(tmp.dir / "liba/yaniko.module.yaml", "name: liba\n");
    writeLfFile(tmp.dir / "app/yaniko.module.yaml", "name: app\ndependencies:\n  liba:\n    path: ../liba\n");
    writeLfFile(tmp.dir / "app/src/Main.yk", appSrc);

    writeLfFile(tmp.dir / "liba/src/Lib.yk", libV1);
    fs::path outV1 = tmp.dir / "v1";
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outV1.wstring() + L"\"").exitCode, 0);
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outV1.wstring() + L"\"").exitCode, 0);

    writeLfFile(tmp.dir / "liba/src/Lib.yk", libV2);
    fs::path outV2 = tmp.dir / "v2";
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outV2.wstring() + L"\"").exitCode, 0);
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outV2.wstring() + L"\"").exitCode, 0);

    const wchar_t* exts[] = {L".ykb", L".ykn"};
    for (const wchar_t* extLib : exts) {
        for (const wchar_t* extApp : exts) {
            // 配对版本正常运行：v1 返回 17，v2 返回 3
            ProcOut ok1 = runCmdCapture(L"\"" + hostExe.wstring() + L"\" \"" + stdYkb.wstring() + L"\" \"" + (outV1 / "liba").wstring() + extLib + L"\" \"" + (outV1 / "app").wstring() + extApp + L"\"");
            YK_ASSERT_EQ(ok1.exitCode, 17);
            ProcOut ok2 = runCmdCapture(L"\"" + hostExe.wstring() + L"\" \"" + stdYkb.wstring() + L"\" \"" + (outV2 / "liba").wstring() + extLib + L"\" \"" + (outV2 / "app").wstring() + extApp + L"\"");
            YK_ASSERT_EQ(ok2.exitCode, 3);
            // 未重编混装（v2 liba + v1 app）必须因签名/契约不匹配返回 100
            ProcOut mix = runCmdCapture(L"\"" + hostExe.wstring() + L"\" \"" + stdYkb.wstring() + L"\" \"" + (outV2 / "liba").wstring() + extLib + L"\" \"" + (outV1 / "app").wstring() + extApp + L"\"");
            YK_ASSERT_EQ(mix.exitCode, 100);
        }
    }
}

YK_TEST(fine_grained_dependency_classification_and_const_granularity) {
    const std::string libaV1 = R"(
namespace liba

public const val USED_TOP: Int = 10
public const val UNUSED_TOP: Int = 999

public object Cfg {
    public const val USED_OBJ: Int = 20
    public const val UNUSED_OBJ: Int = 888
}

public class Host {
    public companion {
        public const val USED_COMP: Int = 30
        public const val UNUSED_COMP: Int = 777
    }
}

public fun <T> sharedMatch(x: AnyRef?): Boolean = x is T
public fun <T> polyId(x: T): T = x

public fun tag(x: AnyRef): Int = 1
public fun tag(x: String): Int = 2
public fun <T : AnyRef> routeRef(x: T): Int = tag(x)

public inline fun inlAdd(x: Int): Int = x + 5
public inline fun unusedInl(x: Int): Int = x + 100
public fun withDef(x: Int = 7, y: Int = 99): Int = x + y
)";

    const std::string appSrc = R"(
import liba.*

internal fun main(): Int {
    val c = USED_TOP + Cfg.USED_OBJ + Host.USED_COMP
    val m1 = if (sharedMatch<String>("a")) 1 else 0
    val m2 = if (sharedMatch<String?>(null)) 1 else 0
    val pStr = polyId<String>("hello").length
    val pInt = polyId<Int>(4)
    val rShared = routeRef(Host())
    val rSpec = routeRef("s")
    val inl = inlAdd(2)
    val defVal = withDef(y = 3)
    return c + m1 + m2 + pStr + pInt + rShared + rSpec + inl + defVal
}
)";

    YkSourceFile depSf{"LibA.yk", libaV1.data(), libaV1.size()};
    YkDepModule depMod{"liba", 1, &depSf, 1u};
    YkSourceFile appSf{"Main.yk", appSrc.data(), appSrc.size()};
    YkCompileModuleOptions appOpts{"app", &appSf, 1u, &depMod, 1u, YK_COMPILE_BYTECODE, YK_ARCH_X64};

    std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> appRes(yk_compile_module(&appOpts), yk_compile_result_destroy);
    YK_ASSERT_TRUE(appRes != nullptr);
    if (!yk_compile_succeeded(appRes.get())) {
        throw test::TestFailure(yk_compile_diag_at(appRes.get(), 0)->message);
    }
    const ModulePlan& plan = compileResultPlan(*appRes);

    // 1. 共享泛型调用分类：包含 sharedMatch<String>、sharedMatch<String?>、polyId<String>、routeRef<liba.Host>，不含值特化与绑定差异特化
    auto hasSharedCall = [&](const std::string& nameSubstr, const std::string& arg0) {
        for (const auto& d : plan.sharedGenericCallDeps) {
            if (d.moduleName == "liba" && d.templateKey.find(nameSubstr) != std::string::npos && d.logicalTypeArgs.size() == 1u && d.logicalTypeArgs[0] == arg0) {
                YK_ASSERT_TRUE(!d.exportSymbolKey.empty() && d.sigHash != 0u && d.bodyHash != 0u);
                return true;
            }
        }
        return false;
    };
    YK_ASSERT_TRUE(hasSharedCall("gfunc:liba::sharedMatch#", "String"));
    YK_ASSERT_TRUE(hasSharedCall("gfunc:liba::sharedMatch#", "String?"));
    YK_ASSERT_TRUE(hasSharedCall("gfunc:liba::polyId#", "String"));
    YK_ASSERT_TRUE(hasSharedCall("gfunc:liba::routeRef#", "liba::liba.Host"));
    YK_ASSERT_FALSE(hasSharedCall("gfunc:liba::polyId#", "Int"));
    YK_ASSERT_FALSE(hasSharedCall("gfunc:liba::routeRef#", "String"));

    // 2. 嵌入特化实现分类：包含 polyId<Int>（值特化）与 routeRef<String>（引用绑定差异特化），不含共享实例或 inline
    auto hasSpecDep = [&](const std::string& nameSubstr, const std::string& arg0) {
        for (const auto& d : plan.specializedGenericDeps) {
            if (d.moduleName == "liba" && d.templateKey.find(nameSubstr) != std::string::npos && d.logicalTypeArgs.size() == 1u && d.logicalTypeArgs[0] == arg0 && !d.isTypeSpecialization) {
                YK_ASSERT_TRUE(d.bodyHash != 0u);
                return true;
            }
        }
        return false;
    };
    YK_ASSERT_TRUE(hasSpecDep("gfunc:liba::polyId#", "Int"));
    YK_ASSERT_TRUE(hasSpecDep("gfunc:liba::routeRef#", "String"));
    YK_ASSERT_FALSE(hasSpecDep("gfunc:liba::sharedMatch#", "String"));
    YK_ASSERT_FALSE(hasSpecDep("gfunc:liba::polyId#", "String"));
    YK_ASSERT_FALSE(hasSpecDep("gfunc:liba::routeRef#", "liba::liba.Host"));

    // 3. 嵌入展开体与编译期常量分类：仅记录实际调用的 inline、实际省略的默认参数槽及实际消费的 const val
    auto hasEmbedded = [&](HirEmbeddedBodyDep::Kind kind, const std::string& keySubstr) {
        for (const auto& d : plan.embeddedBodyDeps) {
            if (d.moduleName == "liba" && d.kind == kind && d.contractKey.find(keySubstr) != std::string::npos) {
                YK_ASSERT_TRUE(d.hash != 0u);
                return true;
            }
        }
        return false;
    };
    YK_ASSERT_TRUE(hasEmbedded(HirEmbeddedBodyDep::Kind::InlineFunc, "inline:liba::inlAdd(Int)->Int"));
    YK_ASSERT_FALSE(hasEmbedded(HirEmbeddedBodyDep::Kind::InlineFunc, "unusedInl"));
    YK_ASSERT_TRUE(hasEmbedded(HirEmbeddedBodyDep::Kind::DefaultArg, "default:liba::withDef(Int,Int)->Int:0"));
    YK_ASSERT_FALSE(hasEmbedded(HirEmbeddedBodyDep::Kind::DefaultArg, "default:liba::withDef(Int,Int)->Int:1"));
    YK_ASSERT_TRUE(hasEmbedded(HirEmbeddedBodyDep::Kind::ConstVal, "USED_TOP"));
    YK_ASSERT_TRUE(hasEmbedded(HirEmbeddedBodyDep::Kind::ConstVal, "USED_OBJ"));
    YK_ASSERT_TRUE(hasEmbedded(HirEmbeddedBodyDep::Kind::ConstVal, "USED_COMP"));
    YK_ASSERT_FALSE(hasEmbedded(HirEmbeddedBodyDep::Kind::ConstVal, "UNUSED_TOP"));
    YK_ASSERT_FALSE(hasEmbedded(HirEmbeddedBodyDep::Kind::ConstVal, "UNUSED_OBJ"));
    YK_ASSERT_FALSE(hasEmbedded(HirEmbeddedBodyDep::Kind::ConstVal, "UNUSED_COMP"));

    // 4. 冷装载验证：修改未消费的 const val、未调用的 inline 与未省略的默认参数槽不会阻塞旧下游装载；修改已消费的 companion const val 必须拒载
    size_t appLen = 0;
    const uint8_t* appBytes = yk_compile_output_bytes(appRes.get(), &appLen);

    std::string libaUnconsumedChanged = libaV1;
    libaUnconsumedChanged.replace(libaUnconsumedChanged.find("999"), 3, "111");
    libaUnconsumedChanged.replace(libaUnconsumedChanged.find("888"), 3, "222");
    libaUnconsumedChanged.replace(libaUnconsumedChanged.find("777"), 3, "333");
    libaUnconsumedChanged.replace(libaUnconsumedChanged.find("x + 100"), 7, "x + 250");
    libaUnconsumedChanged.replace(libaUnconsumedChanged.find("y: Int = 99"), 11, "y: Int = 44");

    YkSourceFile libOkSf{"LibA.yk", libaUnconsumedChanged.data(), libaUnconsumedChanged.size()};
    YkCompileModuleOptions libOkOpts{"liba", &libOkSf, 1u, nullptr, 0u, YK_COMPILE_BYTECODE, YK_ARCH_X64};
    std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> libOkRes(yk_compile_module(&libOkOpts), yk_compile_result_destroy);
    YK_ASSERT_TRUE(libOkRes && yk_compile_succeeded(libOkRes.get()));
    size_t libOkLen = 0;
    const uint8_t* libOkBytes = yk_compile_output_bytes(libOkRes.get(), &libOkLen);

    yk_vm_install();
    {
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> space(yk_space_create(), yk_space_destroy);
        yk_space_register_std_natives(space.get());
        YK_ASSERT_EQ(yk_space_load_module_file(space.get(), YK_STD_YKB_PATH, nullptr, 0), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(space.get(), libOkBytes, libOkLen, nullptr, 0), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(space.get(), appBytes, appLen, nullptr, 0), YK_OK);
        int32_t ret = 0;
        YK_ASSERT_EQ(yk_space_call_main(space.get(), "app", &ret), YK_OK);
        // c=60, m1=1, m2=1, pStr=5, pInt=4, rShared=1, rSpec=2, inl=7, defVal=10 => 91
        YK_ASSERT_EQ(ret, 91);
    }

    std::string libaConsumedChanged = libaV1;
    libaConsumedChanged.replace(libaConsumedChanged.find("USED_COMP: Int = 30"), 19, "USED_COMP: Int = 31");
    YkSourceFile libBadSf{"LibA.yk", libaConsumedChanged.data(), libaConsumedChanged.size()};
    YkCompileModuleOptions libBadOpts{"liba", &libBadSf, 1u, nullptr, 0u, YK_COMPILE_BYTECODE, YK_ARCH_X64};
    std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> libBadRes(yk_compile_module(&libBadOpts), yk_compile_result_destroy);
    YK_ASSERT_TRUE(libBadRes && yk_compile_succeeded(libBadRes.get()));
    size_t libBadLen = 0;
    const uint8_t* libBadBytes = yk_compile_output_bytes(libBadRes.get(), &libBadLen);
    {
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> space(yk_space_create(), yk_space_destroy);
        yk_space_register_std_natives(space.get());
        YK_ASSERT_EQ(yk_space_load_module_file(space.get(), YK_STD_YKB_PATH, nullptr, 0), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(space.get(), libBadBytes, libBadLen, nullptr, 0), YK_OK);
        YK_ASSERT_TRUE(yk_space_load_module(space.get(), appBytes, appLen, nullptr, 0) != YK_OK);
        const char* lastErr = yk_space_last_error(space.get());
        YK_ASSERT_TRUE(lastErr != nullptr);
        YK_ASSERT_CONTAINS(std::string(lastErr), "USED_COMP");
    }
}

YK_TEST(interface_member_argument_contracts) {
    const std::string source = R"(
internal class Item
internal interface Sink<T> {
    internal fun store(x: T)
    internal fun accept(x: T) { store(x) }
}
internal class D : Sink<Item> {
    internal override fun store(x: Item) {}
}
internal class Explicit : Sink<Item> {
    internal override fun store(x: Item) {}
    internal override fun accept(x: Item) {}
}
internal interface Reverse<A, B> : Sink<B>
internal class PairSink<T : AnyRef, U : AnyRef> : Reverse<U, T> {
    internal override fun store(x: T) {}
    internal fun own(x: T) {}
}
internal class Wrapper(s: Sink<Item>) : Sink<Item> by s
)";
    const std::string main = R"(
internal fun main() {
    val d = D()
    val i: Sink<Item> = d
    val p = PairSink<Item, String>()
)";
    auto reject = [&](const std::string& body, const std::string& reason, bool declaration = false) {
        DiagnosticEngine diag("Main.yk");
        checkWithStd("consumer", "Main.yk", {{"consumer", "Main.yk", false, true, source + (declaration ? body : main + body + "\n}")}}, diag);
        if (!diag.hasErrors() || diag.items().front().message.find(reason) == std::string::npos) {
            throw test::TestFailure(body + (diag.hasErrors() ? diag.items().front().message : " accepted"));
        }
    };
    for (auto body : {"d.accept(\"x\")", "val f = d::accept; f(\"x\")", "val f = D::accept; f(d, \"x\")", "i.accept(\"x\")", "val f = i::accept; f(\"x\")", "Explicit().accept(\"x\")", "p.accept(\"x\")", "val f = p::accept; f(\"x\")",
                      "val f = p::own; f(\"x\")", "Wrapper(d).accept(\"x\")"}) {
        reject(body, "argument type mismatch: expected 'Item', got 'String'");
    }
    reject("internal val f: (String) -> Unit = d::accept", "no matching overload");
    reject("internal class Bad : Sink<Item> { internal override fun store(x: String) {} }", "does not implement interface method 'store'", true);
    reject("internal class Wrong(s: Sink<String>) : Sink<Item> by s", "delegate expression type 'Sink<String>' does not implement interface 'Sink<Item>'", true);
    reject("internal interface Left : Sink<Item>\ninternal interface Right : Sink<Item>\ninternal class Both(l: Left, r: Right) : Left by l, Right by r", "multiple delegated interfaces provide it", true);
    reject("internal class Inside : Sink<Item> { internal override fun store(x: Item) {}\ninternal fun call() { accept(\"x\") } }", "argument type mismatch: expected 'Item', got 'String'", true);
}

YK_TEST(shared_equality_masks_survive_imports) {
    TempDirGuard tmp("shared_equality");
    const auto yani = L"\"" + (fs::path(YK_DEFAULT_BIN_DIR) / "yani.exe").wstring() + L"\" ";
    const auto lib = tmp.dir / "store";
    const auto app = tmp.dir / "consumer";
    writeLfFile(lib / "yaniko.module.yaml", "name: store\n");
    writeLfFile(lib / "src/Store.yk", R"(
namespace store

public class Store<T : AnyRef>(public var item: T) {
    public fun equals(other: Store<T>): Boolean {
        item = other.item
        return true
    }

    public fun hashCode(): Int = 0
}

public class Sink<T : AnyRef>(public val item: T, public val send: (T) -> Unit) {
    public fun equals(other: Sink<T>): Boolean {
        send(other.item)
        return true
    }

    public fun hashCode(): Int = 0
}
)");
    writeLfFile(app / "src/Main.yk", R"(
namespace consumer

import store.*

internal class Item

internal fun main(): Int {
    val store = Store<String>("x")
    val a: AnyRef = store
    val b: AnyRef = Store<Item>(Item())
    if (a == b || b == a || store.item != "x") return 1
    var text: String = "ok"
    val c: AnyRef = Sink<String>("x") { s -> text = s }
    val d: AnyRef = Sink<Item>(Item()) { x -> }
    if (c == d || d == c || text != "ok") return 2
    val e: AnyRef = Sink<String>("sent") { s -> }
    if (c != e || text != "sent") return 3
    return 0
}
)");
    auto run = [&](const std::wstring& cmd) {
        auto result = runCmdCapture(yani + cmd);
        if (result.exitCode != 0)
            throw test::TestFailure("shared equality import failed: " + std::to_string(result.exitCode) + " " + result.err);
    };
    for (bool packed : {false, true}) {
        if (packed)
            run(L"pack \"" + lib.wstring() + L"\" --out \"" + (tmp.dir / "store.yklib").wstring() + L"\"");
        writeLfFile(app / "yaniko.module.yaml", std::string("name: consumer\ndependencies:\n  store: ../store") + (packed ? ".yklib\n" : "\n"));
        for (auto mode : {L"--bytecode", L"--aot"})
            run(std::wstring(L"run ") + mode + L" \"" + app.wstring() + L"\"");
    }
}

YK_TEST(concrete_type_expansion_limits) {
    // 声明递归不展开字段。分支递归构造新实参和函数转发增长都须及时给出资源诊断
    auto check = [](const std::string& source, bool grows) {
        DiagnosticEngine diag("Main.yk");
        checkWithStd("consumer", "Main.yk", {{"consumer", "Main.yk", false, true, source}}, diag);
        if (grows) {
            YK_ASSERT_TRUE(diag.hasErrors());
            YK_ASSERT_CONTAINS(diag.items().front().message, "generic instantiation exceeds concrete type limits");
        } else {
            YK_ASSERT_FALSE(diag.hasErrors());
        }
    };
    check("internal class Chain<T>(internal val next: Chain<T>?)\ninternal fun main() { Chain<String>(null) }", false);
    check(R"(
internal class Wrapper<T>
internal class Growth<T> {
    internal fun left(): AnyRef = Growth<Wrapper<T>>()
    internal fun right(): AnyRef = Growth<Wrapper<T?>>()
}
internal fun main() { Growth<String>() }
)",
          true);
    check("internal class Wrapper<T>\ninternal fun <T> wider(): AnyRef = wider<Wrapper<T>>()\ninternal fun main() { wider<String>() }", true);
}

YK_TEST(interface_member_source_dependencies) {
    const std::string api = R"(
namespace model
public class Item(public val n: Int)
public interface Source<E> {
    public fun get(): E
    public fun echo(x: E): E = x
    public fun echo(x: Int): Int = x
    internal fun secret(x: E): E = x
}
public class Local : Source<Item> {
    public override fun get(): Item = Item(8)
}
public class Hidden : Source<Item> {
    public override fun get(): Item = Item(1)
    internal override fun secret(x: Item): Item = Item(2)
}
public class Proxy(inner: Source<Item>) : Source<Item> by inner
)";
    auto check = [&](const std::string& body, const std::string& error) {
        DiagnosticEngine diag("Consumer.yk");
        checkWithStd("consumer", "Consumer.yk", {{"model", "Model.yk", true, true, api}, {"consumer", "Consumer.yk", false, true, "namespace consumer\nimport model.*\ninternal fun main() { " + body + " }"}}, diag);
        YK_ASSERT_TRUE(diag.hasErrors());
        YK_ASSERT_CONTAINS(diag.items().front().message, error);
    };
    TempDirGuard tmp("interface_members");
    writeLfFile(tmp.dir / "model/yaniko.module.yaml", "name: model\n");
    writeLfFile(tmp.dir / "model/src/Model.yk", api);
    writeLfFile(tmp.dir / "consumer/yaniko.module.yaml", "name: consumer\ndependencies:\n  model: ../model\n");
    writeLfFile(tmp.dir / "consumer/src/Main.yk", R"(
import model.*
internal fun main(): Int {
    val f: (Item) -> Item = Local()::echo
    return f(Proxy(Local()).get()).n + Local().echo(9)
}
)");
    for (auto mode : {L"", L"--aot "}) {
        auto result = runCmdCapture(L"\"" + (fs::path(YK_DEFAULT_BIN_DIR) / "yani.exe").wstring() + L"\" run " + mode + L"\"" + (tmp.dir / "consumer").wstring() + L"\"");
        YK_ASSERT_EQ(result.exitCode, 17);
    }
    check("Hidden().secret(Item(3))", "cannot access internal method 'secret'");
    check("Local().echo(\"bad\")", "argument type mismatch");
    check("internal val f: (String) -> Item = Proxy(Local())::echo", "no matching overload");
}
