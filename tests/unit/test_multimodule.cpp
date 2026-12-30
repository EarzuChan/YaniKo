#include "common/manifest.hpp"
#include "test_framework.hpp"
#include "temp_dir.hpp"
#include "yaniko/bind.hpp"
#include "yaniko/compiler.h"
#include "yaniko/runtime.h"

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

void writeTextFile(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    YK_ASSERT_TRUE(static_cast<bool>(ofs));
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

int runCmdSilent(const std::wstring& cmd) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmd;
    BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    if (!ok) {
        return -1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

std::vector<uint8_t> compileModToBytecode(const std::string& modName, const std::vector<std::pair<std::string, std::string>>& files, const std::vector<std::tuple<std::string, bool, std::vector<std::pair<std::string, std::string>>>>& deps,
                                          bool expectOk, std::string* outFirstErr = nullptr) {
    std::vector<YkSourceFile> srcFiles;
    srcFiles.reserve(files.size());
    for (const auto& [path, text] : files) {
        srcFiles.push_back(YkSourceFile{path.c_str(), text.data(), text.size()});
    }

    std::vector<std::vector<YkSourceFile>> depFileBufs(deps.size());
    std::vector<YkDepModule> depMods;
    depMods.reserve(deps.size());
    for (size_t i = 0; i < deps.size(); ++i) {
        const auto& [dName, isApi, dFiles] = deps[i];
        depFileBufs[i].reserve(dFiles.size());
        for (const auto& [p, t] : dFiles) {
            depFileBufs[i].push_back(YkSourceFile{p.c_str(), t.data(), t.size()});
        }
        depMods.push_back(YkDepModule{dName.c_str(), isApi ? 1 : 0, depFileBufs[i].data(), depFileBufs[i].size()});
    }

    YkCompileModuleOptions opts{};
    opts.module_name = modName.c_str();
    opts.files = srcFiles.data();
    opts.file_count = srcFiles.size();
    opts.deps = depMods.empty() ? nullptr : depMods.data();
    opts.dep_count = depMods.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;

    YkCompileResult* res = yk_compile_module(&opts);
    YK_ASSERT_TRUE(res != nullptr);
    int ok = yk_compile_succeeded(res);
    if (outFirstErr != nullptr && yk_compile_diag_count(res) > 0) {
        *outFirstErr = yk_compile_diag_at(res, 0)->message;
    }
    if (expectOk) {
        if (ok != 1) {
            std::string allErrs;
            for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
                allErrs += yk_compile_diag_at(res, i)->message;
                allErrs += "\n";
            }
            yk_compile_result_destroy(res);
            YK_ASSERT_TRUE(allErrs.empty());
        }
        size_t sz = 0;
        const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
        std::vector<uint8_t> out(ptr, ptr + sz);
        yk_compile_result_destroy(res);
        return out;
    }
    YK_ASSERT_EQ(ok, 0);
    yk_compile_result_destroy(res);
    return {};
}

} // namespace

YK_TEST(yani_yaml_strict_1_2_parsing_and_validation) {
    yk::test::TempDirGuard temp("manifest");
    const auto& tmpRoot = temp.dir;

    // 1. 合法清单（简写依赖 + api: true 内联与块映射 + external_dirs）
    {
        fs::path p = tmpRoot / "ok" / "yaniko.module.yaml";
        writeTextFile(p, R"(
name: demo_app
version: "0.1.0"
src: src
dependencies:
  core_lib: ../core_lib
  api_lib: { path: ../api_lib, api: true }
  block_lib:
    path: ../block_lib
    api: false
external_dirs:
  - ./native_bin
)");
        yk::ModuleManifest m;
        std::string err;
        YK_ASSERT_TRUE(yk::loadManifestFile(p.string(), m, err));
        YK_ASSERT_EQ(m.name, std::string("demo_app"));
        YK_ASSERT_EQ(m.version, std::string("0.1.0"));
        YK_ASSERT_EQ(m.srcDir, std::string("src"));
        YK_ASSERT_EQ(m.dependencies.size(), static_cast<size_t>(3));
        YK_ASSERT_FALSE(m.dependencies[0].isApi);
        YK_ASSERT_TRUE(m.dependencies[1].isApi);
        YK_ASSERT_FALSE(m.dependencies[2].isApi);
        YK_ASSERT_EQ(m.externalDirs.size(), static_cast<size_t>(1));
    }

    // 2. 拒绝严格 YAML 1.2 禁用的特性（Tab 缩进、yes/no/on/off、锚点 &/*、标签 !!、多文档 ---）
    const std::vector<std::string> badYamls = {
        "name: bad\ndependencies:\n\tfoo: ../foo\n",
        "name: bad\ndependencies:\n  foo: { path: ../foo, api: yes }\n",
        "name: bad\ndependencies:\n  foo: { path: ../foo, api: off }\n",
        "name: &a bad\n",
        "name: !!str bad\n",
        "---\nname: bad\n",
        "name: 123bad\n",
        "name: bad\ndependencies:\n  std: ../std\n",
    };
    for (size_t i = 0; i < badYamls.size(); ++i) {
        fs::path p = tmpRoot / ("bad_" + std::to_string(i)) / "yaniko.module.yaml";
        writeTextFile(p, badYamls[i]);
        yk::ModuleManifest m;
        std::string err;
        YK_ASSERT_FALSE(yk::loadManifestFile(p.string(), m, err));
        YK_ASSERT_FALSE(err.empty());
    }

    // 3. 拒绝循环依赖与依赖键名与目标 name 不一致
    {
        fs::path cycA = tmpRoot / "cyc_a";
        fs::path cycB = tmpRoot / "cyc_b";
        writeTextFile(cycA / "yaniko.module.yaml", "name: cyc_a\ndependencies:\n  cyc_b: ../cyc_b\n");
        writeTextFile(cycA / "src" / "A.yk", "public fun a(): Int = 1\n");
        writeTextFile(cycB / "yaniko.module.yaml", "name: cyc_b\ndependencies:\n  cyc_a: ../cyc_a\n");
        writeTextFile(cycB / "src" / "B.yk", "public fun b(): Int = 2\n");
        std::vector<yk::LoadedModuleNode> g;
        std::string err;
        YK_ASSERT_FALSE(yk::loadModuleGraph(cycA.string(), YK_DEFAULT_STD_DIR, g, err));
        YK_ASSERT_CONTAINS(err, "cyclic");
    }
    {
        fs::path mA = tmpRoot / "mis_a";
        fs::path mB = tmpRoot / "mis_b";
        writeTextFile(mA / "yaniko.module.yaml", "name: mis_a\ndependencies:\n  wrong_key: ../mis_b\n");
        writeTextFile(mA / "src" / "A.yk", "public fun a(): Int = 1\n");
        writeTextFile(mB / "yaniko.module.yaml", "name: real_b\n");
        writeTextFile(mB / "src" / "B.yk", "public fun b(): Int = 2\n");
        std::vector<yk::LoadedModuleNode> g;
        std::string err;
        YK_ASSERT_FALSE(yk::loadModuleGraph(mA.string(), YK_DEFAULT_STD_DIR, g, err));
        YK_ASSERT_CONTAINS(err, "does not match");
    }
    // 4. 拒绝用户工程伪装成保留标准库名 name: std
    {
        fs::path fakeStd = tmpRoot / "fake_std";
        writeTextFile(fakeStd / "yaniko.module.yaml", "name: std\n");
        writeTextFile(fakeStd / "src" / "A.yk", "public fun a(): Int = 1\n");
        std::vector<yk::LoadedModuleNode> g;
        std::string err;
        YK_ASSERT_FALSE(yk::loadModuleGraph(fakeStd.string(), YK_DEFAULT_STD_DIR, g, err));
        YK_ASSERT_CONTAINS(err, "reserved");
    }
}

