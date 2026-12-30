#include "module_support.hpp"

YK_TEST(compile_time_native_visibility_and_contract_privacy) {
    auto expectCompileFail = [&](const char* tag, const std::string& src, const std::string& expectedSubstr) {
        DiagnosticEngine diag(tag);
        (void)checkWithStd("vis_mod", tag, {{"vis_mod", tag, false, true, src}}, diag);
        YK_ASSERT_TRUE(diag.hasErrors());
        bool matched = false;
        for (const auto& it : diag.items()) {
            if (it.message.find(expectedSubstr) != std::string::npos) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            throw test::TestFailure(std::string(tag) + ": expected '" + expectedSubstr + "', got '" + diag.items().front().message + "'");
        }
    };

    // 1. 非 public 自定义类型出现在 @Native 签名（直接、可空、Array、InlineArray、函数类型、嵌套外层非 public）一律编译期报错
    expectCompileFail("DirectInternalStruct.yk", "internal struct S(internal val x: Int)\n@Native(\"h.f\") internal fun f(s: S): Int", "non-public type");
    expectCompileFail("DirectPrivateClass.yk", "private class C(internal val x: Int)\n@Native(\"h.f\") internal fun f(): C", "non-public type");
    expectCompileFail("InternalEnum.yk", "internal enum E { A, B }\n@Native(\"h.f\") internal fun f(e: E)", "non-public type");
    expectCompileFail("PrivateIface.yk", "private interface I { internal fun run(): Int }\n@Native(\"h.f\") internal fun f(i: I?): Int", "non-public type");
    expectCompileFail("NullableInternal.yk", "internal struct S(internal val x: Int)\n@Native(\"h.f\") internal fun f(s: S?)", "non-public type");
    expectCompileFail("ArrayOfInternalClass.yk", "internal class Node(internal val id: Int)\n@Native(\"h.f\") internal fun f(xs: Array<Node>)", "non-public type");
    expectCompileFail("InlineArrayOfInternal.yk", "internal struct S(internal val x: Int)\n@Native(\"h.f\") internal fun f(xs: InlineArray<S, 4>)", "non-public type");
    expectCompileFail("FnParamInternal.yk", "internal struct S(internal val x: Int)\n@Native(\"h.f\") internal fun f(cb: (S) -> Int): Int", "non-public type");
    expectCompileFail("FnRetPrivate.yk", "private class C\n@Native(\"h.f\") internal fun f(cb: (Int) -> C): Int", "non-public type");
    expectCompileFail("NestedInInternalOuter.yk", "internal class Outer { public struct Inner(public val x: Int) }\n@Native(\"h.f\") internal fun f(v: Outer.Inner)", "non-public type");
    expectCompileFail("GenericNative.yk", "@Native(\"h.f\") internal fun <T> f(x: T): T", "type parameters");
    expectCompileFail("ConflictingNativeKey.yk", "@Native(\"h.dup\") internal fun f1(x: Int): Int\n@Native(\"h.dup\") internal fun f2(x: String): Int", "conflicting @Native");

    // 2. @Native 声明本身允许 private / internal，只要其引用的自定义类型全部为 public；同时核对只读契约表绝不导出非 public 类型或私有字段
    const std::string metaSrc = R"(
public struct PodVec(public var x: Int, public val y: Float)
public struct PartialPubVec(public val x: Int, private val secret: Long)
public struct InitVec(public val x: Int) {
    init {
        val t = x + 1
    }
}
public struct DefaultVec(public val x: Int = 5)
public struct RefVec(public val name: String)
internal struct HiddenInternalVec(public val a: Int, public val b: Int)
private class HiddenPrivateClass(internal val secretToken: String)

public enum PublicTag {
    Alpha,
    Beta(code: Int)
}

public class PublicWidget(public val id: Int, public var label: String) {
    private val hiddenKey: String = "k"
    public var computedDouble: Int
        public get() = id * 2
        private set(v) {}
    public fun ping(delta: Int): Int = id + delta
    private fun internalHelper(): Int = 0
}

@Native("bindings.priv_op")
private fun privNativeOp(v: PodVec, w: PublicWidget?, arr: Array<PublicWidget>, cb: ((Int) -> Boolean)?): PublicTag

@Native("bindings.inl_arr")
internal fun internalNativeArr(xs: InlineArray<Float, 4>): Int?
)";
    DiagnosticEngine okDiag("MetaCheck.yk");
    HirModule mod = checkWithStd("meta_mod", "MetaCheck.yk", {{"meta_mod", "MetaCheck.yk", false, true, metaSrc}}, okDiag);
    if (okDiag.hasErrors()) {
        throw test::TestFailure(okDiag.items().front().message);
    }

    auto findType = [&](const std::string& qname) -> const HostTypeContract* {
        for (const auto& ht : mod.hostTypeContracts) {
            if (ht.qualifiedName == qname) {
                return &ht;
            }
        }
        return nullptr;
    };

    // internal / private 类型不得进入只读宿主类型契约表
    YK_ASSERT_TRUE(findType("meta_mod.HiddenInternalVec") == nullptr);
    YK_ASSERT_TRUE(findType("meta_mod.HiddenPrivateClass") == nullptr);

    const HostTypeContract* pod = findType("meta_mod.PodVec");
    YK_ASSERT_TRUE(pod != nullptr);
    YK_ASSERT_TRUE((pod->flags & HOST_TYPE_FLAG_POD_VALUE) != 0u);
    YK_ASSERT_EQ(pod->fields.size(), 2u);
    YK_ASSERT_EQ(pod->fields[0].name, std::string("x"));
    YK_ASSERT_EQ(pod->fields[0].typeSig, std::string("Int"));
    YK_ASSERT_TRUE(pod->fields[0].isMutable);
    YK_ASSERT_EQ(pod->fields[1].name, std::string("y"));
    YK_ASSERT_EQ(pod->fields[1].typeSig, std::string("Float"));
    YK_ASSERT_FALSE(pod->fields[1].isMutable);

    // 含私有字段的 public struct 必须标记 HAS_NON_PUBLIC_FIELDS 并省略全部物理字段细节（零私有字段泄露）
    const HostTypeContract* partial = findType("meta_mod.PartialPubVec");
    YK_ASSERT_TRUE(partial != nullptr);
    YK_ASSERT_EQ(partial->flags & HOST_TYPE_FLAG_POD_VALUE, 0u);
    YK_ASSERT_TRUE((partial->flags & HOST_TYPE_FLAG_HAS_NON_PUBLIC_FIELDS) != 0u);
    YK_ASSERT_TRUE(partial->fields.empty());

    const HostTypeContract* initV = findType("meta_mod.InitVec");
    YK_ASSERT_TRUE(initV != nullptr && (initV->flags & HOST_TYPE_FLAG_POD_VALUE) == 0u && (initV->flags & HOST_TYPE_FLAG_HAS_INIT_BLOCK) != 0u);

    const HostTypeContract* defV = findType("meta_mod.DefaultVec");
    YK_ASSERT_TRUE(defV != nullptr && (defV->flags & HOST_TYPE_FLAG_POD_VALUE) == 0u && (defV->flags & HOST_TYPE_FLAG_HAS_FIELD_DEFAULTS) != 0u);

    const HostTypeContract* refV = findType("meta_mod.RefVec");
    YK_ASSERT_TRUE(refV != nullptr && (refV->flags & HOST_TYPE_FLAG_POD_VALUE) == 0u && (refV->flags & HOST_TYPE_FLAG_HAS_GC_REFS) != 0u);

    const HostTypeContract* widget = findType("meta_mod.PublicWidget");
    YK_ASSERT_TRUE(widget != nullptr);
    YK_ASSERT_EQ(widget->ctors.size(), 1u);
    YK_ASSERT_EQ(widget->props.size(), 3u); // id(ro), label(rw), computedDouble(ro, private set)，不含 hiddenKey
    for (const auto& p : widget->props) {
        YK_ASSERT_TRUE(p.name != "hiddenKey");
        YK_ASSERT_TRUE(!p.getterSymbolKey.empty());
        if (p.name == "label") {
            YK_ASSERT_TRUE(p.hasPublicSetter && !p.setterSymbolKey.empty());
        } else {
            YK_ASSERT_TRUE(!p.hasPublicSetter && p.setterSymbolKey.empty());
        }
    }
    YK_ASSERT_EQ(widget->methods.size(), 1u);
    YK_ASSERT_EQ(widget->methods[0].name, std::string("ping"));

    // 核对 @Native 规范类型签名（含 Array<T> 保留具体元素类型与可空函数类型括号消歧）
    YK_ASSERT_EQ(mod.nativeRequirements.size(), 2u);
    YK_ASSERT_EQ(mod.nativeRequirements[0].name, std::string("bindings.priv_op"));
    YK_ASSERT_EQ(mod.nativeRequirements[0].paramTypeSigs.size(), 4u);
    YK_ASSERT_EQ(mod.nativeRequirements[0].paramTypeSigs[0], std::string("meta_mod.PodVec"));
    YK_ASSERT_EQ(mod.nativeRequirements[0].paramTypeSigs[1], std::string("meta_mod.PublicWidget?"));
    YK_ASSERT_EQ(mod.nativeRequirements[0].paramTypeSigs[2], std::string("Array<meta_mod.PublicWidget>"));
    YK_ASSERT_EQ(mod.nativeRequirements[0].paramTypeSigs[3], std::string("(Fn(Int)->Boolean)?"));
    YK_ASSERT_EQ(mod.nativeRequirements[0].retTypeSig, std::string("meta_mod.PublicTag"));
    YK_ASSERT_EQ(mod.nativeRequirements[1].name, std::string("bindings.inl_arr"));
    YK_ASSERT_EQ(mod.nativeRequirements[1].paramTypeSigs[0], std::string("InlineArray<Float,4>"));
    YK_ASSERT_EQ(mod.nativeRequirements[1].retTypeSig, std::string("Int?"));
}

