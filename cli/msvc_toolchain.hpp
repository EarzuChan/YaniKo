#pragma once

#include <filesystem>
#include <string>

namespace yk::cli {

enum class TargetArch {
    X64,
    Arm64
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
bool compileImageSupportObj(const MsvcEnv& env, const std::filesystem::path& supportCFile, const std::filesystem::path& outObjFile, const std::filesystem::path& includeDir, std::string& outErr);
bool compileC11ToYkn(const MsvcEnv& env, const std::filesystem::path& cFile, const std::filesystem::path& yknFile, const std::filesystem::path& includeDir, const std::filesystem::path& imageSupportObj, bool debugMode, std::string& outErr);
ExecResult runExecutable(const std::filesystem::path& exePath, bool inheritStd);

} // namespace yk::cli