YK_TEST(private_dep_isolation_and_two_tier_std) {
    const std::string privSrc = R"(
public class Secret(public val code: Int)
public class PrivGen<T>(public val item: T)
public fun secretVal(): Int = 99
)";
    const std::vector<std::pair<std::string, std::string>> privFiles = {{"priv/src/Secret.yk", privSrc}};

    // 1. 私有依赖泄漏至 public 函数签名（含非泛型与泛型类型） -> 报错
    {
        std::string err;
        compileModToBytecode("mid", {{"mid/src/Mid.yk", "import priv.Secret\npublic fun leak(): Secret = Secret(1)\n"}}, {{"priv", false, privFiles}}, false, &err);
        YK_ASSERT_CONTAINS(err, "private dependency");
    }
    {
        std::string err;
        compileModToBytecode("mid", {{"mid/src/Mid.yk", "import priv.PrivGen\npublic fun leakGen(): PrivGen<String> = PrivGen(\"x\")\n"}}, {{"priv", false, privFiles}}, false, &err);
        YK_ASSERT_CONTAINS(err, "private dependency");
    }

    // 2. 私有依赖泄漏至 public inline 函数体 -> 报错
    {
        std::string err;
        compileModToBytecode("mid", {{"mid/src/Mid.yk", "import priv.secretVal\npublic inline fun leakInline(): Int = secretVal()\n"}}, {{"priv", false, privFiles}}, false, &err);
        YK_ASSERT_CONTAINS(err, "private dependency");
    }

    // 3. 私有依赖泄漏至 public 泛型函数体 -> 报错
    {
        std::string err;
        compileModToBytecode("mid", {{"mid/src/Mid.yk", "import priv.secretVal\npublic fun <T> leakGen(x: T): Int = secretVal()\n"}}, {{"priv", false, privFiles}}, false, &err);
        YK_ASSERT_CONTAINS(err, "private dependency");
    }

    // 4. 私有依赖泄漏至 @PublishedApi internal 签名 -> 报错
    {
        std::string err;
        compileModToBytecode("mid", {{"mid/src/Mid.yk", "import priv.Secret\n@PublishedApi internal fun leakPubApi(): Secret = Secret(2)\n"}}, {{"priv", false, privFiles}}, false, &err);
        YK_ASSERT_CONTAINS(err, "private dependency");
    }

    // 5. 改为 api: true 依赖后，公开签名合法通过
    {
        auto bc = compileModToBytecode("mid", {{"mid/src/Mid.yk", "import priv.Secret\npublic fun expose(): Secret = Secret(7)\n"}}, {{"priv", true, privFiles}}, true);
        YK_ASSERT_FALSE(bc.empty());
    }

    // 6. 两层 std 命名空间校验：根 std 免 import，std.math 必须显式 import
    {
        std::string err;
        compileModToBytecode("math_no_imp", {{"a.yk", "internal fun main(): Int = abs(-5)\n"}}, {}, false, &err);
        YK_ASSERT_FALSE(err.empty());
    }
    {
        auto bc = compileModToBytecode("math_with_imp", {{"a.yk", "import std.math.*\ninternal fun main(): Int = clamp(abs(-12), 1, 9)\n"}}, {}, true);
        yk_vm_install();
        YkSpace* sp = yk_space_create();
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u), YK_OK);
        int32_t rc = 0;
        YK_ASSERT_EQ(yk_space_call_main(sp, "math_with_imp", &rc), YK_OK);
        YK_ASSERT_EQ(rc, 9);
        yk_space_destroy(sp);
    }

    // 7. 未导入 std.math 时用户自定义同名 abs 不冲突；同模块不同文件 private 类型/函数与不同子命名空间同名符号互不冲突
    {
        auto bc = compileModToBytecode("scoped_mod",
                                       {
                                           {"src/A.yk", "private struct LocalTag(internal val v: Int)\nprivate fun helper(): Int = LocalTag(10).v\ninternal fun abs(x: Int): Int = x + 100\n"},
                                           {"src/B.yk", "private struct LocalTag(internal val a: Int, internal val b: Int)\nprivate fun helper(): Int = LocalTag(3, 4).a + LocalTag(3, 4).b\npublic fun callB(): Int = helper()\n"},
                                           {"src/Sub1.yk", "namespace scoped_mod.s1\npublic fun tagVal(): Int = 20\n"},
                                           {"src/Sub2.yk", "namespace scoped_mod.s2\npublic fun tagVal(): Int = 30\n"},
                                           {"src/Main.yk", "import scoped_mod.s1.tagVal as t1\nimport scoped_mod.s2.tagVal as t2\ninternal fun main(): Int = abs(-5) + callB() + t1() + t2()\n"},
                                       },
                                       {}, true);
        yk_vm_install();
        YkSpace* sp = yk_space_create();
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u), YK_OK);
        int32_t rc = 0;
        YK_ASSERT_EQ(yk_space_call_main(sp, "scoped_mod", &rc), YK_OK);
        // (-5 + 100) + 7 + 20 + 30 = 152
        YK_ASSERT_EQ(rc, 152);
        yk_space_destroy(sp);
    }
}