namespace {

int32_t g_hijackInitCount = 0;

int32_t nativeHijackBootTrack() {
    ++g_hijackInitCount;
    return 1;
}

} // namespace

YK_TEST(legacy_version_and_std_internal_native_rejection) {
    yk_vm_install();

    // 1. 旧版无契约字节码（0.17）必须被干净拒绝并返回 YK_ERR_BAD_BYTECODE
    {
        const std::string simpleSrc = "internal fun main(): Int = 7\n";
        YkCompileOptions opts{};
        opts.module_name = "ver_probe";
        opts.file_path = "VerProbe.yk";
        opts.source_utf8 = simpleSrc.data();
        opts.source_len = simpleSrc.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile(&opts), yk_compile_result_destroy);
        YK_ASSERT_TRUE(res && yk_compile_succeeded(res.get()));
        size_t sz = 0;
        const uint8_t* ptr = yk_compile_output_bytes(res.get(), &sz);
        std::vector<uint8_t> legacyYkb(ptr, ptr + sz);
        YK_ASSERT_TRUE(legacyYkb.size() > 8u);
        // 校验当前产物头版本号，再篡改为旧 0.17
        YK_ASSERT_EQ(legacyYkb[4], YK_YKB_FORMAT_MAJOR);
        YK_ASSERT_EQ(legacyYkb[5], 0u);
        YK_ASSERT_EQ(legacyYkb[6], 0u);
        YK_ASSERT_EQ(legacyYkb[7], 0u);
        legacyYkb[4] = 0u;
        legacyYkb[5] = 0u;
        legacyYkb[6] = 17u;
        legacyYkb[7] = 0u;

        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        yk_space_register_std_natives(sp.get());
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp.get(), legacyYkb.data(), legacyYkb.size(), nullptr, 0u), YK_ERR_BAD_BYTECODE);
        YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "version");
    }

    // 2. 内部同步与挂起原语都只允许 std 绑定，两个后端均须在初始化之前拒绝
    for (const std::string decl : {"@Native(\"yk.print\") internal fun illegal(s: String)", "@Native(\"yk.coro.pause\") internal suspend fun illegal(ms: Long)"}) {
        const std::string hijackSrc = R"(
@Native("bindings.hijack_boot")
internal fun trackBoot(): Int

)" + decl + R"(

internal val bootGuard: Int = trackBoot()
internal fun main(): Int = bootGuard
)";
        TempDirGuard tmp("std_hijack");
        fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
        fs::path yaniExe = binDir / "yani.exe";
        writeLfFile(tmp.dir / "hijack_mod/yaniko.module.yaml", "name: hijack_mod\n");
        writeLfFile(tmp.dir / "hijack_mod/src/Main.yk", hijackSrc);
        fs::path outDir = tmp.dir / "out";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "hijack_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "hijack_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);

        for (bool isAot : {false, true}) {
            g_hijackInitCount = 0;
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            YK_ASSERT_EQ(yk_space_register_std_natives(sp.get()), YK_OK);
            YK_ASSERT_EQ(yk_space_register_std_natives(sp.get()), YK_OK);
            YK_ASSERT_EQ(yk::bind_native<&nativeHijackBootTrack>(sp.get(), "yk.coro.pause"), YK_ERR_INVALID_ARG);
            YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "cannot overwrite");
            YK_ASSERT_EQ(yk::bind_native<&nativeHijackBootTrack>(sp.get(), "bindings.hijack_boot"), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), isAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            fs::path modPath = outDir / (isAot ? "hijack_mod.ykn" : "hijack_mod.ykb");
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), modPath.string().c_str(), nullptr, 0u), YK_ERR_BAD_MODULE);
            YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "internal std runtime primitive");
            YK_ASSERT_EQ(g_hijackInitCount, 0);
        }
    }
}

