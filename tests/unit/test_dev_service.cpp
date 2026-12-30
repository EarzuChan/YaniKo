#include "module_support.hpp"

YK_TEST(compiler_h_api_stability_diagnostics_and_leak_free) {
    static_assert(YK_COMPILER_ABI_VERSION == 1u, "requires YK_COMPILER_ABI_VERSION == 1u");
    static_assert(YK_DEV_ABI_VERSION == 1u, "requires YK_DEV_ABI_VERSION == 1u");

    // 1. 非法编译选项不得抛出异常，且应返回带诊断的失败结果
    {
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> bad1(yk_compile(nullptr), yk_compile_result_destroy);
        YK_ASSERT_TRUE(bad1 != nullptr);
        YK_ASSERT_EQ(yk_compile_succeeded(bad1.get()), 0);
        YK_ASSERT_TRUE(yk_compile_diag_count(bad1.get()) >= 1u);
        const YkDiagnostic* d0 = yk_compile_diag_at(bad1.get(), 0u);
        YK_ASSERT_TRUE(d0 != nullptr && d0->is_error == 1 && d0->message != nullptr);
        YK_ASSERT_TRUE(yk_compile_diag_at(bad1.get(), 999u) == nullptr);
        size_t sz = 123u;
        YK_ASSERT_TRUE(yk_compile_output_bytes(bad1.get(), &sz) == nullptr);
        YK_ASSERT_EQ(sz, 0u);
    }

    // 2. 结构化诊断定位（文件、行号、列号、英文错误文本）
    {
        const std::string brokenSrc = "namespace bad_mod\n\npublic fun broken(): Int {\n    return \"not_an_int\"\n}\n";
        YkCompileOptions co{};
        co.module_name = "bad_mod";
        co.file_path = "BrokenFile.yk";
        co.source_utf8 = brokenSrc.data();
        co.source_len = brokenSrc.size();
        co.mode = YK_COMPILE_BYTECODE;
        co.arch = YK_ARCH_X64;
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile(&co), yk_compile_result_destroy);
        YK_ASSERT_TRUE(res != nullptr);
        YK_ASSERT_EQ(yk_compile_succeeded(res.get()), 0);
        YK_ASSERT_TRUE(yk_compile_diag_count(res.get()) >= 1u);
        const YkDiagnostic* d = yk_compile_diag_at(res.get(), 0u);
        YK_ASSERT_TRUE(d != nullptr);
        YK_ASSERT_EQ(std::string(d->file), "BrokenFile.yk");
        YK_ASSERT_EQ(d->line, 4u);
        YK_ASSERT_EQ(d->is_error, 1);
        YK_ASSERT_TRUE(std::string(d->message).size() > 0u);
    }

    // 3. 多模块内存编译（含 is_api 可见性传递与 C11 / Bytecode 双模式）及多次重复编译稳定性
    const std::string baseSrc = "namespace m_base\npublic struct PairVal(public val a: Int, public val b: Int)\npublic fun sumPair(p: PairVal): Int = p.a + p.b\n";
    const std::string midSrc = "namespace m_mid\nimport m_base.*\npublic fun makeAndSum(x: Int): Int = sumPair(PairVal(x, x * 2))\n";
    const std::string topSrc = "namespace m_top\nimport m_mid.*\npublic fun entryVal(): Int = makeAndSum(14)\n";

    YkSourceFile baseSf{"m_base.yk", baseSrc.data(), baseSrc.size()};
    YkSourceFile midSf{"m_mid.yk", midSrc.data(), midSrc.size()};
    YkSourceFile topSf{"m_top.yk", topSrc.data(), topSrc.size()};

    for (int iter = 0; iter < 64; ++iter) {
        YkCompileModuleOptions baseOpt{"m_base", &baseSf, 1u, nullptr, 0u, YK_COMPILE_BYTECODE, YK_ARCH_X64};
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> baseRes(yk_compile_module(&baseOpt), yk_compile_result_destroy);
        YK_ASSERT_TRUE(baseRes && yk_compile_succeeded(baseRes.get()) == 1);

        YkDepModule midDep{"m_base", 0, &baseSf, 1u};
        YkCompileModuleOptions midOpt{"m_mid", &midSf, 1u, &midDep, 1u, YK_COMPILE_BYTECODE, YK_ARCH_X64};
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> midRes(yk_compile_module(&midOpt), yk_compile_result_destroy);
        YK_ASSERT_TRUE(midRes && yk_compile_succeeded(midRes.get()) == 1);

        YkDepModule topDep{"m_mid", 0, &midSf, 1u};
        const YkCompileResult* linkedDeps[1] = {midRes.get()};
        YkCompileModuleOptions topOpt{"m_top", &topSf, 1u, &topDep, 1u, (iter % 2 == 0) ? YK_COMPILE_BYTECODE : YK_COMPILE_C11, YK_ARCH_X64};
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> topRes(yk_compile_linked(&topOpt, nullptr, 0u, linkedDeps), yk_compile_result_destroy);
        YK_ASSERT_TRUE(topRes && yk_compile_succeeded(topRes.get()) == 1);
        size_t outSz = 0u;
        YK_ASSERT_TRUE(yk_compile_output_bytes(topRes.get(), &outSz) != nullptr && outSz > 0u);
        if (iter % 2 == 1) {
            YK_ASSERT_TRUE(std::string(yk_compile_module_symbol(topRes.get())).find("yk_") == 0u);
        }
    }
}