YK_TEST(default_argument_contract_without_generics_or_suspend) {
    const std::string helpers = "public fun seed(): Int = 41\npublic fun other(): Int = 41\n";
    const std::string original = helpers + "public fun add(x: Int = seed()): Int = x + 1\n";
    const std::string changed = helpers + "public fun add(x: Int = other()): Int = x + 1\n";
    const std::string caller = "import base.add\npublic fun read(): Int = add()\n";
    auto client = compileModToBytecode("client", {{"Client.yk", caller}}, {{"base", true, {{"Base.yk", original}}}}, true);
    yk_vm_install();
    // 纯同步模块中未在本地使用的公开默认值仍须完成绑定，改用同值的另一个函数也应使旧调用方失配
    for (bool replace : {false, true}) {
        auto base = compileModToBytecode("base", {{"Base.yk", replace ? changed : original}}, {}, true);
        yk::Space space;
        YK_ASSERT_EQ(yk_space_load_module_file(space.raw(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(space.raw(), base.data(), base.size(), nullptr, 0u), YK_OK);
        auto status = yk_space_load_module(space.raw(), client.data(), client.size(), nullptr, 0u);
        YK_ASSERT_EQ(status, replace ? YK_ERR_BAD_BYTECODE : YK_OK);
        if (replace)
            YK_ASSERT_CONTAINS(yk_space_last_error(space.raw()), "body fingerprint mismatch");
        else
            YK_ASSERT_EQ(space.call<int32_t>("client", "read"), 42);
    }
}

YK_TEST(interface_inherited_default_dependencies) {
    const std::string source = R"(
public interface Left { public fun sum(x: Int = 10, y: Int): Int }
public interface Right { public fun sum(a: Int, b: Int = a + 20): Int }
)";
    auto provider = [&](std::string text) { return compileModToBytecode("base", {{"Base.yk", text}}, {}, true); };
    const auto original = provider(source);
    const auto first = provider(std::string(source).replace(source.find("10"), 2, "11"));
    const auto second = provider(std::string(source).replace(source.find("20"), 2, "21"));
    const std::string caller = R"(
import base.*
internal interface Both : Right, Left
internal class Impl : Both { internal override fun sum(i: Int, j: Int): Int = i + j }
public fun read(): Int = )";
    yk_vm_install();
    // 只省略第二个形参时，替换第一个默认值不影响旧调用方。全部显式传值时两个来源都不依赖
    for (bool omit : {true, false}) {
        const auto client = compileModToBytecode("client", {{"Client.yk", caller + (omit ? "Impl().sum(11)" : "Impl().sum(11, 31)")}}, {{"base", true, {{"Base.yk", source}}}}, true);
        yk::Space space;
        YK_ASSERT_EQ(yk_space_load_module_file(space.raw(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(space.raw(), original.data(), original.size(), nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(space.raw(), client.data(), client.size(), nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(space.call<int32_t>("client", "read"), 42);
        YK_ASSERT_EQ(yk_space_hot_replace_module(space.raw(), first.data(), first.size()), YK_OK);
        YK_ASSERT_EQ(yk_space_hot_replace_module(space.raw(), second.data(), second.size()), omit ? YK_ERR_BAD_MODULE : YK_OK);
        YK_ASSERT_EQ(space.call<int32_t>("client", "read"), 42);
    }
}

YK_TEST(contract_fingerprints_and_missing_dep_rejection) {
    const std::string baseV1 = R"(
public struct Metrics(public val count: Int)
public fun compute(x: Int): Int = x * 2
public inline fun fastAdd(x: Int): Int = x + 10
)";
    const std::string userSrc = R"(
import base.Metrics
import base.compute
import base.fastAdd

public fun runAll(): Int {
    val m = Metrics(3)
    return compute(m.count) + fastAdd(4)
}
)";
    auto baseV1Bc = compileModToBytecode("base", {{"base.yk", baseV1}}, {}, true);
    auto userBc = compileModToBytecode("user", {{"user.yk", userSrc}}, {{"base", false, {{"base.yk", baseV1}}}}, true);

    yk_vm_install();

    // 1. 漏装前置依赖 base -> 返回 YK_ERR_NOT_FOUND
    {
        YkSpace* sp = yk_space_create();
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp, userBc.data(), userBc.size(), nullptr, 0u), YK_ERR_NOT_FOUND);
        YK_ASSERT_CONTAINS(yk_space_last_error(sp), "base");
        yk_space_destroy(sp);
    }

    // 2. 正常装载 baseV1 + user -> 运行通过（3*2 + 4+10 = 20）
    {
        YkSpace* sp = yk_space_create();
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp, baseV1Bc.data(), baseV1Bc.size(), nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp, userBc.data(), userBc.size(), nullptr, 0u), YK_OK);
        int32_t out = 0;
        const YkHostFuncSig runAllSig{0u, 0u, nullptr, "Int"};
        YK_ASSERT_EQ(yk_space_call(sp, "user", "runAll", &runAllSig, nullptr, &out), YK_OK);
        YK_ASSERT_EQ(out, 20);
        yk_space_destroy(sp);
    }

    // 3. 篡改依赖函数签名并单独重编 -> 契约指纹拒绝
    {
        const std::string baseBadSig = R"(
public struct Metrics(public val count: Int)
public fun compute(x: Long): Long = x * 2L
public inline fun fastAdd(x: Int): Int = x + 10
)";
        auto badBc = compileModToBytecode("base", {{"base.yk", baseBadSig}}, {}, true);
        YkSpace* sp = yk_space_create();
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp, badBc.data(), badBc.size(), nullptr, 0u), YK_OK);
        YK_ASSERT_TRUE(yk_space_load_module(sp, userBc.data(), userBc.size(), nullptr, 0u) != YK_OK);
        YK_ASSERT_CONTAINS(yk_space_last_error(sp), "compute");
        yk_space_destroy(sp);
    }

    // 4. 篡改依赖 struct 布局并单独重编 -> 类型布局指纹拒绝
    {
        const std::string baseBadLayout = R"(
public struct Metrics(public val count: Int, public val extra: Long)
public fun compute(x: Int): Int = x * 2
public inline fun fastAdd(x: Int): Int = x + 10
)";
        auto badBc = compileModToBytecode("base", {{"base.yk", baseBadLayout}}, {}, true);
        YkSpace* sp = yk_space_create();
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp, badBc.data(), badBc.size(), nullptr, 0u), YK_OK);
        YK_ASSERT_TRUE(yk_space_load_module(sp, userBc.data(), userBc.size(), nullptr, 0u) != YK_OK);
        YK_ASSERT_CONTAINS(yk_space_last_error(sp), "Metrics");
        yk_space_destroy(sp);
    }

    // 5. 篡改依赖 public inline 函数体并单独重编 -> 内联体指纹拒绝
    {
        const std::string baseBadInline = R"(
public struct Metrics(public val count: Int)
public fun compute(x: Int): Int = x * 2
public inline fun fastAdd(x: Int): Int = x + 99
)";
        auto badBc = compileModToBytecode("base", {{"base.yk", baseBadInline}}, {}, true);
        YkSpace* sp = yk_space_create();
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp, badBc.data(), badBc.size(), nullptr, 0u), YK_OK);
        YK_ASSERT_TRUE(yk_space_load_module(sp, userBc.data(), userBc.size(), nullptr, 0u) != YK_OK);
        YK_ASSERT_CONTAINS(yk_space_last_error(sp), "fastAdd");
        yk_space_destroy(sp);
    }
}