YK_TEST(native_val_compile_time_checks_and_struct_accessor_contracts) {
    auto expectCompileFail = [&](const char* tag, const std::string& src, const std::string& expectedSubstr) {
        DiagnosticEngine diag(tag);
        (void)checkWithStd("nv_mod", tag, {{"nv_mod", tag, false, true, src}}, diag);
        YK_ASSERT_TRUE(diag.hasErrors());
        bool matched = false;
        for (const auto& it : diag.items()) {
            if (it.message.find(expectedSubstr) != std::string::npos) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            throw test::TestFailure(std::string(tag) + ": expected '" + expectedSubstr + "', got '" + diag.items().front().message + "'");
        }
    };

    // 1. @Native val 语法与修饰符编译期拒绝矩阵
    expectCompileFail("NativeVar.yk", "@Native(\"h.v\") internal var x: Int", "only top-level 'val' is supported");
    expectCompileFail("NativeValInit.yk", "@Native(\"h.v\") internal val x: Int = 1", "must not have an initializer");
    expectCompileFail("NativeConstVal.yk", "@Native(\"h.v\") internal const val x: Int = 1", "@Native");
    expectCompileFail("NativeLateinit.yk", "@Native(\"h.v\") internal lateinit var x: String", "@Native");
    expectCompileFail("NativeDelegated.yk", "internal class D { internal operator fun getValue(): Int = 1 }\n@Native(\"h.v\") internal val x: Int by D()", "property delegation");
    expectCompileFail("NativeNoType.yk", "@Native(\"h.v\") internal val x", "explicit type");
    expectCompileFail("NativeTypeParamVal.yk", "@Native(\"h.v\") internal val <T> x: T", "type parameters");
    expectCompileFail("NativeUnitVal.yk", "@Native(\"h.v\") internal val x: Unit", "unsupported type");
    expectCompileFail("NativeExtProp.yk", "@Native(\"h.v\") internal val String.x: Int\n    get() = 1", "@Native");

    // 2. 非顶层位置使用 @Native 必须全部报错
    expectCompileFail("InClassBody.yk", "public class C {\n    @Native(\"h.v\") public val x: Int = 1\n}", "@Native");
    expectCompileFail("InStructBody.yk", "public struct S(public val a: Int) {\n    @Native(\"h.v\") public val x: Int = 1\n}", "@Native");
    expectCompileFail("InObjectBody.yk", "internal object O {\n    @Native(\"h.v\") internal val x: Int = 1\n}", "@Native");
    expectCompileFail("InCompanion.yk", "public class C {\n    internal companion {\n        @Native(\"h.v\") internal val x: Int = 1\n    }\n}", "@Native");
    expectCompileFail("InInterface.yk", "public interface I {\n    @Native(\"h.v\") internal val x: Int\n}", "@Native");
    expectCompileFail("InCtorParam.yk", "public class C(@Native(\"h.v\") public val x: Int)", "@Native");
    expectCompileFail("InLocalVal.yk", "internal fun f(): Int { @Native(\"h.v\") val x: Int = 1; return x }", "@Native");

    // 3. @Native val 引用非 public 自定义类型或重名冲突必须全部报错
    expectCompileFail("InternalStructVal.yk", "internal struct S(internal val x: Int)\n@Native(\"h.v\") internal val v: S", "non-public type");
    expectCompileFail("PrivateClassVal.yk", "private class C(internal val x: Int)\n@Native(\"h.v\") internal val v: C", "non-public type");
    expectCompileFail("NullableInternalVal.yk", "internal struct S(internal val x: Int)\n@Native(\"h.v\") internal val v: S?", "non-public type");
    expectCompileFail("ArrayInternalVal.yk", "internal class C(internal val x: Int)\n@Native(\"h.v\") internal val v: Array<C>", "non-public type");
    expectCompileFail("InlineArrayInternalVal.yk", "internal struct S(internal val x: Int)\n@Native(\"h.v\") internal val v: InlineArray<S, 2>", "non-public type");
    expectCompileFail("FnInternalVal.yk", "internal struct S(internal val x: Int)\n@Native(\"h.v\") internal val v: (S) -> Int", "non-public type");
    expectCompileFail("DupValAndFun.yk", "@Native(\"h.dup\") internal val a: Int\n@Native(\"h.dup\") internal fun b(): Int", "conflicting @Native");
    expectCompileFail("DupValAndVal.yk", "@Native(\"h.dup\") internal val a: Int\n@Native(\"h.dup\") internal val b: String", "conflicting @Native");
    expectCompileFail("DupValSameType.yk", "@Native(\"h.dup\") internal val a: Int\n@Native(\"h.dup\") internal val b: Int", "conflicting @Native");
    expectCompileFail("CyclicInferredGlobals.yk", "internal val a = b\ninternal val b = a", "cyclic");

    // 4. 合法 @Native val 契约输出及 public struct 存储属性导出 getter/setter 校验
    const std::string okSrc = R"(
public struct BoundedCounter(public var count: Int, private val limit: Int) {
    public val remaining: Int
        get() = limit - count
}

public class AppConfig(public val title: String, public var port: Int)

@Native("nv.cfg")
public val CONFIG: AppConfig

@Native("nv.counter")
private val COUNTER: BoundedCounter
)";
    DiagnosticEngine okDiag("OkNativeVal.yk");
    HirModule mod = checkWithStd("nv_ok", "OkNativeVal.yk", {{"nv_ok", "OkNativeVal.yk", false, true, okSrc}}, okDiag);
    if (okDiag.hasErrors()) {
        throw test::TestFailure(okDiag.items().front().message);
    }

    YK_ASSERT_EQ(mod.nativeRequirements.size(), 2u);
    YK_ASSERT_EQ(mod.nativeRequirements[0].name, std::string("nv.cfg"));
    YK_ASSERT_TRUE(mod.nativeRequirements[0].isVal);
    YK_ASSERT_TRUE(mod.nativeRequirements[0].paramTypeSigs.empty());
    YK_ASSERT_EQ(mod.nativeRequirements[0].retTypeSig, std::string("nv_ok.AppConfig"));
    YK_ASSERT_EQ(mod.nativeRequirements[1].name, std::string("nv.counter"));
    YK_ASSERT_TRUE(mod.nativeRequirements[1].isVal);
    YK_ASSERT_EQ(mod.nativeRequirements[1].retTypeSig, std::string("nv_ok.BoundedCounter"));

    const HostTypeContract* bc = nullptr;
    for (const auto& ht : mod.hostTypeContracts) {
        if (ht.qualifiedName == "nv_ok.BoundedCounter") {
            bc = &ht;
            break;
        }
    }
    YK_ASSERT_TRUE(bc != nullptr);
    YK_ASSERT_EQ(bc->props.size(), 2u);
    for (const auto& p : bc->props) {
        YK_ASSERT_TRUE(!p.getterSymbolKey.empty());
        if (p.name == "count") {
            YK_ASSERT_TRUE(p.hasPublicSetter && !p.setterSymbolKey.empty());
        } else if (p.name == "remaining") {
            YK_ASSERT_TRUE(!p.hasPublicSetter && p.setterSymbolKey.empty());
        }
    }
}