YK_TEST(ykdev_const_val_inline_default_spec_and_shared_generic_judge) {
    yk_vm_install();

    TempDirGuard tmp("judge");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";

    const std::string libV1 = R"(
namespace j_lib

public interface Drawable {
    public fun draw(): String
}

public const val UNUSED_CONST: Int = 1
public const val MAX_SIZE: Int = 100
public const val AOT_CONST: Int = 7

public object Limits {
    public const val CAP: Int = 10
}

public class Panel(public val title: String) {
    public companion {
        public const val VER: Int = 1
    }
}

public inline fun unusedInline(x: Int): Int = x + 1
public inline fun appInline(s: String): String = "[v1:" + s + "]"
public inline fun aotInline(x: Int): Int = x * 2

public fun withDefault(a: Int, b: Int = 5): Int = a + b

public fun <T> valSpec(x: T): T = x

public fun helper(x: AnyRef): String = "any"

public fun <T: AnyRef> filterMatch(candidate: AnyRef, fallback: T): String {
    if (candidate is T) {
        return "hit1:" + helper(fallback)
    }
    return "miss1:" + helper(fallback)
}

public fun <A, B> checkPair(x: AnyRef): Boolean = x is A
)";

    const std::string appV1 = R"(
namespace j_app

import j_lib.*

public var appCounter: Int = 0

public fun runApp(): String {
    appCounter += 1
    val total = MAX_SIZE + Limits.CAP + Panel.VER + withDefault(3) + valSpec<Int>(4)
    return appInline(total.toString()) + "#c=" + appCounter.toString()
}
)";

    const std::string aotSrc = R"(
namespace j_aot

import j_lib.*

internal class MyWidget(public val tag: String) : Drawable {
    public override fun draw(): String = "W:" + tag
}

internal class OtherBox(public val id: Int)