YK_TEST(diamond_multimodule_four_way_ykn_ykb_interop) {
    yk::test::TempDirGuard temp("diamond");
    const auto& tmpRoot = temp.dir;

    // 构造菱形工程：base <- left (api: true) & right (private) <- app
    writeTextFile(tmpRoot / "base" / "yaniko.module.yaml", "name: base\nversion: 1.0.0\n");
    writeTextFile(tmpRoot / "base" / "src" / "State.yk", R"(
public var sharedCounter: Int = 10

public object SharedReg {
    public var tag: String = "init"
    public fun bump(delta: Int): Int {
        sharedCounter += delta
        return sharedCounter
    }
}

public data struct Vec(public var x: Int, public var y: Int) {
    public mutating fun addDelta(dx: Int, dy: Int) {
        x += dx
        y += dy
    }
}

public class Wrapper<T>(public val item: T)
)");

    writeTextFile(tmpRoot / "left" / "yaniko.module.yaml", R"(
name: left
dependencies:
  base: { path: ../base, api: true }
)");
    writeTextFile(tmpRoot / "left" / "src" / "Left.yk", R"(
import base.*

public fun leftStep(items: MutableList<String>): Int {
    SharedReg.tag = "from_left"
    items.add("L")
    return SharedReg.bump(5)
}

public fun makeWrapped(s: String): Wrapper<String> = Wrapper(s)
)");

    writeTextFile(tmpRoot / "right" / "yaniko.module.yaml", R"(
name: right
dependencies:
  base: ../base
)");
    writeTextFile(tmpRoot / "right" / "src" / "Right.yk", R"(
import base.*

public fun rightStep(items: MutableList<String>): Int {
    items.add("R:" + SharedReg.tag)
    return SharedReg.bump(7)
}
)");

    writeTextFile(tmpRoot / "app" / "yaniko.module.yaml", R"(
name: app
dependencies:
  left: ../left
  right: ../right
)");
    writeTextFile(tmpRoot / "app" / "src" / "Main.yk", R"(
import base.Vec
import base.sharedCounter
import left.leftStep
import left.makeWrapped
import right.rightStep

public fun runDiamond(): Int {
    val log = mutableListOf<String>()
    val a = leftStep(log)
    val b = rightStep(log)
    var v = Vec(1, 2)
    v.addDelta(3, 4)
    val w = makeWrapped(log.joinToString(","))
    // a=15, b=22, sharedCounter=22, v=(4,6), w.item="L,R:from_left" (len=13)
    return a + b + sharedCounter + v.x + v.y + w.item.length
}

internal fun main(): Int = runDiamond()
)");

    fs::path yaniExe = fs::path(YK_DEFAULT_BIN_DIR) / "yani.exe";
    fs::path ykbOut = tmpRoot / "out_ykb";
    fs::path yknOut = tmpRoot / "out_ykn";
    std::wstring cmdYkb = L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "app").wstring() + L"\" --bytecode --out \"" + ykbOut.wstring() + L"\"";
    std::wstring cmdYkn = L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "app").wstring() + L"\" --aot --out \"" + yknOut.wstring() + L"\"";
    YK_ASSERT_EQ(runCmdSilent(cmdYkb), 0);
    YK_ASSERT_EQ(runCmdSilent(cmdYkn), 0);

    yk_vm_install();

    auto runCombo = [&](bool stdAot, bool baseAot, bool leftAot, bool rightAot, bool appAot) -> int32_t {
        YkSpace* sp = yk_space_create();
        YK_ASSERT_TRUE(sp != nullptr);
        yk_space_register_std_natives(sp);
        const char* stdPath = stdAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH;
        fs::path basePath = baseAot ? (yknOut / "base.ykn") : (ykbOut / "base.ykb");
        fs::path leftPath = leftAot ? (yknOut / "left.ykn") : (ykbOut / "left.ykb");
        fs::path rightPath = rightAot ? (yknOut / "right.ykn") : (ykbOut / "right.ykb");
        fs::path appPath = appAot ? (yknOut / "app.ykn") : (ykbOut / "app.ykb");

        YK_ASSERT_EQ(yk_space_load_module_file(sp, stdPath, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, basePath.string().c_str(), nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, leftPath.string().c_str(), nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, rightPath.string().c_str(), nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, appPath.string().c_str(), nullptr, 0u), YK_OK);

        int32_t rc = 0;
        YK_ASSERT_EQ(yk_space_call_main(sp, "app", &rc), YK_OK);
        yk_space_destroy(sp);
        return rc;
    };

    // 预期：15 + 22 + 22 + 4 + 6 + 13 = 82
    const int32_t expected = 82;
    // 1. 全 .ykb
    YK_ASSERT_EQ(runCombo(false, false, false, false, false), expected);
    // 2. 全 .ykn
    YK_ASSERT_EQ(runCombo(true, true, true, true, true), expected);
    // 3. .ykn 依赖 .ykb（app.ykn -> left.ykb/right.ykn -> base.ykb -> std.ykb）
    YK_ASSERT_EQ(runCombo(false, false, false, true, true), expected);
    // 4. .ykb 依赖 .ykn（app.ykb -> left.ykn/right.ykb -> base.ykn -> std.ykn）
    YK_ASSERT_EQ(runCombo(true, true, true, false, false), expected);
}

YK_TEST(multimodule_align_spread_churn_and_transitive_priv_isolation) {
    yk::test::TempDirGuard temp("edges");
    const auto& tmpRoot = temp.dir;

    fs::path yaniExe = fs::path(YK_DEFAULT_BIN_DIR) / "yani.exe";

    // 1. 传递私有依赖隔离（app -> mid -> leaf_priv，mid 未标记 api: true 时 app 不可直接 import leaf_priv）
    {
        writeTextFile(tmpRoot / "t_leaf" / "yaniko.module.yaml", "name: leaf_priv\n");
        writeTextFile(tmpRoot / "t_leaf" / "src" / "Leaf.yk", "public fun hiddenLeaf(): Int = 77\n");
        writeTextFile(tmpRoot / "t_mid" / "yaniko.module.yaml", "name: mid_mod\ndependencies:\n  leaf_priv: ../t_leaf\n");
        writeTextFile(tmpRoot / "t_mid" / "src" / "Mid.yk", "import leaf_priv.hiddenLeaf\npublic fun callMid(): Int = hiddenLeaf()\n");
        writeTextFile(tmpRoot / "t_app_bad" / "yaniko.module.yaml", "name: app_bad\ndependencies:\n  mid_mod: ../t_mid\n");
        writeTextFile(tmpRoot / "t_app_bad" / "src" / "App.yk", "import leaf_priv.hiddenLeaf\ninternal fun main(): Int = hiddenLeaf()\n");

        std::wstring cmdBad = L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "t_app_bad").wstring() + L"\" --bytecode --out \"" + (tmpRoot / "out_bad").wstring() + L"\"";
        YK_ASSERT_TRUE(runCmdSilent(cmdBad) != 0);
    }

    // 2. 跨模块 @Align(32) data struct 按值传参/解构/相等、跨模块共享泛型运行时类型一致性、vararg *Set/*InlineArray 展开与 HashMap/HashSet 反复增删压测
    writeTextFile(tmpRoot / "vec_lib" / "yaniko.module.yaml", "name: vec_lib\n");
    writeTextFile(tmpRoot / "vec_lib" / "src" / "Simd.yk", R"(
@Align(32)
public data struct Simd4(public val a: Int, public val b: Int, public val c: Int, public val d: Int)

public interface SharedView<T> {
    public val value: T
}

public class SharedBox<T>(public override val value: T) : SharedView<T>

public fun transformSimd(tag: Int, v: Simd4, scale: Int): Simd4 {
    return Simd4(v.a * scale + tag, v.b * scale, v.c * scale, v.d * scale)
}

public fun makeSharedBox(s: String): SharedView<String> = SharedBox(s)
)");

    writeTextFile(tmpRoot / "edge_app" / "yaniko.module.yaml", R"(
name: edge_app
dependencies:
  vec_lib: ../vec_lib
)");
    writeTextFile(tmpRoot / "edge_app" / "src" / "Main.yk", R"(
import vec_lib.*

internal fun sumAll(vararg nums: Int): Int {
    var total = 0
    for (n in nums) {
        total += n
    }
    return total
}

internal fun main(): Int {
    // (a) 跨模块 @Align(32) 值参传递 + 解构 + 默认 equals / toString
    val v0 = Simd4(1, 2, 3, 4)
    val v1 = transformSimd(5, v0, 2)
    val (x, y, z, w) = v1
    val eqOk = if (v1 == Simd4(7, 4, 6, 8) && "$v0".length > 5) 1 else 0

    // (b) 跨模块规范引用共享泛型在同一空间共享唯一 YkTypeDesc（is SharedBox<String> 精确命中）
    val anyBox = makeSharedBox("ok")
    val sharedHit = if (anyBox is SharedBox<String> && anyBox.value == "ok") 10 else 0

    // (c) vararg 支持展开 Set<T> 与 InlineArray<T, N>
    val s = setOf(10, 20, 10)
    val ia = inlineArrayOf(3, 4)
    val spreadSum = sumAll(1, *s, *ia, 2) // 1 + 30 + 7 + 2 = 40

    // (d) HashMap / HashSet 反复增删（墓碑压缩与移除槽位引用清零）
    val mp = HashMap<String, String>(4)
    val st = HashSet<String>(4)
    var i = 0
    while (i < 48) {
        val k = "k_" + i.toString()
        mp[k] = "val_" + i.toString()
        st.add(k)
        mp.remove(k)
        st.remove(k)
        i++
    }
    mp["alive"] = "yes"
    st.add("alive")
    val churnScore = if (mp.size == 1 && st.size == 1 && mp["alive"] == "yes" && "alive" in st) 100 else 0

    // (7 + 4 + 6 + 8)=25 + 1 + 10 + 40 + 100 = 176
    return (x + y + z + w) + eqOk + sharedHit + spreadSum + churnScore
}
)");

    fs::path outYkb = tmpRoot / "edge_ykb";
    fs::path outYkn = tmpRoot / "edge_ykn";
    YK_ASSERT_EQ(runCmdSilent(L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "edge_app").wstring() + L"\" --bytecode --out \"" + outYkb.wstring() + L"\""), 0);
    YK_ASSERT_EQ(runCmdSilent(L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "edge_app").wstring() + L"\" --aot --out \"" + outYkn.wstring() + L"\""), 0);

    yk_vm_install();
    auto runPair = [&](bool libAot, bool appAot) -> int32_t {
        YkSpace* sp = yk_space_create();
        YK_ASSERT_TRUE(sp != nullptr);
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, libAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        fs::path libP = libAot ? (outYkn / "vec_lib.ykn") : (outYkb / "vec_lib.ykb");
        fs::path appP = appAot ? (outYkn / "edge_app.ykn") : (outYkb / "edge_app.ykb");
        YK_ASSERT_EQ(yk_space_load_module_file(sp, libP.string().c_str(), nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, appP.string().c_str(), nullptr, 0u), YK_OK);
        int32_t rc = 0;
        YK_ASSERT_EQ(yk_space_call_main(sp, "edge_app", &rc), YK_OK);
        yk_space_destroy(sp);
        return rc;
    };

    YK_ASSERT_EQ(runPair(false, false), 176);
    YK_ASSERT_EQ(runPair(true, true), 176);
    YK_ASSERT_EQ(runPair(true, false), 176);
    YK_ASSERT_EQ(runPair(false, true), 176);
}

