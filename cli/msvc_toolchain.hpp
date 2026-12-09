#pragma once

#include <filesystem>
#include <string>

namespace yk::cli {

enum class TargetArch {
    X64,
    Arm64
};

enum class CrtKind {
    Md,
    Mt
};

struct MsvcEnv {
    TargetArch arch = TargetArch::X64;
    std::string vsPath;
    std::string vsVersion;
    std::string path;
    std::string include;
    std::string lib;
    std::string libPath;
};

struct ExecResult {
    bool launched = false;
    int exitCode = -1;
    std::string stdoutText;
    std::string stderrText;
};

bool discoverMsvcEnv(TargetArch arch, const std::filesystem::path& cacheDir, MsvcEnv& outEnv, std::string& outErr);
bool compileC11ToLib(const MsvcEnv& env, const std::filesystem::path& cFile, const std::filesystem::path& libFile, const std::filesystem::path& includeDir, CrtKind crt, bool debugMode, std::string& outErr);
bool linkAotExecutable(const MsvcEnv& env, const std::filesystem::path& entryCFile, const std::filesystem::path& hostMainObj, const std::filesystem::path& modLib, const std::filesystem::path& ykrtCoreLib,
                       const std::filesystem::path& includeDir, const std::filesystem::path& outExe, CrtKind crt, bool debugMode, std::string& outErr);
ExecResult runExecutable(const std::filesystem::path& exePath, bool inheritStd);

} // namespace yk::cli
