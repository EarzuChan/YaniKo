#include "llvm_toolchain.hpp"
#include "local_config.hpp"

#include <windows.h>

#include <sstream>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace yk::cli {

namespace {

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) {
        return L"";
    }
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) {
        return L"";
    }
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), len);
    return w;
}

std::string pathToUtf8(const fs::path& p) {
    auto u8 = p.generic_u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

std::string getEnvUtf8(const wchar_t* name) {
    DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
    if (need == 0) {
        return "";
    }
    std::wstring buf(need, L'\0');
    DWORD got = GetEnvironmentVariableW(name, buf.data(), need);
    if (got == 0) {
        return "";
    }
    buf.resize(got);
    int n = WideCharToMultiByte(CP_UTF8, 0, buf.data(), static_cast<int>(buf.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) {
        return "";
    }
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, buf.data(), static_cast<int>(buf.size()), out.data(), n, nullptr, nullptr);
    return out;
}

void readPipe(HANDLE h, std::string& out) {
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n > 0) {
        out.append(buf, n);
    }
}

ExecResult spawnCaptured(const std::wstring& cmdLine, bool inheritStd) {
    ExecResult res;
    if (inheritStd) {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::wstring mutableCmd = cmdLine;
        BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
        if (!ok) {
            return res;
        }
        res.launched = true;
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        res.exitCode = static_cast<int>(code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return res;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE outRead = nullptr;
    HANDLE outWrite = nullptr;
    HANDLE errRead = nullptr;
    HANDLE errWrite = nullptr;
    if (!CreatePipe(&outRead, &outWrite, &sa, 0) || !CreatePipe(&errRead, &errWrite, &sa, 0)) {
        return res;
    }
    SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = outWrite;
    si.hStdError = errWrite;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdLine;
    BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    CloseHandle(outWrite);
    CloseHandle(errWrite);

    if (!ok) {
        DWORD winErr = GetLastError();
        res.stderrText = "CreateProcessW failed with Win32 error " + std::to_string(winErr);
        CloseHandle(outRead);
        CloseHandle(errRead);
        return res;
    }

    res.launched = true;
    std::thread errThread([&]() { readPipe(errRead, res.stderrText); });
    readPipe(outRead, res.stdoutText);
    errThread.join();
    CloseHandle(outRead);
    CloseHandle(errRead);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    res.exitCode = static_cast<int>(code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return res;
}

bool checkBinDirHasTools(const fs::path& binDir, fs::path& outClang, fs::path& outLldLink) {
    std::error_code ec;
    fs::path clangPath = binDir / "clang.exe";
    fs::path lldPath = binDir / "lld-link.exe";
    if (fs::exists(clangPath, ec) && fs::is_regular_file(clangPath, ec) && fs::exists(lldPath, ec) && fs::is_regular_file(lldPath, ec)) {
        outClang = std::move(clangPath);
        outLldLink = std::move(lldPath);
        return true;
    }
    return false;
}

bool validateExplicitLlvmDir(const fs::path& dir, const std::string& originDesc, fs::path& outClang, fs::path& outLldLink, std::string& outErr) {
    fs::path binDir = dir / "bin";
    if (checkBinDirHasTools(binDir, outClang, outLldLink) || checkBinDirHasTools(dir, outClang, outLldLink)) {
        return true;
    }
    std::error_code ec;
    fs::path probeDir = (fs::exists(binDir, ec) && fs::is_directory(binDir, ec)) ? binDir : dir;
    std::string prefix = (probeDir == binDir) ? "bin/" : "";
    bool hasClang = fs::exists(probeDir / "clang.exe", ec) && fs::is_regular_file(probeDir / "clang.exe", ec);
    bool hasLld = fs::exists(probeDir / "lld-link.exe", ec) && fs::is_regular_file(probeDir / "lld-link.exe", ec);
    std::string missing;
    if (!hasClang && !hasLld) {
        missing = prefix + "clang.exe and " + prefix + "lld-link.exe";
    } else if (!hasClang) {
        missing = prefix + "clang.exe";
    } else {
        missing = prefix + "lld-link.exe";
    }
    outErr = "LLVM toolchain configured via " + originDesc + " ('" + pathToUtf8(dir) + "') is invalid: missing " + missing + " (expected an LLVM root or bin directory containing clang.exe and lld-link.exe)";
    return false;
}

bool findToolsInPath(const std::string& pathEnv, fs::path& outClang, fs::path& outLldLink) {
    std::vector<fs::path> dirs;
    std::stringstream ss(pathEnv);
    std::string item;
    while (std::getline(ss, item, ';')) {
        if (item.empty()) {
            continue;
        }
        if (item.size() >= 2 && item.front() == '"' && item.back() == '"') {
            item = item.substr(1, item.size() - 2);
        }
        if (!item.empty()) {
            dirs.emplace_back(utf8ToWide(item));
        }
    }

    // 优先匹配同一目录下同时存在 clang.exe 与 lld-link.exe 的官方 LLVM 工具链目录
    for (const auto& d : dirs) {
        if (checkBinDirHasTools(d, outClang, outLldLink)) {
            return true;
        }
    }

    // 次选：PATH 中分别找到 clang.exe 与 lld-link.exe
    std::error_code ec;
    fs::path foundClang;
    fs::path foundLld;
    for (const auto& d : dirs) {
        if (foundClang.empty()) {
            fs::path c = d / "clang.exe";
            if (fs::exists(c, ec) && fs::is_regular_file(c, ec)) {
                foundClang = c;
            }
        }
        if (foundLld.empty()) {
            fs::path l = d / "lld-link.exe";
            if (fs::exists(l, ec) && fs::is_regular_file(l, ec)) {
                foundLld = l;
            }
        }
        if (!foundClang.empty() && !foundLld.empty()) {
            outClang = std::move(foundClang);
            outLldLink = std::move(foundLld);
            return true;
        }
    }
    return false;
}

std::wstring targetTripleForArch(TargetArch arch) {
    return (arch == TargetArch::Arm64) ? L"aarch64-pc-windows-msvc" : L"x86_64-pc-windows-msvc";
}

} // namespace

bool discoverLlvmToolchain(TargetArch arch, const LlvmDiscoveryOptions& opts, LlvmToolchain& outToolchain, std::string& outErr) {
    outToolchain = LlvmToolchain{};
    outToolchain.arch = arch;

    // 1a. 命令行显式 --llvm-dir（缺失即 Fail-Fast，不回退）
    if (!opts.cliLlvmDir.empty()) {
        if (!validateExplicitLlvmDir(opts.cliLlvmDir, "--llvm-dir", outToolchain.clangExe, outToolchain.lldLinkExe, outErr)) {
            return false;
        }
        outToolchain.source = ToolchainSource::CliFlag;
        return true;
    }

    // 1b. 环境变量 YANI_LLVM_DIR（缺失即 Fail-Fast，不回退）
    std::string envDir = opts.envLlvmDir;
    if (envDir.empty() && opts.useProcessEnv) {
        envDir = getEnvUtf8(L"YANI_LLVM_DIR");
    }
    if (!envDir.empty()) {
        fs::path envRoot(utf8ToWide(envDir));
        if (!validateExplicitLlvmDir(envRoot, "YANI_LLVM_DIR", outToolchain.clangExe, outToolchain.lldLinkExe, outErr)) {
            return false;
        }
        outToolchain.source = ToolchainSource::EnvVar;
        return true;
    }

    // 2. 最近祖先目录的 yaniko.local.yaml（解析失败或 llvm_dir 缺失工具均 Fail-Fast，不回退）
    LocalConfig localCfg;
    if (!discoverLocalConfig(opts.targetStartDir, localCfg, outErr)) {
        return false;
    }
    if (localCfg.found && localCfg.hasLlvmDir) {
        outToolchain.localConfigPath = localCfg.configPath;
        if (!validateExplicitLlvmDir(localCfg.llvmDir, "yaniko.local.yaml (" + pathToUtf8(localCfg.configPath) + ")", outToolchain.clangExe, outToolchain.lldLinkExe, outErr)) {
            return false;
        }
        outToolchain.source = ToolchainSource::LocalConfig;
        return true;
    }

    // 3. yani.exe 同级相邻目录 <yani_dir>/toolchain/（兼容 toolchain/bin/ 与扁平 toolchain/）
    if (!opts.exeDir.empty()) {
        fs::path adjRoot = opts.exeDir / "toolchain";
        if (checkBinDirHasTools(adjRoot / "bin", outToolchain.clangExe, outToolchain.lldLinkExe) || checkBinDirHasTools(adjRoot, outToolchain.clangExe, outToolchain.lldLinkExe)) {
            outToolchain.source = ToolchainSource::AdjacentToolchain;
            return true;
        }
    }

    // 4. 系统 PATH
    std::string pathEnv = opts.pathEnvOverride;
    if (opts.useProcessPath && pathEnv.empty()) {
        pathEnv = getEnvUtf8(L"PATH");
    }
    if (!pathEnv.empty() && findToolsInPath(pathEnv, outToolchain.clangExe, outToolchain.lldLinkExe)) {
        outToolchain.source = ToolchainSource::SystemPath;
        return true;
    }

    outErr = "LLVM AOT toolchain (clang.exe and lld-link.exe) not found. Configure an LLVM root directory via --llvm-dir <dir>, YANI_LLVM_DIR, yaniko.local.yaml (llvm_dir), <yani_dir>/toolchain, or add LLVM bin to PATH";
    return false;
}

bool compileImageSupportObj(const LlvmToolchain& tc, const fs::path& supportCFile, const fs::path& outObjFile, const fs::path& includeDir, std::string& outErr) {
    if (tc.clangExe.empty()) {
        outErr = "LLVM toolchain has no clang.exe configured";
        return false;
    }

    std::error_code ec;
    if (outObjFile.has_parent_path()) {
        fs::create_directories(outObjFile.parent_path(), ec);
    }

    fs::path tmpObj = outObjFile;
    tmpObj += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L".obj";

    std::wstring cmd = L"\"" + tc.clangExe.wstring() + L"\" --target=" + targetTripleForArch(tc.arch) + L" -std=c11 -ffreestanding -nostdlibinc -O2 -fno-builtin -fno-stack-protector -funwind-tables -Wall -Wextra -Werror -I\"" +
                       includeDir.wstring() + L"\" -c \"" + supportCFile.wstring() + L"\" -o \"" + tmpObj.wstring() + L"\"";
    ExecResult res = spawnCaptured(cmd, false);
    if (!res.launched || res.exitCode != 0) {
        fs::remove(tmpObj, ec);
        outErr = "clang failed compiling image_support.c:\n" + res.stdoutText + res.stderrText;
        return false;
    }
    if (!MoveFileExW(tmpObj.c_str(), outObjFile.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        fs::remove(tmpObj, ec);
        if (!fs::exists(outObjFile, ec)) {
            outErr = "failed moving compiled image_support.obj into cache";
            return false;
        }
    }
    return true;
}

bool compileC11ToYkn(const LlvmToolchain& tc, const fs::path& cFile, const fs::path& yknFile, const fs::path& includeDir, const fs::path& imageSupportObj, bool debugMode, std::string& outErr) {
    if (tc.clangExe.empty() || tc.lldLinkExe.empty()) {
        outErr = "LLVM toolchain is missing clang.exe or lld-link.exe";
        return false;
    }

    std::error_code ec;
    if (yknFile.has_parent_path()) {
        fs::create_directories(yknFile.parent_path(), ec);
    }

    fs::path objFile = yknFile;
    objFile.replace_extension(".ykn.obj");
    fs::path pdbFile = yknFile;
    pdbFile.replace_extension(".pdb");
    fs::path tmpImplib = yknFile;
    tmpImplib += L".tmp.lib";
    fs::path tmpExp = yknFile;
    tmpExp += L".tmp.exp";

    std::wstring optFlag = debugMode ? L"-O0 -gcodeview" : L"-O2";
    std::wstring clangCmd = L"\"" + tc.clangExe.wstring() + L"\" --target=" + targetTripleForArch(tc.arch) + L" -std=c11 -ffreestanding -nostdlibinc -DYK_AOT_IMAGE -fno-stack-protector -funwind-tables -Wall -Wextra -Werror " + optFlag +
                            L" -I\"" + includeDir.wstring() + L"\" -c \"" + cFile.wstring() + L"\" -o \"" + objFile.wstring() + L"\"";
    ExecResult clangRes = spawnCaptured(clangCmd, false);
    if (!clangRes.launched || clangRes.exitCode != 0) {
        fs::remove(objFile, ec);
        outErr = "clang failed:\n" + clangRes.stdoutText + clangRes.stderrText;
        return false;
    }

    std::wstring machineFlag = (tc.arch == TargetArch::Arm64) ? L"/MACHINE:ARM64" : L"/MACHINE:X64";
    std::wstring debugFlag = debugMode ? (L"/DEBUG /PDB:\"" + pdbFile.wstring() + L"\" ") : L"";
    std::wstring linkCmd = L"\"" + tc.lldLinkExe.wstring() + L"\" /nologo /DLL /NOENTRY /NODEFAULTLIB /INCREMENTAL:NO /INCLUDE:ykc_image_meta " + machineFlag + L" " + debugFlag + L"/IMPLIB:\"" + tmpImplib.wstring() + L"\" /OUT:\"" +
                           yknFile.wstring() + L"\" \"" + objFile.wstring() + L"\" \"" + imageSupportObj.wstring() + L"\"";
    ExecResult linkRes = spawnCaptured(linkCmd, false);

    fs::remove(objFile, ec);
    fs::remove(tmpImplib, ec);
    fs::remove(tmpExp, ec);

    if (!linkRes.launched || linkRes.exitCode != 0) {
        outErr = "lld-link failed:\n" + linkRes.stdoutText + linkRes.stderrText;
        if (outErr.find("ykc_image_module_desc") != std::string::npos)
            outErr += "\nRebuild the image support object and regenerate C with a matching toolchain.";
        return false;
    }
    return true;
}

ExecResult runExecutable(const fs::path& exePath, bool inheritStd) {
    std::wstring cmd = L"\"" + exePath.wstring() + L"\"";
    return spawnCaptured(cmd, inheritStd);
}

} // namespace yk::cli