namespace {

void testCrossNativeAdd(YkSpace* sp, void* args, void* ret) {
    (void)sp;
    struct Args {
        int32_t a;
        int32_t b;
    };
    Args in{};
    memcpy(&in, args, sizeof(in));
    int32_t out = in.a * 10 + in.b;
    memcpy(ret, &out, sizeof(out));
}

} // namespace

YK_TEST(bugfix_cross_module_const_external_mutptr_and_dep_layout) {
    yk::test::TempDirGuard temp("dependencies");
    const auto& tmpRoot = temp.dir;
    fs::path yaniExe = fs::path(YK_DEFAULT_BIN_DIR) / "yani.exe";
    fs::path extDllDir = fs::path(YK_DEFAULT_BIN_DIR).parent_path() / "ext_test_dll";
    yk_vm_install();

    // =========================================================================
    // 1. Bug 1：跨模块 public const val（顶层 + object + companion）折叠与 const: 契约指纹
    // =========================================================================
    {
        std::string libSrcV1 = R"(
public const val VK_UP: NUInt = 0x26u
public const val TAG: String = "vk"

public object KeyTable {
    public const val ENTER: Int = 13
    public const val ESC: Int = 27
}

public class ScaleCfg {
    internal companion {
        public const val MUL: Int = 5
    }
}
)";
        std::string appSrc = R"(
import const_lib.*

// 故意在下游分配 g_0，验证跨模块 const val 绝不会误读本模块 g_0
internal val g0: NUInt = 999u

internal fun main(): Int {
    val a = if (VK_UP == 0x26u && g0 == 999u) 10 else 0
    val b = if (TAG == "vk") 20 else 0
    val c = KeyTable.ENTER + KeyTable.ESC
    val d = ScaleCfg.MUL
    // 10 + 20 + (13 + 27) + 5 = 75
    return a + b + c + d
}
)";
        writeTextFile(tmpRoot / "const_lib" / "yaniko.module.yaml", "name: const_lib\n");
        writeTextFile(tmpRoot / "const_lib" / "src" / "Consts.yk", libSrcV1);
        writeTextFile(tmpRoot / "const_app" / "yaniko.module.yaml", "name: const_app\ndependencies:\n  const_lib: ../const_lib\n");
        writeTextFile(tmpRoot / "const_app" / "src" / "Main.yk", appSrc);

        fs::path cYkb = tmpRoot / "const_ykb";
        fs::path cYkn = tmpRoot / "const_ykn";
        YK_ASSERT_EQ(runCmdSilent(L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "const_app").wstring() + L"\" --bytecode --out \"" + cYkb.wstring() + L"\""), 0);
        YK_ASSERT_EQ(runCmdSilent(L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "const_app").wstring() + L"\" --aot --out \"" + cYkn.wstring() + L"\""), 0);

        auto runConstPair = [&](bool libAot, bool appAot) -> int32_t {
            YkSpace* sp = yk_space_create();
            YK_ASSERT_TRUE(sp != nullptr);
            yk_space_register_std_natives(sp);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, libAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, (libAot ? (cYkn / "const_lib.ykn") : (cYkb / "const_lib.ykb")).string().c_str(), nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, (appAot ? (cYkn / "const_app.ykn") : (cYkb / "const_app.ykb")).string().c_str(), nullptr, 0u), YK_OK);
            int32_t rc = 0;
            YK_ASSERT_EQ(yk_space_call_main(sp, "const_app", &rc), YK_OK);
            yk_space_destroy(sp);
            return rc;
        };
        YK_ASSERT_EQ(runConstPair(false, false), 75);
        YK_ASSERT_EQ(runConstPair(true, true), 75);
        YK_ASSERT_EQ(runConstPair(true, false), 75);
        YK_ASSERT_EQ(runConstPair(false, true), 75);

        // 改动上游顶层 const val 值并仅重编上游 -> 旧下游必须因 const: 契约不匹配被拒载
        std::string libSrcV2 = libSrcV1;
        auto pos = libSrcV2.find("0x26u");
        YK_ASSERT_TRUE(pos != std::string::npos);
        libSrcV2.replace(pos, 5, "0x27u");
        auto libV2Bytes = compileModToBytecode("const_lib", {{"Consts.yk", libSrcV2}}, {}, true);
        {
            YkSpace* sp = yk_space_create();
            yk_space_register_std_natives(sp);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module(sp, libV2Bytes.data(), libV2Bytes.size(), nullptr, 0u), YK_OK);
            YK_ASSERT_TRUE(yk_space_load_module_file(sp, (cYkb / "const_app.ykb").string().c_str(), nullptr, 0u) != YK_OK);
            YK_ASSERT_CONTAINS(yk_space_last_error(sp), "VK_UP");
            yk_space_destroy(sp);
        }

        // 改动上游 object const val 值并仅重编上游 -> 旧下游同样必须被拒载
        std::string libSrcV3 = libSrcV1;
        auto posObj = libSrcV3.find("ENTER: Int = 13");
        YK_ASSERT_TRUE(posObj != std::string::npos);
        libSrcV3.replace(posObj, 15, "ENTER: Int = 14");
        auto libV3Bytes = compileModToBytecode("const_lib", {{"Consts.yk", libSrcV3}}, {}, true);
        {
            YkSpace* sp = yk_space_create();
            yk_space_register_std_natives(sp);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module(sp, libV3Bytes.data(), libV3Bytes.size(), nullptr, 0u), YK_OK);
            YK_ASSERT_TRUE(yk_space_load_module_file(sp, (cYkb / "const_app.ykb").string().c_str(), nullptr, 0u) != YK_OK);
            YK_ASSERT_CONTAINS(yk_space_last_error(sp), "ENTER");
            yk_space_destroy(sp);
        }
    }

    // =========================================================================
    // 2. Bug 3：跨模块 public @External（标量/双标量/大结构体 @MutablePointer + @Pointer + @WideString）与 public @Native 四模混跑 + sigHash 校验
    // =========================================================================
    {
        writeTextFile(tmpRoot / "ffi_lib" / "yaniko.module.yaml", "name: ffi_lib\n");
        writeTextFile(tmpRoot / "ffi_lib" / "src" / "Ffi.yk", R"(
public struct Big24(public var a: Long, public var b: Long, public var c: Long)

@External("yk_ext_test.dll", name = "yk_ext_inc_i32")
public fun extInc(@MutablePointer p: Int, delta: Int)

@External("yk_ext_test.dll", name = "yk_ext_swap_i32")
public fun extSwap(@MutablePointer a: Int, @MutablePointer b: Int)

@External("yk_ext_test.dll", name = "yk_ext_scale_big")
public fun extScaleBig(@MutablePointer p: Big24, k: Long)

@External("yk_ext_test.dll", name = "yk_ext_sum_big_opt")
public fun extSumBigOpt(@Pointer p: Big24?): Long

@External("yk_ext_test.dll", name = "yk_ext_wstr_checksum")
public fun extWstrChecksum(@WideString s: String?, @MutablePointer outLen: Int): Int

@Native("test_cross_nat")
public fun crossNative(a: Int, b: Int): Int
)");

        writeTextFile(tmpRoot / "ffi_app" / "yaniko.module.yaml", "name: ffi_app\ndependencies:\n  ffi_lib: ../ffi_lib\n");
        writeTextFile(tmpRoot / "ffi_app" / "src" / "Main.yk", R"(
import ffi_lib.*

internal fun main(): Int {
    // 1. 标量 @MutablePointer 写回
    var v = 10
    extInc(v, 7)

    // 2. 双标量 @MutablePointer 交换写回
    var x = 3
    var y = 9
    extSwap(x, y)

    // 3. 24 字节结构体 @MutablePointer 原地写回 + 可空 @Pointer 只读
    var big = Big24(1L, 2L, 3L)
    extScaleBig(big, 3L)
    val optSum = extSumBigOpt(big)
    val nullSum = extSumBigOpt(null)

    // 4. @WideString + 标量 @MutablePointer 混合
    var wlen = 0
    val wchk = extWstrChecksum("AB", wlen)

    // 5. 跨模块 public @Native
    val natRes = crossNative(4, 5)

    // 校验：v=17, x=9, y=3, big=(3,6,9)->optSum=18, nullSum=-999, wlen=2, wchk=65+66=131, natRes=45
    if (v != 17) return 1
    if (x != 9 || y != 3) return 2
    if (big.a != 3L || big.b != 6L || big.c != 9L) return 3
    if (optSum != 18L || nullSum != -999L) return 4
    if (wlen != 2 || wchk != 131) return 5
    if (natRes != 45) return 6
    return 100
}
)");

        fs::path fYkb = tmpRoot / "ffi_ykb";
        fs::path fYkn = tmpRoot / "ffi_ykn";
        YK_ASSERT_EQ(runCmdSilent(L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "ffi_app").wstring() + L"\" --bytecode --out \"" + fYkb.wstring() + L"\""), 0);
        YK_ASSERT_EQ(runCmdSilent(L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "ffi_app").wstring() + L"\" --aot --out \"" + fYkn.wstring() + L"\""), 0);

        auto runFfiCombo = [&](bool libAot, bool appAot) -> int32_t {
            YkSpace* sp = yk_space_create();
            YK_ASSERT_TRUE(sp != nullptr);
            yk_space_register_std_natives(sp);
            yk_space_set_external_enabled(sp, 1);
            YK_ASSERT_EQ(yk_space_add_external_search_dir(sp, extDllDir.string().c_str()), YK_OK);
            YK_ASSERT_EQ(yk::bind_raw_native(sp, "test_cross_nat", testCrossNativeAdd, {"Int", "Int"}, "Int"), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, libAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, (libAot ? (fYkn / "ffi_lib.ykn") : (fYkb / "ffi_lib.ykb")).string().c_str(), nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, (appAot ? (fYkn / "ffi_app.ykn") : (fYkb / "ffi_app.ykb")).string().c_str(), nullptr, 0u), YK_OK);
            int32_t rc = 0;
            YK_ASSERT_EQ(yk_space_call_main(sp, "ffi_app", &rc), YK_OK);
            yk_space_destroy(sp);
            return rc;
        };

        // 覆盖全部四种混跑组合：VM->VM、AOT->AOT、VM->AOT、AOT->VM
        YK_ASSERT_EQ(runFfiCombo(false, false), 100);
        YK_ASSERT_EQ(runFfiCombo(true, true), 100);
        YK_ASSERT_EQ(runFfiCombo(true, false), 100);
        YK_ASSERT_EQ(runFfiCombo(false, true), 100);

        // 改动 @MutablePointer -> @Pointer 必须触发 sigHash 变更并拒载旧下游
        auto ffiMutated = compileModToBytecode("ffi_lib", {{"Ffi.yk", R"(
public struct Big24(public var a: Long, public var b: Long, public var c: Long)

@External("yk_ext_test.dll", name = "yk_ext_inc_i32")
public fun extInc(@Pointer p: Int, delta: Int)

@External("yk_ext_test.dll", name = "yk_ext_swap_i32")
public fun extSwap(@MutablePointer a: Int, @MutablePointer b: Int)

@External("yk_ext_test.dll", name = "yk_ext_scale_big")
public fun extScaleBig(@MutablePointer p: Big24, k: Long)

@External("yk_ext_test.dll", name = "yk_ext_sum_big_opt")
public fun extSumBigOpt(@Pointer p: Big24?): Long

@External("yk_ext_test.dll", name = "yk_ext_wstr_checksum")
public fun extWstrChecksum(@WideString s: String?, @MutablePointer outLen: Int): Int

@Native("test_cross_nat")
public fun crossNative(a: Int, b: Int): Int
)"}},
                                               {}, true);
        {
            YkSpace* sp = yk_space_create();
            yk_space_register_std_natives(sp);
            yk_space_set_external_enabled(sp, 1);
            YK_ASSERT_EQ(yk_space_add_external_search_dir(sp, extDllDir.string().c_str()), YK_OK);
            YK_ASSERT_EQ(yk::bind_raw_native(sp, "test_cross_nat", testCrossNativeAdd, {"Int", "Int"}, "Int"), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module(sp, ffiMutated.data(), ffiMutated.size(), nullptr, 0u), YK_OK);
            YK_ASSERT_TRUE(yk_space_load_module_file(sp, (fYkb / "ffi_app.ykb").string().c_str(), nullptr, 0u) != YK_OK);
            YK_ASSERT_CONTAINS(yk_space_last_error(sp), "extInc");
            yk_space_destroy(sp);
        }
    }

    // =========================================================================
    // 3. Bug 4：依赖类含 internal 值类型私有字段与无标注推断字段 + 递归 GC 偏移布局指纹校验
    // =========================================================================
    {
        std::string uiSrcV1 = R"(
internal struct InternalMsg(internal var code: Int, internal var tag: String)

internal fun makeDefaultMsg(): InternalMsg = InternalMsg(7, "ok")

public class WinBox(public val id: Int) {
    private var explicitBuf: InternalMsg = InternalMsg(1, "init")
    private var inferredBuf = makeDefaultMsg()
    public var width: Int = 640

    public fun summary(): Int = id + width + explicitBuf.code + inferredBuf.code
}
)";
        std::string uiAppSrc = R"(