public fun probeAotMatch(matchSelf: Boolean): String {
    val w = MyWidget("ok")
    val cand: AnyRef = if (matchSelf) w else OtherBox(1)
    val explicitDef = withDefault(10, 20)
    val pairOk = checkPair<MyWidget, OtherBox>(w)
    val fixed = AOT_CONST + aotInline(3) + valSpec<Int>(2) + explicitDef
    return filterMatch<MyWidget>(cand, w) + "|pair=" + pairOk.toString() + "|fix=" + fixed.toString()
}
)";

    // 先在磁盘上用 yani build --aot 编出 j_aot.ykn，同时用 yk_compile_module(YK_COMPILE_C11) 生成注册后立即销毁的 YkCompileResult
    writeLfFile(tmp.dir / "j_lib/yaniko.module.yaml", "name: j_lib\n");
    writeLfFile(tmp.dir / "j_lib/src/Lib.yk", libV1);
    writeLfFile(tmp.dir / "j_aot/yaniko.module.yaml", "name: j_aot\ndependencies:\n  j_lib:\n    path: ../j_lib\n");
    writeLfFile(tmp.dir / "j_aot/src/Aot.yk", aotSrc);
    fs::path aotOutDir = tmp.dir / "aot_out";
    ProcOut buildAot = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "j_aot").wstring() + L"\" --out \"" + aotOutDir.wstring() + L"\"");
    YK_ASSERT_EQ(buildAot.exitCode, 0);
    std::string aotYknPath = (aotOutDir / "j_aot.ykn").generic_string();

    auto makeLibVariant = [&](const std::string& unusedVal, const std::string& maxSize, const std::string& capVal, const std::string& verVal, const std::string& appInlPfx, const std::string& defB, const std::string& aotConst,
                              const std::string& extraOverload, const std::string& matchPfx, const std::string& pairExpr) {
        std::string s = "namespace j_lib\n\n"
                        "public interface Drawable {\n    public fun draw(): String\n}\n\n"
                        "public const val UNUSED_CONST: Int = " +
                        unusedVal + "\n" + "public const val MAX_SIZE: Int = " + maxSize + "\n" + "public const val AOT_CONST: Int = " + aotConst + "\n\n" + "public object Limits {\n    public const val CAP: Int = " + capVal + "\n}\n\n" +
                        "public class Panel(public val title: String) {\n    public companion {\n        public const val VER: Int = " + verVal + "\n    }\n}\n\n" + "public inline fun unusedInline(x: Int): Int = x + 999\n" +
                        "public inline fun appInline(s: String): String = \"[" + appInlPfx + ":\" + s + \"]\"\n" + "public inline fun aotInline(x: Int): Int = x * 2\n\n" + "public fun withDefault(a: Int, b: Int = " + defB +
                        "): Int = a + b\n\n" + "public fun <T> valSpec(x: T): T = x\n\n" + "public fun helper(x: AnyRef): String = \"any\"\n" + extraOverload + "\n" +
                        "public fun <T: AnyRef> filterMatch(candidate: AnyRef, fallback: T): String {\n"
                        "    if (candidate is T) {\n        return \"" +
                        matchPfx + "_hit:\" + helper(fallback)\n    }\n    return \"" + matchPfx + "_miss:\" + helper(fallback)\n}\n\n" + "public fun <A, B> checkPair(x: AnyRef): Boolean = " + pairExpr + "\n";
        return s;
    };

    for (int gcStress : {0, 1}) {
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        yk_space_set_gc_stress(sp.get(), gcStress);
        YK_ASSERT_EQ(yk_space_register_std_natives(sp.get()), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);

        YkDevSessionOptions sopt{};
        sopt.enable_file_watcher = 0;
        std::unique_ptr<YkDevSession, decltype(&yk_dev_session_destroy)> dev(yk_dev_session_create(sp.get(), &sopt), yk_dev_session_destroy);
        YK_ASSERT_TRUE(dev != nullptr);

        YkSourceFile libSf1{"j_lib.yk", libV1.data(), libV1.size()};
        YkDevModuleSpec libSpec{};
        libSpec.module_name = "j_lib";
        libSpec.memory_files = &libSf1;
        libSpec.memory_file_count = 1u;
        YK_ASSERT_EQ(yk_dev_add_bytecode_module(dev.get(), &libSpec), YK_OK);

        YkSourceFile appSf1{"j_app.yk", appV1.data(), appV1.size()};
        YkDevDepSpec appDep{"j_lib", 0};
        YkDevModuleSpec appSpec{};
        appSpec.module_name = "j_app";
        appSpec.memory_files = &appSf1;
        appSpec.memory_file_count = 1u;
        appSpec.deps = &appDep;
        appSpec.dep_count = 1u;
        YK_ASSERT_EQ(yk_dev_add_bytecode_module(dev.get(), &appSpec), YK_OK);

        YK_ASSERT_EQ(yk_dev_load_modules(dev.get()), YK_OK);
        YK_ASSERT_EQ(yk_dev_generation(dev.get()), 1u);

        // 装入 AOT 下游 j_aot.ykn 并注册其编译快照，随后立即销毁 YkCompileResult 验证无悬垂借用
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), aotYknPath.c_str(), nullptr, 0u), YK_OK);
        {
            YkSourceFile aotSf{"j_aot.yk", aotSrc.data(), aotSrc.size()};
            YkDepModule aotDepMod{"j_lib", 0, &libSf1, 1u};
            YkCompileModuleOptions aotCo{"j_aot", &aotSf, 1u, &aotDepMod, 1u, YK_COMPILE_C11, YK_ARCH_X64};
            YkCompileResult* aotRes = yk_compile_module(&aotCo);
            YK_ASSERT_TRUE(aotRes != nullptr && yk_compile_succeeded(aotRes) == 1);
            YkDevDepSpec aotDevDep{"j_lib", 0};
            YkDevAotModuleSpec aotSpec{"j_aot", aotRes, &aotDevDep, 1u};
            YK_ASSERT_EQ(yk_dev_register_aot_module(dev.get(), &aotSpec), YK_OK);
            yk_compile_result_destroy(aotRes);
        }

        auto callApp = [&]() {
            YkString* out = nullptr;
            YK_ASSERT_EQ(callExport0(sp.get(), "j_app", "runApp", "String", &out), YK_OK);
            return std::string(yk_string_data(out), yk_string_len(out));
        };
        auto callAot = [&](bool matchSelf) {
            uint8_t arg = matchSelf ? 1u : 0u;
            YkString* out = nullptr;
            YK_ASSERT_EQ(callExport(sp.get(), "j_aot", "probeAotMatch", {"Boolean"}, "String", &arg, &out), YK_OK);
            return std::string(yk_string_data(out), yk_string_len(out));
        };

        // 100 + 10 + 1 + 8 + 4 = 123
        YK_ASSERT_EQ(callApp(), "[v1:123]#c=1");
        // fixed = 7 + 6 + 2 + 30 = 45
        YK_ASSERT_EQ(callAot(true), "hit1:any|pair=true|fix=45");
        YK_ASSERT_EQ(callAot(false), "miss1:any|pair=true|fix=45");

        // 1. 相同内容重复通知为无操作（IDLE）
        YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &libSf1, 1u), YK_OK);
        const YkDevEvent* ev = nullptr;
        YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_IDLE);
        YK_ASSERT_EQ(yk_dev_generation(dev.get()), 1u);

        // 2. 修改未消费的 UNUSED_CONST 与 unusedInline：仅热替换 j_lib，不重编 j_app，也不拒绝 j_aot
        std::string libUnusedEdit = makeLibVariant("999", "100", "10", "1", "v1", "5", "7", "", "v2m", "x is A");
        // 先单独测试仅改 UNUSED_CONST + unusedInline（保持 filterMatch 原样，这样连 transition 都无需触发重编 j_app）
        {
            std::string onlyUnused = libV1;
            size_t pos = onlyUnused.find("UNUSED_CONST: Int = 1");
            YK_ASSERT_TRUE(pos != std::string::npos);
            onlyUnused.replace(pos, std::strlen("UNUSED_CONST: Int = 1"), "UNUSED_CONST: Int = 888");
            YkSourceFile sf{"j_lib.yk", onlyUnused.data(), onlyUnused.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_APPLIED);
            YK_ASSERT_TRUE(ev != nullptr);
            YK_ASSERT_EQ(ev->updated_module_count, 1u);
            YK_ASSERT_EQ(std::string(ev->updated_modules[0]), "j_lib");
            YK_ASSERT_EQ(callApp(), "[v1:123]#c=2");
            YK_ASSERT_EQ(callAot(true), "hit1:any|pair=true|fix=45");
        }

        // 3. 修改共享泛型 filterMatch 函数体（兼容改动 v2m -> v3m 连续两次）：对 j_aot 逻辑实参 MyWidget 重验通过并签发 YkProvenBodyTransition，j_aot 无需重启立即执行新逻辑
        {
            YkSourceFile sf2{"j_lib.yk", libUnusedEdit.data(), libUnusedEdit.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf2, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_APPLIED);
            YK_ASSERT_EQ(ev->updated_module_count, 1u);
            YK_ASSERT_EQ(callAot(true), "v2m_hit:any|pair=true|fix=45");
            YK_ASSERT_EQ(callAot(false), "v2m_miss:any|pair=true|fix=45");

            std::string libSharedV3 = makeLibVariant("999", "100", "10", "1", "v1", "5", "7", "", "v3m", "x is A");
            YkSourceFile sf3{"j_lib.yk", libSharedV3.data(), libSharedV3.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf3, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_APPLIED);
            YK_ASSERT_EQ(callAot(true), "v3m_hit:any|pair=true|fix=45");
        }

        // 4. 修改仅被字节码 j_app 消费的顶层 MAX_SIZE(100->200)、object Limits.CAP(10->20)、companion Panel.VER(1->2)、appInline 与默认参数(5->15)：
        // j_aot 显式传参未消费这些契约，故 ykdev 自动成批重编 [j_lib, j_app]，j_app 立即看到新常量且保留 appCounter 状态
        {
            std::string libBatchApp = makeLibVariant("999", "200", "20", "2", "v2", "15", "7", "", "v3m", "x is A");
            YkSourceFile sf{"j_lib.yk", libBatchApp.data(), libBatchApp.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_APPLIED);
            YK_ASSERT_TRUE(ev != nullptr);
            YK_ASSERT_EQ(ev->updated_module_count, 2u);
            // 200 + 20 + 2 + (3 + 15) + 4 = 244, appCounter preserved (2 -> 3)
            YK_ASSERT_EQ(callApp(), "[v2:244]#c=3");
            YK_ASSERT_EQ(callAot(true), "v3m_hit:any|pair=true|fix=45");
        }

        // 5. 在 j_lib 中新增重载 helper(d: Drawable) 破坏 MyWidget : Drawable 的 B7-8 共享许可：必须拒绝（RESTART_REQUIRED）并保持既有状态无损
        {
            std::string libBreakSharing = makeLibVariant("999", "200", "20", "2", "v2", "15", "7", "public fun helper(d: Drawable): String = d.draw()\n", "v4m", "x is A");
            YkSourceFile sf{"j_lib.yk", libBreakSharing.data(), libBreakSharing.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_RESTART_REQUIRED);
            YK_ASSERT_TRUE(ev != nullptr && std::string(ev->message).find("j_aot") != std::string::npos);
            YK_ASSERT_EQ(callAot(true), "v3m_hit:any|pair=true|fix=45");
        }

        // 6. 修改双类型参数 checkPair<A, B> 将 `x is A` 改为 `x is B`（改变 TypeWitness 槽位绑定 sigHash）：必须拒绝（RESTART_REQUIRED）
        {
            std::string libBreakWitness = makeLibVariant("999", "200", "20", "2", "v2", "15", "7", "", "v3m", "x is B");
            YkSourceFile sf{"j_lib.yk", libBreakWitness.data(), libBreakWitness.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_RESTART_REQUIRED);
            YK_ASSERT_TRUE(ev != nullptr && std::string(ev->message).find("j_aot") != std::string::npos);
            YK_ASSERT_EQ(callAot(true), "v3m_hit:any|pair=true|fix=45");
        }

        // 7. 修改被 AOT 下游内嵌的 AOT_CONST(7 -> 77)：必须拒绝（RESTART_REQUIRED）且指名 const val
        {
            std::string libBreakAotConst = makeLibVariant("999", "200", "20", "2", "v2", "15", "77", "", "v3m", "x is A");
            YkSourceFile sf{"j_lib.yk", libBreakAotConst.data(), libBreakAotConst.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_RESTART_REQUIRED);
            YK_ASSERT_TRUE(ev != nullptr && std::string(ev->message).find("const val") != std::string::npos);
            YK_ASSERT_EQ(callAot(true), "v3m_hit:any|pair=true|fix=45");
        }

        // 8. 拒绝后再次提交合法编辑：对照真实生效快照干净恢复并成功热替换
        {
            std::string libRecover = makeLibVariant("1000", "200", "20", "2", "v2", "15", "7", "", "v5_recovered", "x is A");
            YkSourceFile sf{"j_lib.yk", libRecover.data(), libRecover.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_APPLIED);
            YK_ASSERT_EQ(callAot(true), "v5_recovered_hit:any|pair=true|fix=45");
            YK_ASSERT_EQ(callApp(), "[v2:244]#c=4");
        }
    }
}