namespace {

std::vector<std::string> g_stageStageTrace;

void stageRecordStage(std::string_view step) {
    g_stageStageTrace.emplace_back(step);
}

} // namespace

YK_TEST(multifile_three_stage_order_and_unready_global_panics) {
    yk_vm_install();

    // 1. 多文件三阶段顺序验证：即便以逆序传入文件，Stage ② 也必须先按文件路径字典序与文件内声明序物化全部 @Native val，随后 Stage ③ 再按同样顺序初始化普通顶层变量（且 Stage ③ 早前文件可合法读取较后文件的 @Native val）
    {
        const std::string fileZ = R"(
@Native("stage.trace")
internal fun recordTrace(step: String)

public class Token(public val tag: String, public val weight: Int) {
    init {
        recordTrace("stage2:" + tag)
    }
}

@Native("stage.z1")
internal val Z_TOK_1: Token

@Native("stage.z2")
internal val Z_TOK_2: Token

internal val zOrd1: Int = runZ1()
internal fun runZ1(): Int {
    recordTrace("stage3:z1:" + A_TOK_1.tag + ":" + Z_TOK_2.tag)
    return A_TOK_1.weight + Z_TOK_2.weight
}
)";
        const std::string fileA = R"(
@Native("stage.a1")
internal val A_TOK_1: Token

@Native("stage.a2")
internal val A_TOK_2: Token

// 在 a_first.yk 的 Stage ③ 中直接读取 z_last.yk 的 @Native val（Stage ② 已全部完成，必须合法就绪）
internal val aOrd1: Int = runA1()
internal val aOrd2: Int = runA2()

internal fun runA1(): Int {
    recordTrace("stage3:a1:" + Z_TOK_1.tag)
    return A_TOK_1.weight + Z_TOK_1.weight
}

internal fun runA2(): Int {
    recordTrace("stage3:a2:" + A_TOK_2.tag)
    return aOrd1 + A_TOK_2.weight
}

internal fun main(): Int = aOrd2 + zOrd1
)";

        TempDirGuard tmp("stage_order");
        fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
        fs::path yaniExe = binDir / "yani.exe";
        writeLfFile(tmp.dir / "ord_mod/yaniko.module.yaml", "name: ord_mod\n");
        writeLfFile(tmp.dir / "ord_mod/src/z_last.yk", fileZ);
        writeLfFile(tmp.dir / "ord_mod/src/a_first.yk", fileA);
        fs::path outDir = tmp.dir / "out";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "ord_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "ord_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);

        // 同时验证内存编译 API 逆序传入 files 数组时的字节码产物
        YkSourceFile revFiles[2] = {
            {"src/z_last.yk", fileZ.data(), fileZ.size()},
            {"src/a_first.yk", fileA.data(), fileA.size()},
        };
        YkCompileModuleOptions memOpts{"ord_mod", revFiles, 2u, nullptr, 0u, YK_COMPILE_BYTECODE, YK_ARCH_X64};
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> memRes(yk_compile_module(&memOpts), yk_compile_result_destroy);
        YK_ASSERT_TRUE(memRes && yk_compile_succeeded(memRes.get()));
        size_t memSz = 0;
        const uint8_t* memPtr = yk_compile_output_bytes(memRes.get(), &memSz);

        for (int variant = 0; variant < 3; ++variant) {
            g_stageStageTrace.clear();
            bool isAot = (variant == 1);
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            yk_space_register_std_natives(sp.get());
            YK_ASSERT_EQ(yk::bind_native<&stageRecordStage>(sp.get(), "stage.trace"), YK_OK);
            // 以打乱的顺序向 space 注册延迟构造计划，验证运行时仍严格按模块声明序物化
            YK_ASSERT_EQ(yk::provide_construct_args(sp.get(), "stage.z2", "ord_mod.Token", "Z2", 40), YK_OK);
            YK_ASSERT_EQ(yk::provide_construct_args(sp.get(), "stage.a2", "ord_mod.Token", "A2", 20), YK_OK);
            YK_ASSERT_EQ(yk::provide_construct_args(sp.get(), "stage.z1", "ord_mod.Token", "Z1", 30), YK_OK);
            YK_ASSERT_EQ(yk::provide_construct_args(sp.get(), "stage.a1", "ord_mod.Token", "A1", 10), YK_OK);

            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), isAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            if (variant == 2) {
                YK_ASSERT_EQ(yk_space_load_module(sp.get(), memPtr, memSz, nullptr, 0u), YK_OK);
            } else {
                fs::path modPath = outDir / (isAot ? "ord_mod.ykn" : "ord_mod.ykb");
                YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), modPath.string().c_str(), nullptr, 0u), YK_OK);
            }

            const std::vector<std::string> expectedOrder = {"stage2:A1", "stage2:A2", "stage2:Z1", "stage2:Z2", "stage3:a1:Z1", "stage3:a2:A2", "stage3:z1:A1:Z2"};
            YK_ASSERT_EQ(g_stageStageTrace.size(), expectedOrder.size());
            for (size_t i = 0; i < expectedOrder.size(); ++i) {
                YK_ASSERT_EQ(g_stageStageTrace[i], expectedOrder[i]);
            }

            int32_t ret = 0;
            YK_ASSERT_EQ(yk_space_call_main(sp.get(), "ord_mod", &ret), YK_OK);
            // aOrd1 = 10 + 30 = 40, aOrd2 = 40 + 20 = 60, zOrd1 = 10 + 40 = 50 => 110
            YK_ASSERT_EQ(ret, 110);
        }
    }

    // 2. 直接与间接未初始化顶层读写及循环依赖在 VM 与 AOT 双模式下均统一触发运行期确定性 panic
    struct UnreadyCase {
        const char* tag;
        std::string src;
        bool useDeferredConstruct;
        const char* expectedErrSubstr;
    };
    const std::vector<UnreadyCase> panicCases = {
        {
            "direct_forward_inferred",
            "internal val early = late\ninternal val late = 42\ninternal fun main(): Int = early\n",
            false,
            "top-level variable 'late' referenced before initialization",
        },
        {
            "indirect_forward_read_via_fn",
            "internal fun readLate(): Int = late\ninternal val early: Int = readLate()\ninternal val late: Int = 99\ninternal fun main(): Int = early\n",
            false,
            "top-level variable 'late' referenced before initialization",
        },
        {
            "indirect_forward_write_before_decl",
            "internal fun writeLate(): Int { lateVar = 7; return 1 }\ninternal val early: Int = writeLate()\ninternal var lateVar: Int = 3\ninternal fun main(): Int = lateVar\n",
            false,
            "top-level variable 'lateVar' referenced before initialization",
        },
        {
            "lateinit_read_before_decl_point",
            "internal fun peekLv(): String = lv\ninternal val early: String = peekLv()\ninternal lateinit var lv: String\ninternal fun main(): Int = early.length\n",
            false,
            "top-level variable 'lv' referenced before initialization",
        },
        {
            "lateinit_read_after_decl_point_uses_lateinit_message",
            "internal lateinit var lv: String\ninternal val afterDecl: String = lv\ninternal fun main(): Int = afterDecl.length\n",
            false,
            "lateinit property 'lv' has not been initialized",
        },
        {
            "self_referential_top_level_initializer",
            "internal fun readA(): Int = a\ninternal val a: Int = readA() + 1\ninternal fun main(): Int = a\n",
            false,
            "top-level variable 'a' referenced during its own initialization",
        },
        {
            "cyclic_top_level_initializers",
            "internal fun readA(): Int = a\ninternal fun readB(): Int = b\ninternal val a: Int = readB()\ninternal val b: Int = readA()\ninternal fun main(): Int = a\n",
            false,
            "top-level variable 'b' referenced before initialization",
        },
        {
            "stage2_ctor_reads_later_native_val",
            "public class Box(public val x: Int) {\n    init {\n        val leak = SECOND.x\n    }\n}\n@Native(\"p.first\") internal val FIRST: Box\n@Native(\"p.second\") internal val SECOND: Box\ninternal fun main(): Int = FIRST.x\n",
            true,
            "top-level variable 'SECOND' referenced before initialization",
        },
        {
            "stage2_ctor_reads_stage3_ordinary_val",
            "public class Box(public val x: Int) {\n    init {\n        val leak = ordinaryVal\n    }\n}\n@Native(\"p.first\") internal val FIRST: Box\n@Native(\"p.second\") internal val SECOND: Box\ninternal val ordinaryVal: Int = "
            "123\ninternal fun main(): Int = FIRST.x\n",
            true,
            "top-level variable 'ordinaryVal' referenced before initialization",
        },
    };

    TempDirGuard tmp("unready_cases");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";

    for (const auto& tc : panicCases) {
        fs::path modDir = tmp.dir / tc.tag;
        fs::path outDir = tmp.dir / (std::string(tc.tag) + "_out");
        writeLfFile(modDir / "yaniko.module.yaml", std::string("name: ") + tc.tag + "\n");
        writeLfFile(modDir / "src/Main.yk", tc.src);
        ProcOut bBc = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + modDir.wstring() + L"\" --out \"" + outDir.wstring() + L"\"");
        if (bBc.exitCode != 0) {
            throw test::TestFailure(std::string(tc.tag) + " bytecode build failed: " + bBc.err);
        }
        ProcOut bAot = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + modDir.wstring() + L"\" --out \"" + outDir.wstring() + L"\"");
        if (bAot.exitCode != 0) {
            throw test::TestFailure(std::string(tc.tag) + " aot build failed: " + bAot.err);
        }

        for (bool isAot : {false, true}) {
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            yk_space_register_std_natives(sp.get());
            if (tc.useDeferredConstruct) {
                std::string boxType = std::string(tc.tag) + ".Box";
                YK_ASSERT_EQ(yk::provide_construct_args(sp.get(), "p.first", boxType.c_str(), 1), YK_OK);
                YK_ASSERT_EQ(yk::provide_construct_args(sp.get(), "p.second", boxType.c_str(), 2), YK_OK);
            }
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), isAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            fs::path modPath = outDir / (std::string(tc.tag) + (isAot ? ".ykn" : ".ykb"));
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), modPath.string().c_str(), nullptr, 0u), YK_ERR_PANIC);
            std::string err = yk_space_last_error(sp.get());
            if (err.find(tc.expectedErrSubstr) == std::string::npos) {
                throw test::TestFailure(std::string(tc.tag) + (isAot ? " [AOT]" : " [VM]") + ": expected '" + tc.expectedErrSubstr + "', got '" + err + "'");
            }
            // 失败后模块必须已从活跃表回滚
            int32_t dummy = 0;
            YK_ASSERT_EQ(yk_space_call_main(sp.get(), tc.tag, &dummy), YK_ERR_NOT_FOUND);
        }
    }
}