import ui_lib.*

internal fun main(): Int {
    val w = WinBox(10)
    // id(10) + width(640) + explicitBuf.code(1) + inferredBuf.code(7) = 658
    if (w.width != 640) return 1
    return w.summary()
}
)";
        writeTextFile(tmpRoot / "ui_lib" / "yaniko.module.yaml", "name: ui_lib\n");
        writeTextFile(tmpRoot / "ui_lib" / "src" / "Window.yk", uiSrcV1);
        writeTextFile(tmpRoot / "ui_app" / "yaniko.module.yaml", "name: ui_app\ndependencies:\n  ui_lib: ../ui_lib\n");
        writeTextFile(tmpRoot / "ui_app" / "src" / "Main.yk", uiAppSrc);

        fs::path uYkb = tmpRoot / "ui_ykb";
        fs::path uYkn = tmpRoot / "ui_ykn";
        YK_ASSERT_EQ(runCmdSilent(L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "ui_app").wstring() + L"\" --bytecode --out \"" + uYkb.wstring() + L"\""), 0);
        YK_ASSERT_EQ(runCmdSilent(L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "ui_app").wstring() + L"\" --aot --out \"" + uYkn.wstring() + L"\""), 0);

        auto runUiCombo = [&](bool libAot, bool appAot) -> int32_t {
            YkSpace* sp = yk_space_create();
            YK_ASSERT_TRUE(sp != nullptr);
            yk_space_register_std_natives(sp);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, libAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, (libAot ? (uYkn / "ui_lib.ykn") : (uYkb / "ui_lib.ykb")).string().c_str(), nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, (appAot ? (uYkn / "ui_app.ykn") : (uYkb / "ui_app.ykb")).string().c_str(), nullptr, 0u), YK_OK);
            int32_t rc = 0;
            YK_ASSERT_EQ(yk_space_call_main(sp, "ui_app", &rc), YK_OK);
            yk_space_destroy(sp);
            return rc;
        };
        YK_ASSERT_EQ(runUiCombo(false, false), 658);
        YK_ASSERT_EQ(runUiCombo(true, true), 658);
        YK_ASSERT_EQ(runUiCombo(true, false), 658);
        YK_ASSERT_EQ(runUiCombo(false, true), 658);

        // 下游直接引用上游 internal 类型或 internal 函数仍必须编译报错
        std::string errMsg;
        (void)compileModToBytecode("ui_bad", {{"Main.yk", "import ui_lib.*\ninternal fun main(): Int { val m = InternalMsg(1, \"x\"); return m.code }\n"}}, {{"ui_lib", false, {{"Window.yk", uiSrcV1}}}}, false, &errMsg);
        YK_ASSERT_TRUE(!errMsg.empty());

        // 4C：内部值类型 InternalMsg 字段顺序由 (Int, String) 改为 (String, Int)（大小均为 16B，但 GC 引用偏移变化！）
        // 仅重编 ui_lib 后装载旧 ui_app 必须因 WinBox 递归布局指纹变化被拒载！
        std::string uiSrcV2 = R"(
