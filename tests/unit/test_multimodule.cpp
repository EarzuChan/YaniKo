#include "common/manifest.hpp"
#include "test_framework.hpp"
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

YK_TEST(m4_yani_yaml_strict_1_2_parsing_and_validation) {
    fs::path tmpRoot = fs::temp_directory_path() / ("yk_yaml_test_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(tmpRoot, ec);
    fs::create_directories(tmpRoot, ec);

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

    fs::remove_all(tmpRoot, ec);
}

YK_TEST(m4_private_dep_isolation_and_two_tier_std) {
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
        compileModToBytecode("math_no_imp", {{"a.yk", "fun main(): Int = abs(-5)\n"}}, {}, false, &err);
        YK_ASSERT_FALSE(err.empty());
    }
    {
        auto bc = compileModToBytecode("math_with_imp", {{"a.yk", "import std.math.*\nfun main(): Int = clamp(abs(-12), 1, 9)\n"}}, {}, true);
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
                                           {"src/A.yk", "private struct LocalTag(val v: Int)\nprivate fun helper(): Int = LocalTag(10).v\nfun abs(x: Int): Int = x + 100\n"},
                                           {"src/B.yk", "private struct LocalTag(val a: Int, val b: Int)\nprivate fun helper(): Int = LocalTag(3, 4).a + LocalTag(3, 4).b\npublic fun callB(): Int = helper()\n"},
                                           {"src/Sub1.yk", "namespace scoped_mod.s1\npublic fun tagVal(): Int = 20\n"},
                                           {"src/Sub2.yk", "namespace scoped_mod.s2\npublic fun tagVal(): Int = 30\n"},
                                           {"src/Main.yk", "import scoped_mod.s1.tagVal as t1\nimport scoped_mod.s2.tagVal as t2\nfun main(): Int = abs(-5) + callB() + t1() + t2()\n"},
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

YK_TEST(m4_contract_fingerprints_and_missing_dep_rejection) {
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
        YK_ASSERT_EQ(yk_space_call(sp, "user", "runAll", nullptr, &out), YK_OK);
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

YK_TEST(m4_diamond_multimodule_four_way_ykn_ykb_interop) {
    fs::path tmpRoot = fs::temp_directory_path() / ("yk_diamond_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(tmpRoot, ec);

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

fun main(): Int = runDiamond()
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

    fs::remove_all(tmpRoot, ec);
}

YK_TEST(m4_multimodule_align_spread_churn_and_transitive_priv_isolation) {
    fs::path tmpRoot = fs::temp_directory_path() / ("yk_m4_edges_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(tmpRoot, ec);

    fs::path yaniExe = fs::path(YK_DEFAULT_BIN_DIR) / "yani.exe";

    // 1. 传递私有依赖隔离（app -> mid -> leaf_priv，mid 未标记 api: true 时 app 不可直接 import leaf_priv）
    {
        writeTextFile(tmpRoot / "t_leaf" / "yaniko.module.yaml", "name: leaf_priv\n");
        writeTextFile(tmpRoot / "t_leaf" / "src" / "Leaf.yk", "public fun hiddenLeaf(): Int = 77\n");
        writeTextFile(tmpRoot / "t_mid" / "yaniko.module.yaml", "name: mid_mod\ndependencies:\n  leaf_priv: ../t_leaf\n");
        writeTextFile(tmpRoot / "t_mid" / "src" / "Mid.yk", "import leaf_priv.hiddenLeaf\npublic fun callMid(): Int = hiddenLeaf()\n");
        writeTextFile(tmpRoot / "t_app_bad" / "yaniko.module.yaml", "name: app_bad\ndependencies:\n  mid_mod: ../t_mid\n");
        writeTextFile(tmpRoot / "t_app_bad" / "src" / "App.yk", "import leaf_priv.hiddenLeaf\nfun main(): Int = hiddenLeaf()\n");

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

fun sumAll(vararg nums: Int): Int {
    var total = 0
    for (n in nums) {
        total += n
    }
    return total
}

fun main(): Int {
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

    fs::remove_all(tmpRoot, ec);
}