YK_TEST(yani_run_watch_child_process_integration) {
    TempDirGuard tmp("watch_cli");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";

    // 1. --watch 与 --aot 组合必须被明确拒绝
    writeLfFile(tmp.dir / "single.yk", "internal fun main() { println(\"hi\") }\n");
    ProcOut rejectAot = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" run --watch --aot \"" + (tmp.dir / "single.yk").wstring() + L"\"");
    YK_ASSERT_TRUE(rejectAot.exitCode != 0);
    YK_ASSERT_TRUE(rejectAot.err.find("--watch") != std::string::npos);

    // 2. 真实子进程启动 `yani.exe run --watch --watch-max-events=3 --watch-timeout-ms=20000`
    // 依次写入：(1) 语法错误 -> (2) 结构体布局不兼容改动 -> (3) 合法热替换改动，断言进程不崩溃、状态保留（hits: 1 -> 2）且以退出码 0 干净退出
    const std::string wLibV1 = R"(
namespace w_lib

public struct Config(public val scale: Int)

public var preservedHits: Int = 0

public fun stepAndFormat(): String {
    preservedHits += 1
    val c = Config(10)
    return "v1:hits=" + preservedHits.toString() + ":scale=" + c.scale.toString()
}
)";
    const std::string wLibBrokenSyntax = R"(
