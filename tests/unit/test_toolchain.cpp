#include "llvm_toolchain.hpp"
#include "local_config.hpp"
#include "test_framework.hpp"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct TempDirGuard {
    fs::path root;
    ~TempDirGuard() {
        if (!root.empty()) {
            std::error_code ec;
            fs::remove_all(root, ec);
        }
    }
};

fs::path makeTempRoot(const std::string& tag) {
    fs::path p = fs::temp_directory_path() / ("yk_tc_test_" + tag + "_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p, ec);
    return p;
}

void writeFile(const fs::path& p, const std::string& content) {
    std::error_code ec;
    if (p.has_parent_path()) {
        fs::create_directories(p.parent_path(), ec);
    }
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs << content;
}

void createFakeLlvmRoot(const fs::path& rootDir, bool withClang = true, bool withLldLink = true) {
    if (withClang) {
        writeFile(rootDir / "bin" / "clang.exe", "fake");
    }
    if (withLldLink) {
        writeFile(rootDir / "bin" / "lld-link.exe", "fake");
    }
}

std::string pathToUtf8(const fs::path& p) {
    auto u8 = p.generic_u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

} // namespace

YK_TEST(local_config_yaml_parsing_and_strict_validation) {
    TempDirGuard guard{makeTempRoot("local_yaml")};
    fs::path cfgPath = guard.root / "proj" / "yaniko.local.yaml";

    // 1. 合法相对路径按 yaniko.local.yaml 所在目录解析
    {
        yk::cli::LocalConfig cfg;
        std::string err;
        bool ok = yk::cli::parseLocalConfigYaml("# local override\nllvm_dir: ../my_llvm # comment\n", cfgPath, cfg, err);
        YK_ASSERT_TRUE(ok);
        YK_ASSERT_TRUE(cfg.found);
        YK_ASSERT_TRUE(cfg.hasLlvmDir);
        std::error_code ec;
        fs::path expected = fs::weakly_canonical(guard.root / "my_llvm", ec);
        YK_ASSERT_EQ(pathToUtf8(cfg.llvmDir.lexically_normal()), pathToUtf8(expected.lexically_normal()));
    }

    // 2. 空文件 / 纯注释文件合法且 hasLlvmDir == false
    {
        yk::cli::LocalConfig cfg;
        std::string err;
        bool ok = yk::cli::parseLocalConfigYaml("# empty local config\n\n", cfgPath, cfg, err);
        YK_ASSERT_TRUE(ok);
        YK_ASSERT_TRUE(cfg.found);
        YK_ASSERT_TRUE(!cfg.hasLlvmDir);
    }

    // 3. 严格拒绝未知键、重复键、Tab、YAML 1.1 布尔、锚点、标签、多文档、内联集合与空值
    std::vector<std::string> badCases = {
        "unknown_key: foo\n",       "llvm_dir: C:/LLVM\nllvm_dir: D:/LLVM\n",
        "\tllvm_dir: C:/LLVM\n",    "llvm_dir: yes\n",
        "llvm_dir: true\n",         "llvm_dir: &anc C:/LLVM\n",
        "llvm_dir: !str C:/LLVM\n", "---\nllvm_dir: C:/LLVM\n",
        "llvm_dir: [a, b]\n",       "llvm_dir:\n",
    };
    for (const auto& bad : badCases) {
        yk::cli::LocalConfig cfg;
        std::string err;
        bool ok = yk::cli::parseLocalConfigYaml(bad, cfgPath, cfg, err);
        YK_ASSERT_TRUE(!ok);
        YK_ASSERT_TRUE(!err.empty());
    }
}

YK_TEST(llvm_toolchain_four_level_priority_and_fail_fast) {
    TempDirGuard guard{makeTempRoot("priority")};

    fs::path llvmCli = guard.root / "llvm_cli";
    fs::path llvmEnv = guard.root / "llvm_env";
    fs::path llvmRootCfg = guard.root / "llvm_root_cfg";
    fs::path llvmSubCfg = guard.root / "llvm_sub_cfg";
    fs::path exeDir = guard.root / "sdk_bin";
    fs::path llvmAdj = exeDir / "toolchain";
    fs::path llvmPath = guard.root / "llvm_path";
    fs::path llvmBroken = guard.root / "llvm_broken";

    createFakeLlvmRoot(llvmCli, true, true);
    createFakeLlvmRoot(llvmEnv, true, true);
    createFakeLlvmRoot(llvmRootCfg, true, true);
    createFakeLlvmRoot(llvmSubCfg, true, true);
    createFakeLlvmRoot(llvmAdj, true, true);
    createFakeLlvmRoot(llvmPath, true, true);
    createFakeLlvmRoot(llvmBroken, true, false); // 缺 lld-link.exe

    fs::path repoRoot = guard.root / "repo";
    fs::path modA = repoRoot / "mods" / "mod_a";
    fs::path modB = repoRoot / "mods" / "mod_b";
    fs::create_directories(modA);
    fs::create_directories(modB);

    // 仓库根目录放一份 yaniko.local.yaml，mod_b 自己放一份更近的 yaniko.local.yaml
    writeFile(repoRoot / "yaniko.local.yaml", "llvm_dir: \"" + pathToUtf8(llvmRootCfg) + "\"\n");
    writeFile(modB / "yaniko.local.yaml", "llvm_dir: \"" + pathToUtf8(llvmSubCfg) + "\"\n");

    // 1. --llvm-dir 最高优先级
    {
        yk::cli::LlvmDiscoveryOptions opts;
        opts.cliLlvmDir = llvmCli;
        opts.envLlvmDir = pathToUtf8(llvmEnv);
        opts.useProcessEnv = false;
        opts.targetStartDir = modB;
        opts.exeDir = exeDir;
        opts.pathEnvOverride = pathToUtf8(llvmPath / "bin");
        opts.useProcessPath = false;

        yk::cli::LlvmToolchain tc;
        std::string err;
        YK_ASSERT_TRUE(yk::cli::discoverLlvmToolchain(yk::cli::TargetArch::X64, opts, tc, err));
        YK_ASSERT_TRUE(tc.source == yk::cli::ToolchainSource::CliFlag);
        YK_ASSERT_EQ(pathToUtf8(tc.clangExe), pathToUtf8(llvmCli / "bin" / "clang.exe"));
    }

    // 2. YANI_LLVM_DIR 次高优先级（优先于 yaniko.local.yaml / toolchain / PATH）
    {
        yk::cli::LlvmDiscoveryOptions opts;
        opts.envLlvmDir = pathToUtf8(llvmEnv);
        opts.useProcessEnv = false;
        opts.targetStartDir = modB;
        opts.exeDir = exeDir;
        opts.pathEnvOverride = pathToUtf8(llvmPath / "bin");
        opts.useProcessPath = false;

        yk::cli::LlvmToolchain tc;
        std::string err;
        YK_ASSERT_TRUE(yk::cli::discoverLlvmToolchain(yk::cli::TargetArch::X64, opts, tc, err));
        YK_ASSERT_TRUE(tc.source == yk::cli::ToolchainSource::EnvVar);
        YK_ASSERT_EQ(pathToUtf8(tc.clangExe), pathToUtf8(llvmEnv / "bin" / "clang.exe"));
    }

    // 3a. mod_a 向上找到仓库根的 yaniko.local.yaml
    {
        yk::cli::LlvmDiscoveryOptions opts;
        opts.useProcessEnv = false;
        opts.targetStartDir = modA;
        opts.exeDir = exeDir;
        opts.pathEnvOverride = pathToUtf8(llvmPath / "bin");
        opts.useProcessPath = false;

        yk::cli::LlvmToolchain tc;
        std::string err;
        YK_ASSERT_TRUE(yk::cli::discoverLlvmToolchain(yk::cli::TargetArch::X64, opts, tc, err));
        YK_ASSERT_TRUE(tc.source == yk::cli::ToolchainSource::LocalConfig);
        YK_ASSERT_EQ(pathToUtf8(tc.clangExe.lexically_normal()), pathToUtf8((llvmRootCfg / "bin" / "clang.exe").lexically_normal()));
    }

    // 3b. mod_b 优先命中自身更近的 yaniko.local.yaml
    {
        yk::cli::LlvmDiscoveryOptions opts;
        opts.useProcessEnv = false;
        opts.targetStartDir = modB;
        opts.exeDir = exeDir;
        opts.pathEnvOverride = pathToUtf8(llvmPath / "bin");
        opts.useProcessPath = false;

        yk::cli::LlvmToolchain tc;
        std::string err;
        YK_ASSERT_TRUE(yk::cli::discoverLlvmToolchain(yk::cli::TargetArch::X64, opts, tc, err));
        YK_ASSERT_TRUE(tc.source == yk::cli::ToolchainSource::LocalConfig);
        YK_ASSERT_EQ(pathToUtf8(tc.clangExe.lexically_normal()), pathToUtf8((llvmSubCfg / "bin" / "clang.exe").lexically_normal()));
    }

    // 4. 无 yaniko.local.yaml 时命中 <exeDir>/toolchain/
    fs::path isolatedDir = guard.root / "no_local_cfg";
    fs::create_directories(isolatedDir);
    {
        yk::cli::LlvmDiscoveryOptions opts;
        opts.useProcessEnv = false;
        opts.targetStartDir = isolatedDir;
        opts.exeDir = exeDir;
        opts.pathEnvOverride = pathToUtf8(llvmPath / "bin");
        opts.useProcessPath = false;

        yk::cli::LlvmToolchain tc;
        std::string err;
        YK_ASSERT_TRUE(yk::cli::discoverLlvmToolchain(yk::cli::TargetArch::X64, opts, tc, err));
        YK_ASSERT_TRUE(tc.source == yk::cli::ToolchainSource::AdjacentToolchain);
        YK_ASSERT_EQ(pathToUtf8(tc.clangExe), pathToUtf8(llvmAdj / "bin" / "clang.exe"));
    }

    // 5. 无相邻 toolchain/ 时回落到 PATH
    {
        yk::cli::LlvmDiscoveryOptions opts;
        opts.useProcessEnv = false;
        opts.targetStartDir = isolatedDir;
        opts.exeDir = guard.root / "empty_exe_dir";
        opts.pathEnvOverride = pathToUtf8(llvmPath / "bin");
        opts.useProcessPath = false;

        yk::cli::LlvmToolchain tc;
        std::string err;
        YK_ASSERT_TRUE(yk::cli::discoverLlvmToolchain(yk::cli::TargetArch::X64, opts, tc, err));
        YK_ASSERT_TRUE(tc.source == yk::cli::ToolchainSource::SystemPath);
        YK_ASSERT_EQ(pathToUtf8(tc.clangExe), pathToUtf8(llvmPath / "bin" / "clang.exe"));
    }

    // 6. Fail-Fast：--llvm-dir 缺 lld-link.exe 时严禁回退到后续层级
    {
        yk::cli::LlvmDiscoveryOptions opts;
        opts.cliLlvmDir = llvmBroken;
        opts.useProcessEnv = false;
        opts.targetStartDir = modA;
        opts.exeDir = exeDir;
        opts.pathEnvOverride = pathToUtf8(llvmPath / "bin");
        opts.useProcessPath = false;

        yk::cli::LlvmToolchain tc;
        std::string err;
        YK_ASSERT_TRUE(!yk::cli::discoverLlvmToolchain(yk::cli::TargetArch::X64, opts, tc, err));
        YK_ASSERT_TRUE(err.find("lld-link.exe") != std::string::npos);
    }

    // 7. Fail-Fast：yaniko.local.yaml 指向缺失工具链时严禁回退到 toolchain/ 或 PATH
    fs::path brokenMod = guard.root / "broken_mod";
    writeFile(brokenMod / "yaniko.local.yaml", "llvm_dir: \"" + pathToUtf8(llvmBroken) + "\"\n");
    {
        yk::cli::LlvmDiscoveryOptions opts;
        opts.useProcessEnv = false;
        opts.targetStartDir = brokenMod;
        opts.exeDir = exeDir;
        opts.pathEnvOverride = pathToUtf8(llvmPath / "bin");
        opts.useProcessPath = false;

        yk::cli::LlvmToolchain tc;
        std::string err;
        YK_ASSERT_TRUE(!yk::cli::discoverLlvmToolchain(yk::cli::TargetArch::X64, opts, tc, err));
        YK_ASSERT_TRUE(err.find("lld-link.exe") != std::string::npos);
    }

    // 8. 四级全空时输出清晰英文错误
    {
        yk::cli::LlvmDiscoveryOptions opts;
        opts.useProcessEnv = false;
        opts.targetStartDir = isolatedDir;
        opts.exeDir = guard.root / "empty_exe_dir";
        opts.pathEnvOverride = "";
        opts.useProcessPath = false;

        yk::cli::LlvmToolchain tc;
        std::string err;
        YK_ASSERT_TRUE(!yk::cli::discoverLlvmToolchain(yk::cli::TargetArch::X64, opts, tc, err));
        YK_ASSERT_TRUE(err.find("not found") != std::string::npos);
    }

    // 9. 兼容显式传入直接含 clang.exe 与 lld-link.exe 的扁平 bin 目录（以及缺失工具时同样 Fail-Fast）
    fs::path flatBin = guard.root / "llvm_flat_bin";
    writeFile(flatBin / "clang.exe", "fake");
    writeFile(flatBin / "lld-link.exe", "fake");
    fs::path flatBroken = guard.root / "llvm_flat_broken";
    writeFile(flatBroken / "clang.exe", "fake");
    {
        yk::cli::LlvmDiscoveryOptions opts;
        opts.cliLlvmDir = flatBin;
        opts.useProcessEnv = false;
        opts.useProcessPath = false;

        yk::cli::LlvmToolchain tc;
        std::string err;
        YK_ASSERT_TRUE(yk::cli::discoverLlvmToolchain(yk::cli::TargetArch::X64, opts, tc, err));
        YK_ASSERT_TRUE(tc.source == yk::cli::ToolchainSource::CliFlag);
        YK_ASSERT_EQ(pathToUtf8(tc.clangExe), pathToUtf8(flatBin / "clang.exe"));

        opts.cliLlvmDir = flatBroken;
        opts.pathEnvOverride = pathToUtf8(llvmPath / "bin");
        YK_ASSERT_TRUE(!yk::cli::discoverLlvmToolchain(yk::cli::TargetArch::X64, opts, tc, err));
        YK_ASSERT_TRUE(err.find("lld-link.exe") != std::string::npos);
    }
}