internal struct InternalMsg(internal var tag: String, internal var code: Int)

internal fun makeDefaultMsg(): InternalMsg = InternalMsg("ok", 7)

public class WinBox(public val id: Int) {
    private var explicitBuf: InternalMsg = InternalMsg("init", 1)
    private var inferredBuf = makeDefaultMsg()
    public var width: Int = 640

    public fun summary(): Int = id + width + explicitBuf.code + inferredBuf.code
}
)";
        auto uiV2Bytes = compileModToBytecode("ui_lib", {{"Window.yk", uiSrcV2}}, {}, true);
        {
            YkSpace* sp = yk_space_create();
            yk_space_register_std_natives(sp);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module(sp, uiV2Bytes.data(), uiV2Bytes.size(), nullptr, 0u), YK_OK);
            YK_ASSERT_TRUE(yk_space_load_module_file(sp, (uYkb / "ui_app.ykb").string().c_str(), nullptr, 0u) != YK_OK);
            YK_ASSERT_CONTAINS(yk_space_last_error(sp), "WinBox");
            yk_space_destroy(sp);
        }
    }
}

YK_TEST(multimodule_zeroed_checks) {
    std::string libDepSrc = R"(
namespace z_lib

public struct CleanPub(public var x: Int, public var s: String?)
public struct HiddenFieldPub(public val a: Int, internal val hidden: Int)
internal struct InternalOnly(public val a: Int)
)";
    std::vector<std::tuple<std::string, bool, std::vector<std::pair<std::string, std::string>>>> deps;
    deps.push_back(std::make_tuple(std::string("z_lib"), true, std::vector<std::pair<std::string, std::string>>{{"Lib.yk", libDepSrc}}));

    auto checkWithLib = [&](const std::string& appCode, bool expectOk, const std::string& expectSub) {
        std::string firstErr;
        (void)compileModToBytecode("z_app", {{"App.yk", appCode}}, deps, expectOk, &firstErr);
        if (!expectOk) {
            YK_ASSERT_CONTAINS(firstErr, expectSub);
        }
    };

    checkWithLib("import z_lib.*\ninternal fun main() { val p = zeroed<CleanPub>(); val arr = InlineArray<CleanPub, 2>() }\n", true, "");
    checkWithLib("import z_lib.*\ninternal fun main() { val p = zeroed<HiddenFieldPub>() }\n", false, "not visible at call site");
    checkWithLib("import z_lib.*\ninternal fun main() { val arr = InlineArray<HiddenFieldPub, 2>() }\n", false, "not visible at call site");
}