YK_TEST(plugin_hidden_context_host_direct_call_rejection) {
    yk_vm_install();

    const std::string src = R"(
public annotation class Trace
public fun context(): Int = 7
public fun enter(v: Int) {}
public fun leave(v: Int) {}

public class CtxWidget(public val base: Int) {
    public fun plainAdd(x: Int): Int = base + x

    @Trace
    public fun tracedAdd(x: Int): Int = base + x

    public fun callTracedInsideModule(x: Int): Int = tracedAdd(x)
}

internal fun main(): Int = 0
)";

    TempDirGuard tmp("ctx_host_reject");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";
    std::wstring pluginFlag = L"--plugin=" + (binDir / "yk_plugin_context.dll").wstring();

    writeLfFile(tmp.dir / "ctx_mod/yaniko.module.yaml", "name: ctx_mod\n");
    writeLfFile(tmp.dir / "ctx_mod/src/Main.yk", src);
    fs::path outDir = tmp.dir / "out";
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + pluginFlag + L"\" \"" + (tmp.dir / "ctx_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + pluginFlag + L"\" \"" + (tmp.dir / "ctx_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);

    for (bool isAot : {false, true}) {
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        yk_space_register_std_natives(sp.get());
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), isAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        fs::path modPath = outDir / (isAot ? "ctx_mod.ykn" : "ctx_mod.ykb");
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), modPath.string().c_str(), nullptr, 0u), YK_OK);

        // 未被插件加隐藏 $context 的主构造器与普通方法可正常由宿主调用
        void* obj = nullptr;
        const char* p1[1] = {"Int"};
        int32_t baseArg = 25;
        YK_ASSERT_EQ(yk_space_construct(sp.get(), "ctx_mod.CtxWidget", 1u, p1, &baseArg, &obj), YK_OK);
        YK_ASSERT_TRUE(obj != nullptr);
        yk_root_add(sp.get(), obj);

        int32_t xArg = 5;
        int32_t plainOut = 0;
        YK_ASSERT_EQ(yk_space_call_method(sp.get(), "ctx_mod.CtxWidget", obj, "plainAdd", 1u, p1, "Int", &xArg, &plainOut), YK_OK);
        YK_ASSERT_EQ(plainOut, 30);

        // 模块内经编译器自动注入 $context 的桥接调用正常工作，而被插件注入隐藏 $context 的方法由宿主直接裸调时必须被干净拒绝（绝不错位破坏参数）
        int32_t insideOut = 0;
        YK_ASSERT_EQ(yk_space_call_method(sp.get(), "ctx_mod.CtxWidget", obj, "callTracedInsideModule", 1u, p1, "Int", &xArg, &insideOut), YK_OK);
        YK_ASSERT_EQ(insideOut, 30);

        int32_t tracedOut = 0;
        YK_ASSERT_EQ(yk_space_call_method(sp.get(), "ctx_mod.CtxWidget", obj, "tracedAdd", 1u, p1, "Int", &xArg, &tracedOut), YK_ERR_INVALID_ARG);
        YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "compiler plugin hidden context");

        yk_root_remove(sp.get(), obj);
    }
}

