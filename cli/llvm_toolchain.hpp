#pragma once

#include <filesystem>
#include <string>

namespace yk::cli {

enum class TargetArch {
    X64,
    Arm64
};

enum class ToolchainSource {
    None,
    CliFlag,
    EnvVar,
    LocalConfig,
    AdjacentToolchain,
    SystemPath
};

struct LlvmDiscoveryOptions {
    std::filesystem::path cliLlvmDir;
    std::string envLlvmDir;
    bool useProcessEnv = true;
    std::filesystem::path targetStartDir;
    std::filesystem::path exeDir;
    std::string pathEnvOverride;
    bool useProcessPath = true;
};

struct LlvmToolchain {
    TargetArch arch = TargetArch::X64;
    ToolchainSource source = ToolchainSource::None;
    std::filesystem::path clangExe;
    std::filesystem::path lldLinkExe;
    std::filesystem::path localConfigPath;
};

struct ExecResult {
    bool launched = false;
    int exitCode = -1;
    std::string stdoutText;
    std::string stderrText;
};

// 四级探测 Clang + lld-link：
// 1) --llvm-dir / YANI_LLVM_DIR（LLVM 根目录或直接含 clang.exe 与 lld-link.exe 的 bin 目录；缺失直接 Fail-Fast）
// 2) 最近祖先目录 yaniko.local.yaml 的 llvm_dir（LLVM 根目录或直接含工具的 bin 目录；缺失或未知键直接 Fail-Fast）
// 3) yani.exe 同级 toolchain/ 目录
// 4) 系统 PATH
bool discoverLlvmToolchain(TargetArch arch, const LlvmDiscoveryOptions& opts, LlvmToolchain& outToolchain, std::string& outErr);

bool compileImageSupportObj(const LlvmToolchain& tc, const std::filesystem::path& supportCFile, const std::filesystem::path& outObjFile, const std::filesystem::path& includeDir, std::string& outErr);

bool compileC11ToYkn(const LlvmToolchain& tc, const std::filesystem::path& cFile, const std::filesystem::path& yknFile, const std::filesystem::path& includeDir, const std::filesystem::path& imageSupportObj, bool debugMode,
                     std::string& outErr);

ExecResult runExecutable(const std::filesystem::path& exePath, bool inheritStd);

} // namespace yk::cli