YK_TEST(multimodule_array_and_list) {
    yk::test::TempDirGuard temp("array");
    const auto& tmpRoot = temp.dir;

    fs::path yaniExe = fs::path(YK_DEFAULT_BIN_DIR) / "yani.exe";
    YK_ASSERT_TRUE(fs::exists(yaniExe));

    writeTextFile(tmpRoot / "arr_lib" / "yaniko.module.yaml", "name: arr_lib\n");
    writeTextFile(tmpRoot / "arr_lib" / "src" / "Lib.yk", R"(
namespace arr_lib

@Align(32)
public struct AlignedVec(public var a: Long, public var b: Long)

public fun makeWords(): Array<String> = arrayOf("alpha", "beta", "gamma")

public fun packVararg(vararg items: String): List<String> = items

public fun makeBoxes(n: Int): Array<AlignedVec> = Array<AlignedVec>(n) { i -> AlignedVec(i.toLong() + 10L, i.toLong() * 3L) }

public fun boxToAny(xs: List<Int>): AnyRef = xs
)");

    writeTextFile(tmpRoot / "arr_app" / "yaniko.module.yaml", R"(
name: arr_app
dependencies:
  arr_lib: ../arr_lib
)");
    writeTextFile(tmpRoot / "arr_app" / "src" / "Main.yk", R"(
import arr_lib.*

internal fun main(): Int {
    val w = makeWords()
    val w2 = Array<String>(3) { i ->
        if (i == 0) "alpha" else if (i == 1) "beta" else "gamma"
    }
    val eqOk = if (w == w2 && w !== w2 && w.hashCode() == w2.hashCode()) 1 else 0

    val vList = packVararg("one", "two")
    val varargOk = if ((vList is Array<String>) && vList.size == 2 && vList[1] == "two" && vList.toString() == "[one, two]") 10 else 0

    val boxes = makeBoxes(3)
    boxes[1].a += 5L
    var boxSum = 0L
    for (bx in boxes) {
        boxSum += bx.a + bx.b
    }
    // boxes: (10+0) + (16+3) + (12+6) = 47
    val boxOk = if (boxSum == 47L) 100 else 0

    val anyL = boxToAny(listOf(4, 5))
    val isListInt = if (anyL is List<Int>) 1000 else 0
    val localI = listOf(4, 5)
    val isArrInt = if (localI is Array<Int>) 10000 else 0

    return eqOk + varargOk + boxOk + isListInt + isArrInt
}
)");

    fs::path outYkb = tmpRoot / "out_ykb";
    fs::path outYkn = tmpRoot / "out_ykn";
    YK_ASSERT_EQ(runCmdSilent(L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "arr_app").wstring() + L"\" --bytecode --out \"" + outYkb.wstring() + L"\""), 0);
    YK_ASSERT_EQ(runCmdSilent(L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "arr_app").wstring() + L"\" --aot --out \"" + outYkn.wstring() + L"\""), 0);

    yk_vm_install();
    auto runPair = [&](bool libAot, bool appAot) -> int32_t {
        YkSpace* sp = yk_space_create();
        YK_ASSERT_TRUE(sp != nullptr);
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, libAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        fs::path libP = libAot ? (outYkn / "arr_lib.ykn") : (outYkb / "arr_lib.ykb");
        fs::path appP = appAot ? (outYkn / "arr_app.ykn") : (outYkb / "arr_app.ykb");
        YK_ASSERT_EQ(yk_space_load_module_file(sp, libP.string().c_str(), nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, appP.string().c_str(), nullptr, 0u), YK_OK);
        int32_t rc = 0;
        YK_ASSERT_EQ(yk_space_call_main(sp, "arr_app", &rc), YK_OK);
        yk_space_destroy(sp);
        return rc;
    };

    YK_ASSERT_EQ(runPair(false, false), 11111);
    YK_ASSERT_EQ(runPair(true, true), 11111);
    YK_ASSERT_EQ(runPair(true, false), 11111);
    YK_ASSERT_EQ(runPair(false, true), 11111);
}

YK_TEST(multimodule_slice_and_sort) {
    yk::test::TempDirGuard temp("slice");
    const auto& tmpRoot = temp.dir;
    fs::path yaniExe = fs::path(YK_DEFAULT_BIN_DIR) / "yani.exe";
    fs::path extDllDir = fs::path(YK_DEFAULT_BIN_DIR).parent_path() / "ext_test_dll";

    writeTextFile(tmpRoot / "slice_lib" / "yaniko.module.yaml", R"(
name: slice_lib
version: "0.1.0"
src: src
)");
    writeTextFile(tmpRoot / "slice_lib" / "src" / "Lib.yk", R"(
namespace slice_lib

public class BoxItem(public val rank: Int) : Comparable<BoxItem> {
    public override operator fun compareTo(other: BoxItem): Int = this.rank.compareTo(other.rank)
}

@External("yk_ext_test.dll", name = "yk_ext_sum_i32_ptr_opt")
public fun extSumI32Slice(@Pointer p: Slice<Int>?, count: Int): Int

@External("yk_ext_test.dll", name = "yk_ext_scale_i32_arr")
public fun extScaleI32Mut(@MutablePointer p: MutableSlice<Int>?, count: Int, factor: Int): Int

public fun foldSliceSum(s: Slice<Int>): Int {
    var total = 0
    for (v in s) {
        total += v
    }
    return total
}

public fun sortItems(items: MutableSlice<BoxItem>) {
    items.sort()
}

public fun readBE32(bytes: Slice<UByte>, offset: Int): Int = bytes.readInt32BE(offset)
)");

    writeTextFile(tmpRoot / "slice_app" / "yaniko.module.yaml", R"(
name: slice_app
version: "0.1.0"
src: src
dependencies:
  slice_lib: ../slice_lib
)");
    writeTextFile(tmpRoot / "slice_app" / "src" / "Main.yk", R"(
namespace slice_app
import slice_lib.*

internal fun main(): Int {
    val arr = arrayOf(10, 20, 30, 40, 50)
    val ro = arr.asSlice(1, 3)
    val ms = arr.asMutableSlice(2, 2)
    val extBefore = extSumI32Slice(ro, ro.size)
    val extScaled = extScaleI32Mut(ms, ms.size, 3)
    val loopAfter = foldSliceSum(ro)
    val zeroRead = extSumI32Slice(null, 0)

    val items = arrayOf(BoxItem(30), BoxItem(10), BoxItem(20))
    sortItems(items.asMutableSlice())
    val tags = arrayOf("zeta", "alpha", "mu")
    tags.sort()

    val bytes = Array<UByte>(8)
    bytes.writeInt32BE(2, 0x01020304)
    val beVal = readBE32(bytes.asSlice(2, 4), 0)

    if (extBefore == 90 && extScaled == 210 && loopAfter == 230 && zeroRead == -777 &&
        items[0].rank == 10 && items[2].rank == 30 && tags[0] == "alpha" && "ab" < "ac" && beVal == 0x01020304) {
        return 30303
    }
    return -1
}
)");

    fs::path outYkb = tmpRoot / "out_ykb";
    fs::path outYkn = tmpRoot / "out_ykn";
    YK_ASSERT_EQ(runCmdSilent(L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "slice_app").wstring() + L"\" --bytecode --out \"" + outYkb.wstring() + L"\""), 0);
    YK_ASSERT_EQ(runCmdSilent(L"\"" + yaniExe.wstring() + L"\" build \"" + (tmpRoot / "slice_app").wstring() + L"\" --aot --out \"" + outYkn.wstring() + L"\""), 0);

    yk_vm_install();
    auto runPair = [&](bool libAot, bool appAot) -> int32_t {
        YkSpace* sp = yk_space_create();
        YK_ASSERT_TRUE(sp != nullptr);
        yk_space_register_std_natives(sp);
        yk_space_set_external_enabled(sp, 1);
        YK_ASSERT_EQ(yk_space_add_external_search_dir(sp, extDllDir.string().c_str()), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, libAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        fs::path libP = libAot ? (outYkn / "slice_lib.ykn") : (outYkb / "slice_lib.ykb");
        fs::path appP = appAot ? (outYkn / "slice_app.ykn") : (outYkb / "slice_app.ykb");
        YK_ASSERT_EQ(yk_space_load_module_file(sp, libP.string().c_str(), nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, appP.string().c_str(), nullptr, 0u), YK_OK);
        int32_t rc = 0;
        YK_ASSERT_EQ(yk_space_call_main(sp, "slice_app", &rc), YK_OK);
        yk_space_destroy(sp);
        return rc;
    };

    YK_ASSERT_EQ(runPair(false, false), 30303);
    YK_ASSERT_EQ(runPair(true, true), 30303);
    YK_ASSERT_EQ(runPair(true, false), 30303);
    YK_ASSERT_EQ(runPair(false, true), 30303);
}