namespace w_lib

public fun stepAndFormat(: String {
    return "syntax_err"
)";
    const std::string wLibLayoutReject = R"(
namespace w_lib

public struct Config(public val scale: Int, public val extraField: Int)

public var preservedHits: Int = 0

public fun stepAndFormat(): String {
    preservedHits += 1
    val c = Config(10, 20)
    return "layout_bad"
}
)";
    const std::string wLibV2Valid = R"(
namespace w_lib

public struct Config(public val scale: Int)

public var preservedHits: Int = 0

public fun stepAndFormat(): String {
    preservedHits += 1
    val c = Config(99)
    return "v2:hits=" + preservedHits.toString() + ":scale=" + c.scale.toString()
}
)";
    const std::string wAppSrc = R"(
namespace w_app

import w_lib.*

internal fun main() {
    println(stepAndFormat())
}
)";

    fs::path libFile = tmp.dir / "w_proj/w_lib/src/Lib.yk";
    fs::path appDir = tmp.dir / "w_proj/w_app";
    writeLfFile(tmp.dir / "w_proj/w_lib/yaniko.module.yaml", "name: w_lib\n");
    writeLfFile(libFile, wLibV1);
    writeLfFile(appDir / "yaniko.module.yaml", "name: w_app\ndependencies:\n  w_lib:\n    path: ../w_lib\n");
    writeLfFile(appDir / "src/App.yk", wAppSrc);

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE outR = nullptr, outW = nullptr, errR = nullptr, errW = nullptr;
    YK_ASSERT_TRUE(CreatePipe(&outR, &outW, &sa, 0) != FALSE);
    YK_ASSERT_TRUE(CreatePipe(&errR, &errW, &sa, 0) != FALSE);
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errR, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = outW;
    si.hStdError = errW;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    std::wstring cmd = L"\"" + yaniExe.wstring() + L"\" run --watch --watch-max-events=3 --watch-timeout-ms=20000 \"" + appDir.wstring() + L"\"";
    PROCESS_INFORMATION pi{};
    BOOL launched = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    CloseHandle(outW);
    CloseHandle(errW);
    YK_ASSERT_TRUE(launched != FALSE);

    std::mutex ioMtx;
    std::string outCap;
    std::string errCap;
    auto readerFn = [&](HANDLE h, std::string& dst) {
        char buf[1024];
        DWORD n = 0;
        while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n > 0) {
            std::lock_guard<std::mutex> lk(ioMtx);
            dst.append(buf, n);
        }
    };
    std::thread tOut([&] { readerFn(outR, outCap); });
    std::thread tErr([&] { readerFn(errR, errCap); });

    auto waitForStderrSubstr = [&](const std::string& needle, uint32_t maxWaitMs) -> bool {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxWaitMs);
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::lock_guard<std::mutex> lk(ioMtx);
                if (errCap.find(needle) != std::string::npos) {
                    return true;
                }
            }
            if (WaitForSingleObject(pi.hProcess, 15) == WAIT_OBJECT_0) {
                break;
            }
        }
        std::lock_guard<std::mutex> lk(ioMtx);
        return errCap.find(needle) != std::string::npos;
    };

    YK_ASSERT_TRUE(waitForStderrSubstr("[watch] ready", 10000u));

    // 事件 1：磁盘写入语法错误，输出诊断且保持会话存活
    writeLfFile(libFile, wLibBrokenSyntax);
    YK_ASSERT_TRUE(waitForStderrSubstr("[watch] compile error", 10000u));

    // 事件 2：磁盘写入不兼容布局变更，输出 restart required 且保持会话存活
    writeLfFile(libFile, wLibLayoutReject);
    YK_ASSERT_TRUE(waitForStderrSubstr("[watch] hot-replace rejected (restart required)", 10000u));

    // 事件 3：磁盘写入合法热替换变更，应用并重跑 main，随后达到 max-events=3 自动以 0 退出
    writeLfFile(libFile, wLibV2Valid);

    DWORD waitRes = WaitForSingleObject(pi.hProcess, 15000u);
    if (waitRes != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 99u);
    }
    tOut.join();
    tErr.join();
    CloseHandle(outR);
    CloseHandle(errR);

    DWORD exitCode = 99u;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    YK_ASSERT_EQ(waitRes, WAIT_OBJECT_0);
    YK_ASSERT_EQ(exitCode, 0u);
    YK_ASSERT_TRUE(outCap.find("v1:hits=1:scale=10") != std::string::npos);
    YK_ASSERT_TRUE(outCap.find("v2:hits=2:scale=99") != std::string::npos);
    YK_ASSERT_TRUE(outCap.find("[watch]") == std::string::npos);
    YK_ASSERT_TRUE(errCap.find("[watch] hot-replaced w_lib") != std::string::npos);
}