YK_TEST(native_handle_frontend_ctor_prohibition_and_anyref_semantics) {
    yk_vm_install();

    auto expectCompileError = [](const std::string& code, const std::string& expectedSubstr) {
        YkCompileOptions opts{};
        opts.module_name = "nh_bad";
        opts.file_path = "Main.yk";
        opts.source_utf8 = code.c_str();
        opts.source_len = code.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        YkCompileResult* res = yk_compile(&opts);
        YK_ASSERT_TRUE(res != nullptr);
        YK_ASSERT_EQ(yk_compile_succeeded(res), 0);
        std::string allMsgs;
        size_t n = yk_compile_diag_count(res);
        for (size_t i = 0; i < n; ++i) {
            const YkDiagnostic* d = yk_compile_diag_at(res, i);
            if (d != nullptr && d->message != nullptr) {
                allMsgs += d->message;
                allMsgs += "\n";
            }
        }
        yk_compile_result_destroy(res);
        YK_ASSERT_CONTAINS(allMsgs, expectedSubstr);
    };

    expectCompileError("internal fun main(): Int { val h = NativeHandle(); return 0 }\n", "type 'NativeHandle' has no accessible constructor");
    expectCompileError("internal fun main(): Int { val h = std.NativeHandle(); return 0 }\n", "type 'NativeHandle' has no accessible constructor");
    expectCompileError("internal fun main(): Int { val f = ::NativeHandle; return 0 }\n", "type 'NativeHandle' has no accessible constructor");

    const std::string validSrc = R"(
import std.NativeHandle

@Native("nh.make")
internal fun makeHandle(seed: Int): NativeHandle

@Native("nh.read")
internal fun readHandle(h: NativeHandle): Int

public fun exerciseNativeHandle(): String {
    val h1: NativeHandle = makeHandle(11)
    val h2: std.NativeHandle = makeHandle(22)
    val optNull: NativeHandle? = null
    val optSome: NativeHandle? = h1

    val a1: AnyRef = h1
    val a2: AnyRef = h2
    if (!(a1 is NativeHandle) || (optNull is NativeHandle)) {
        return "bad_is"
    }
    val back: NativeHandle = a1 as NativeHandle
    if (back !== h1 || back != h1 || h1 == h2 || h1 === h2 || a1 == a2 || !(a1 == h1) || optSome != h1 || optNull == h1) {
        return "bad_eq"
    }
    if (h1.hashCode() != a1.hashCode() || h1.hashCode() == 0) {
        return "bad_hash"
    }
    val s1 = h1.toString()
    val sa = a1.toString()
    if (s1 != sa || s1.length <= 13 || s1.encodeToUtf8().decodeToUtf8(0, 13) != "NativeHandle@") {
        return "bad_str:" + s1
    }

    val list = ArrayList<NativeHandle>()
    list.add(h1)
    list.add(h2)
    val map = HashMap<NativeHandle, Int>()
    map[h1] = 100
    map[h2] = 200
    val total = readHandle(list[0]) + readHandle(list[1]) + (map[h1] ?: 0) + (map[h2] ?: 0)
    return s1.encodeToUtf8().decodeToUtf8(0, 13) + total.toString()
}

internal fun main(): Int = 0
)";

    TempDirGuard tmp("nh_unit");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";
    writeLfFile(tmp.dir / "nh_mod/yaniko.module.yaml", "name: nh_mod\n");
    writeLfFile(tmp.dir / "nh_mod/src/Main.yk", validSrc);
    fs::path outDir = tmp.dir / "out";
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "nh_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "nh_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);

    struct DummyHandleObj {
        int32_t seed;
        int* freed;
    };
    static int s_freedHandles = 0;
    s_freedHandles = 0;

    struct NhCallbacks {
        static YkNativeHandle* make(YkSpace* sp, int32_t seed) {
            auto* d = new DummyHandleObj{seed, &s_freedHandles};
            YkFinalizerFn fin = +[](void* raw) noexcept {
                auto* p = static_cast<DummyHandleObj*>(raw);
                if (p != nullptr) {
                    if (p->freed != nullptr) {
                        ++(*p->freed);
                    }
                    delete p;
                }
            };
            return yk_native_handle_new(sp, yk::native_type_tag<DummyHandleObj>(), d, fin);
        }

        static int32_t read(YkSpace* sp, YkNativeHandle* h) {
            auto* d = yk::get_native_handle<DummyHandleObj>(sp, h);
            return d != nullptr ? d->seed : -999;
        }
    };

    for (bool isAot : {false, true}) {
        int beforeFreed = s_freedHandles;
        {
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            YK_ASSERT_EQ(yk_space_get_external_enabled(sp.get()), 0);
            yk_space_register_std_natives(sp.get());
            YK_ASSERT_EQ(yk::bind_native<&NhCallbacks::make>(sp.get(), "nh.make"), YK_OK);
            YK_ASSERT_EQ(yk::bind_native<&NhCallbacks::read>(sp.get(), "nh.read"), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), isAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            fs::path modPath = outDir / (isAot ? "nh_mod.ykn" : "nh_mod.ykb");
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), modPath.string().c_str(), nullptr, 0u), YK_OK);

            YkString* outStr = nullptr;
            YK_ASSERT_EQ(callExport0(sp.get(), "nh_mod", "exerciseNativeHandle", "String", &outStr), YK_OK);
            YK_ASSERT_TRUE(outStr != nullptr);
            YK_ASSERT_EQ(std::string(yk_string_data(outStr), yk_string_len(outStr)), "NativeHandle@333");
        }
        YK_ASSERT_EQ(s_freedHandles - beforeFreed, 2);
    }
}

YK_TEST(host_closure_signature_ownership_and_active_capture) {
    struct Context {
        YkClosure* closure = nullptr;
        int cleanups = 0;
    } ctx;
    yk::Space owner;
    yk::Space other;
    auto identity = owner.closure<float(float)>([](float x) { return x; });
    auto answer = owner.closure<float()>([]() { return 42; });
    YK_ASSERT_EQ(identity(42), 42.0f);
    YK_ASSERT_EQ(answer(), 42.0f);
    float out = 0.0f;
    const YkHostFuncSig float0Sig{0u, 0u, nullptr, "Float"};
    YK_ASSERT_EQ(yk_closure_call(other, answer, &float0Sig, nullptr, &out), YK_ERR_INVALID_ARG);
    YK_ASSERT_EQ(out, 0.0f);

    YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    auto call = [](YkSpace* space, void* data, const void* const*, uint32_t, void*, void* ret) {
        auto& capture = *static_cast<Context*>(data);
        yk_root_remove(space, capture.closure);
        yk_gc_collect(space);
        *static_cast<int32_t*>(ret) = capture.cleanups;
    };
    auto cleanup = [](void* data) { ++static_cast<Context*>(data)->cleanups; };
    YK_ASSERT_EQ(yk_closure_from_host(owner, &sig, call, &ctx, cleanup, 0u, nullptr, &ctx.closure), YK_OK);
    yk_root_add(owner, ctx.closure);
    int32_t during = -1;
    YK_ASSERT_EQ(yk_closure_call(owner, ctx.closure, &sig, nullptr, &during), YK_OK);
    YK_ASSERT_EQ(during, 0);
    yk_gc_collect(owner);
    YK_ASSERT_EQ(ctx.cleanups, 1);
}

YK_TEST(native_callback_frontend_validation_and_permission_guards) {
    yk_vm_install();

    auto expectCompileError = [](const std::string& code, const std::string& expectedSubstr) {
        for (YkCompileMode mode : {YK_COMPILE_BYTECODE, YK_COMPILE_C11}) {
            YkCompileOptions opts{};
            opts.module_name = "cb_bad";
            opts.file_path = "Main.yk";
            opts.source_utf8 = code.c_str();
            opts.source_len = code.size();
            opts.mode = mode;
            opts.arch = YK_ARCH_X64;
            YkCompileResult* res = yk_compile(&opts);
            YK_ASSERT_TRUE(res != nullptr);
            YK_ASSERT_EQ(yk_compile_succeeded(res), 0);
            std::string allMsgs;
            size_t n = yk_compile_diag_count(res);
            for (size_t i = 0; i < n; ++i) {
                const YkDiagnostic* d = yk_compile_diag_at(res, i);
                if (d != nullptr && d->message != nullptr) {
                    allMsgs += d->message;
                    allMsgs += "\n";
                }
            }
            yk_compile_result_destroy(res);
            YK_ASSERT_CONTAINS(allMsgs, expectedSubstr);
        }
    };

    // 1. 禁止直接构造 NativeCallback 或访问 std 内部原语
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val c = NativeCallback<(Int) -> Int>(0L.toNInt()); return 0 }\n", "has no accessible constructor");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val f = ::NativeCallback; return 0 }\n", "has no accessible constructor");
    expectCompileError("import std.ffi.NativeCallback as Callback\ninternal fun main() { val f = ::Callback }\n", "has no accessible constructor");
    expectCompileError("import std.ffi.*\ninternal typealias Callback = NativeCallback<(Int) -> Int>\ninternal suspend fun main() { val c = Callback(\"fake\") }\n", "has no accessible constructor");
    expectCompileError("import std.ffi.*\ninternal typealias Callback = NativeCallback<(Int) -> Int>\ninternal fun main() { val f: (AnyRef) -> Callback = ::Callback }\n", "has no accessible constructor");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val h = rawNativeCallbackAlloc({ x: Int -> x }, false); return 0 }\n", "only accessible inside module 'std'");

    DiagnosticEngine nameDiag("Names.yk");
    checkWithStd("names", "Names.yk", {{"names", "Names.yk", false, true, "internal class NativeCallback(internal val id: Int)\ninternal fun main() { val ctor: (Int) -> NativeCallback = ::NativeCallback }\n"}}, nameDiag);
    YK_ASSERT_FALSE(nameDiag.hasErrors());

    // 2. 非函数类型、可空函数类型、带接收者函数类型
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val c = nativeCallback(123); return 0 }\n", "requires a non-nullable function type");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val c: NativeCallback<Int>? = null; return 0 }\n", "requires a non-nullable function type");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val c: NativeCallback<AnyRef>? = null; return 0 }\n", "requires a non-nullable function type");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val f: ((Int) -> Int)? = null; val c = nativeCallback<((Int) -> Int)?>(f); return 0 }\n", "requires a non-nullable function type");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val c: NativeCallback<((Int) -> Int)?>? = null; return 0 }\n", "requires a non-nullable function type");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val rf: Int.() -> Int = { this + 1 }; val c = nativeCallback(rf); return 0 }\n", "does not support function types with receiver");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val rf: Int.() -> Int = { this + 1 }; val c = tryNativeCallback(rf); return 0 }\n", "does not support function types with receiver");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val c: NativeCallback<Int.() -> Int>? = null; return 0 }\n", "does not support function types with receiver");

    // 3. 非 @External 兼容参数或返回类型（String / class / enum / 可空值 / >16B struct / 含引用 struct / InlineArray / 闭包）
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val c = nativeCallback { s: String -> s.length }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val c = nativeCallback { x: Int -> \"str\" }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\ninternal class Box(internal val v: Int)\ninternal fun main(): Int { val c = nativeCallback { b: Box -> b.v }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\ninternal class Box(internal val v: Int)\ninternal fun main(): Int { val c = nativeCallback { x: Int -> Box(x) }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\ninternal enum Color { Red, Blue }\ninternal fun main(): Int { val c = nativeCallback { c: Color -> 0 }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\ninternal enum Color { Red, Blue }\ninternal fun main(): Int { val c = nativeCallback { x: Int -> Color.Red }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val c = nativeCallback { x: Int? -> 0 }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val c = nativeCallback { x: Int -> val r: Int? = x; r }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\ninternal struct Big24(internal val a: Long, internal val b: Long, internal val c: Long)\ninternal fun main(): Int { val c = nativeCallback { b: Big24 -> 0 }; return 0 }\n", "exceeds 16-byte limit");
    expectCompileError("import std.ffi.*\ninternal struct Big24(internal val a: Long, internal val b: Long, internal val c: Long)\ninternal fun main(): Int { val c = nativeCallback { x: Int -> Big24(1L, 2L, 3L) }; return 0 }\n",
                       "exceeds 16-byte limit");
    expectCompileError("import std.ffi.*\ninternal struct RefStruct(internal val s: String)\ninternal fun main(): Int { val c = nativeCallback { r: RefStruct -> 0 }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val c = nativeCallback { a: InlineArray<Int, 2> -> 0 }; return 0 }\n", "cannot pass 'InlineArray' by value");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val c = nativeCallback { f: (Int) -> Int -> 0 }; return 0 }\n", "external-compatible value type");

    // 4. 超过 24 参数上限
    expectCompileError("import std.ffi.*\ninternal fun main(): Int {\n"
                       "    val c = nativeCallback {\n"
                       "        p1: Int, p2: Int, p3: Int, p4: Int, p5: Int, p6: Int, p7: Int, p8: Int,\n"
                       "        p9: Int, p10: Int, p11: Int, p12: Int, p13: Int, p14: Int, p15: Int, p16: Int,\n"
                       "        p17: Int, p18: Int, p19: Int, p20: Int, p21: Int, p22: Int, p23: Int, p24: Int, p25: Int -> p1 + p25\n"
                       "    }\n"
                       "    return 0\n"
                       "}\n",
                       "exceeds maximum of 24 parameters");

    // 5. 未具象化的泛型类型参数 T（即使泛型函数/类未被实例化也必须在编译期拒绝）与未具象化函数引用 ::nativeCallback
    expectCompileError("import std.ffi.*\npublic fun <T> badGenericCb(fn: T): NativeCallback<T> = nativeCallback(fn)\ninternal fun main(): Int = 0\n", "unconstrained type parameter");
    expectCompileError("import std.ffi.*\npublic fun <T> badGenericParam(fn: (T) -> Int) = tryNativeCallback(fn)\ninternal fun main(): Int = 0\n", "unconstrained type parameter");
    expectCompileError("import std.ffi.*\npublic class BadHolder<T>(public var cb: NativeCallback<(T) -> Unit>? = null)\ninternal fun main(): Int = 0\n", "unconstrained type parameter");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val f = ::nativeCallback; return 0 }\n", "explicit external-compatible function type");
    expectCompileError("import std.ffi.*\ninternal fun main(): Int { val f = ::tryNativeCallback; return 0 }\n", "explicit external-compatible function type");

    // 6. nativeCallback 非 inline：裸非局部 return 必须在编译期拒绝
    expectCompileError("import std.ffi.*\ninternal fun outer(): Int { val cb = nativeCallback { x: Int -> return x }; cb.close(); return 0 }\ninternal fun main(): Int = outer()\n", "return");

    // 7. 正向边缘语法（具象化 ::nativeCallback 引用、泛型函数内具象签名、带标签 return@nativeCallback、发散 panic 归一为 Unit）与 external_enabled 权限守卫
    const std::string guardSrc = R"(
namespace cb_guard

import std.ffi.*

internal var gSavedCb: NativeCallback<(Int) -> Int>? = null

public fun <T> makeInGenericWithConcreteSig(tag: T): Boolean {
    val mk: ((Int) -> Int) -> NativeCallback<(Int) -> Int> = ::nativeCallback
    val cb1 = mk { x: Int ->
        if (x < 0) {
            return@mk 0
        }
        x + 1
    }
    val cb2 = nativeCallback { x: Int ->
        if (x < 0) {
            return@nativeCallback -1
        }
        x * 2
    }
    val cbPanic = nativeCallback { _: Int ->
        panic("never invoked")
    }
    val ok = (tag != null || tag == null) && cb1.address != 0L.toNInt() && cb2.address != 0L.toNInt() && cbPanic.address != 0L.toNInt() && cb1.address != cb2.address
    cbPanic.close()
    cb2.close()
    cb1.close()
    return ok
}

public fun runConcreteGenericEdges(): Boolean {
    return makeInGenericWithConcreteSig("ok") && makeInGenericWithConcreteSig(42)
}

public fun tryAllocWhenDisabled(): Int {
    val cb = nativeCallback { x: Int -> x + 1 }
    cb.close()
    return 1
}

public fun tryResultAllocWhenDisabled(): Int {
    val r = tryNativeCallback { x: Int -> x + 1 }
    return if (r.isOk()) 1 else 0
}

public fun stashOpenCallback(): NInt {
    val cb = nativeCallback { x: Int -> x + 10 }
    gSavedCb = cb
    return cb.address
}

public fun readStashedAddress(): NInt {
    return gSavedCb!!.address
}

public fun closeStashedCallback(): Boolean {
    val cb = gSavedCb
    gSavedCb = null
    cb?.close()
    return cb?.isClosed ?: false
}
)";

    TempDirGuard tmp("cb_unit");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";
    writeLfFile(tmp.dir / "cb_guard/yaniko.module.yaml", "name: cb_guard\n");
    writeLfFile(tmp.dir / "cb_guard/src/Main.yk", guardSrc);
    fs::path outDir = tmp.dir / "out";
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "cb_guard").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "cb_guard").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);

    for (bool isAot : {false, true}) {
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        YK_ASSERT_EQ(yk_space_get_external_enabled(sp.get()), 0);
        yk_space_register_std_natives(sp.get());
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), isAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        fs::path modPath = outDir / (isAot ? "cb_guard.ykn" : "cb_guard.ykb");
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), modPath.string().c_str(), nullptr, 0u), YK_OK);

        // 默认 external_enabled == 0 时，nativeCallback 与 tryNativeCallback 均必须立即 panic 拒绝
        int32_t outRc = 0;
        YK_ASSERT_EQ(callExport0(sp.get(), "cb_guard", "tryAllocWhenDisabled", "Int", &outRc), YK_ERR_PANIC);
        YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "external interop is disabled in this space");

        YK_ASSERT_EQ(callExport0(sp.get(), "cb_guard", "tryResultAllocWhenDisabled", "Int", &outRc), YK_ERR_PANIC);
        YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "external interop is disabled in this space");

        // 开启 external_enabled 后正常分配；随后关闭 external_enabled 时读取 cb.address 也必须拦截，而 close() 仍安全释放
        yk_space_set_external_enabled(sp.get(), 1);
        uint8_t edgesOk = 0;
        YK_ASSERT_EQ(callExport0(sp.get(), "cb_guard", "runConcreteGenericEdges", "Boolean", &edgesOk), YK_OK);
        YK_ASSERT_EQ(edgesOk, 1u);
        intptr_t addr = 0;
        YK_ASSERT_EQ(callExport0(sp.get(), "cb_guard", "stashOpenCallback", "NInt", &addr), YK_OK);
        YK_ASSERT_TRUE(addr != 0);

        yk_space_set_external_enabled(sp.get(), 0);
        intptr_t addrBlocked = 0;
        YK_ASSERT_EQ(callExport0(sp.get(), "cb_guard", "readStashedAddress", "NInt", &addrBlocked), YK_ERR_PANIC);
        YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "external interop is disabled in this space");

        uint8_t closedOk = 0;
        YK_ASSERT_EQ(callExport0(sp.get(), "cb_guard", "closeStashedCallback", "Boolean", &closedOk), YK_OK);
        YK_ASSERT_EQ(closedOk, 1u);
    }
}
