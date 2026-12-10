#include "msvc_toolchain.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>
#include <vector>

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

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) {
        return "";
    }
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) {
        return "";
    }
    std::string s(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), len, nullptr, nullptr);
    return s;
}

std::string trimCrLf(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    return s;
}

struct CaseInsensitiveLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    }
};

std::vector<wchar_t> buildEnvBlock(const MsvcEnv* overrideEnv) {
    std::map<std::wstring, std::wstring, CaseInsensitiveLess> envMap;
    LPWCH raw = GetEnvironmentStringsW();
    if (raw != nullptr) {
        const wchar_t* cur = raw;
        while (*cur != L'\0') {
            std::wstring entry(cur);
            cur += entry.size() + 1;
            size_t eq = entry.find(L'=');
            if (eq != std::wstring::npos && eq > 0) {
                envMap[entry.substr(0, eq)] = entry.substr(eq + 1);
            }
        }
        FreeEnvironmentStringsW(raw);
    }

    envMap[L"VSLANG"] = L"1033";
    if (overrideEnv != nullptr) {
        if (!overrideEnv->path.empty()) {
            envMap[L"PATH"] = utf8ToWide(overrideEnv->path);
        }
        if (!overrideEnv->include.empty()) {
            envMap[L"INCLUDE"] = utf8ToWide(overrideEnv->include);
        }
        if (!overrideEnv->lib.empty()) {
            envMap[L"LIB"] = utf8ToWide(overrideEnv->lib);
        }
        if (!overrideEnv->libPath.empty()) {
            envMap[L"LIBPATH"] = utf8ToWide(overrideEnv->libPath);
        }
    }

    std::vector<wchar_t> block;
    for (const auto& [k, v] : envMap) {
        block.insert(block.end(), k.begin(), k.end());
        block.push_back(L'=');
        block.insert(block.end(), v.begin(), v.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

void readPipe(HANDLE h, std::string& out) {
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n > 0) {
        out.append(buf, n);
    }
}

ExecResult spawnCaptured(const std::wstring& cmdLine, const MsvcEnv* overrideEnv, bool inheritStd) {
    ExecResult res;
    if (inheritStd) {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::wstring mutableCmd = cmdLine;
        std::vector<wchar_t> envBlock = buildEnvBlock(overrideEnv);
        BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE, CREATE_UNICODE_ENVIRONMENT, envBlock.data(), nullptr, &si, &pi);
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
    std::vector<wchar_t> envBlock = buildEnvBlock(overrideEnv);
    BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE, CREATE_UNICODE_ENVIRONMENT, envBlock.data(), nullptr, &si, &pi);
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

std::filesystem::path findVsWhere() {
    wchar_t buf[MAX_PATH * 4];
    if (GetEnvironmentVariableW(L"ProgramFiles(x86)", buf, static_cast<DWORD>(std::size(buf))) > 0) {
        std::filesystem::path p = std::filesystem::path(buf) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe";
        if (std::filesystem::exists(p)) {
            return p;
        }
    }
    if (GetEnvironmentVariableW(L"ProgramFiles", buf, static_cast<DWORD>(std::size(buf))) > 0) {
        std::filesystem::path p = std::filesystem::path(buf) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe";
        if (std::filesystem::exists(p)) {
            return p;
        }
    }
    std::filesystem::path fallback("C:\\Program Files (x86)\\Microsoft Visual Studio\\Installer\\vswhere.exe");
    if (std::filesystem::exists(fallback)) {
        return fallback;
    }
    return {};
}

std::filesystem::path findToolInPath(const std::string& pathEnv, const wchar_t* exeName) {
    std::stringstream ss(pathEnv);
    std::string dir;
    while (std::getline(ss, dir, ';')) {
        if (dir.empty()) {
            continue;
        }
        std::filesystem::path candidate = std::filesystem::path(utf8ToWide(dir)) / exeName;
        std::error_code ec;
        if (std::filesystem::exists(candidate, ec)) {
            return candidate;
        }
    }
    return {};
}

bool existsClInPath(const std::string& pathEnv) {
    return !findToolInPath(pathEnv, L"cl.exe").empty();
}

bool checkTargetToolsetInstalled(const std::filesystem::path& vsPath, TargetArch arch) {
    std::filesystem::path msvcRoot = vsPath / "VC" / "Tools" / "MSVC";
    std::error_code ec;
    if (!std::filesystem::exists(msvcRoot, ec)) {
        return false;
    }
    std::string targetDir = (arch == TargetArch::Arm64) ? "arm64" : "x64";
    for (const auto& entry : std::filesystem::directory_iterator(msvcRoot, ec)) {
        if (!entry.is_directory(ec)) {
            continue;
        }
        std::filesystem::path cl = entry.path() / "bin" / "Hostx64" / targetDir / "cl.exe";
        if (std::filesystem::exists(cl, ec)) {
            return true;
        }
        std::filesystem::path clArmHost = entry.path() / "bin" / "Hostarm64" / targetDir / "cl.exe";
        if (std::filesystem::exists(clArmHost, ec)) {
            return true;
        }
    }
    return false;
}

bool loadCachedEnv(const std::filesystem::path& cacheFile, const std::string& expectedPath, const std::string& expectedVer, TargetArch arch, MsvcEnv& outEnv) {
    std::ifstream ifs(cacheFile, std::ios::binary);
    if (!ifs) {
        return false;
    }
    MsvcEnv env;
    env.arch = arch;
    std::string line;
    while (std::getline(ifs, line)) {
        line = trimCrLf(line);
        size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        if (key == "VS_PATH") {
            env.vsPath = val;
        } else if (key == "VS_VERSION") {
            env.vsVersion = val;
        } else if (key == "PATH") {
            env.path = val;
        } else if (key == "INCLUDE") {
            env.include = val;
        } else if (key == "LIB") {
            env.lib = val;
        } else if (key == "LIBPATH") {
            env.libPath = val;
        }
    }
    if (env.vsPath != expectedPath || env.vsVersion != expectedVer || env.path.empty() || env.include.empty() || env.lib.empty()) {
        return false;
    }
    if (!existsClInPath(env.path)) {
        return false;
    }
    outEnv = std::move(env);
    return true;
}

void saveCachedEnv(const std::filesystem::path& cacheFile, const MsvcEnv& env) {
    std::error_code ec;
    std::filesystem::create_directories(cacheFile.parent_path(), ec);
    std::filesystem::path tmpFile = cacheFile;
    tmpFile += L".tmp." + std::to_wstring(GetCurrentProcessId());
    {
        std::ofstream ofs(tmpFile, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            return;
        }
        ofs << "VS_PATH=" << env.vsPath << "\n";
        ofs << "VS_VERSION=" << env.vsVersion << "\n";
        ofs << "PATH=" << env.path << "\n";
        ofs << "INCLUDE=" << env.include << "\n";
        ofs << "LIB=" << env.lib << "\n";
        ofs << "LIBPATH=" << env.libPath << "\n";
    }
    if (!MoveFileExW(tmpFile.c_str(), cacheFile.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::filesystem::remove(tmpFile, ec);
    }
}

bool iequals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

} // namespace

bool discoverMsvcEnv(TargetArch arch, const std::filesystem::path& cacheDir, MsvcEnv& outEnv, std::string& outErr) {
    std::filesystem::path vswhere = findVsWhere();
    if (vswhere.empty()) {
        outErr = "MSVC toolchain discovery failed: vswhere.exe not found";
        return false;
    }

    std::wstring pathQuery = L"\"" + vswhere.wstring() + L"\" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath";
    ExecResult pathRes = spawnCaptured(pathQuery, nullptr, false);
    std::string vsPathStr = pathRes.launched ? trimCrLf(pathRes.stdoutText) : "";
    if (vsPathStr.empty()) {
        std::wstring fallbackQuery = L"\"" + vswhere.wstring() + L"\" -all -products * -property installationPath";
        ExecResult fbRes = spawnCaptured(fallbackQuery, nullptr, false);
        std::istringstream iss(fbRes.stdoutText);
        std::string line;
        while (std::getline(iss, line)) {
            line = trimCrLf(line);
            if (!line.empty() && std::filesystem::exists(std::filesystem::path(utf8ToWide(line)) / "VC" / "Auxiliary" / "Build" / "vcvarsall.bat")) {
                vsPathStr = line;
                break;
            }
        }
    }

    if (vsPathStr.empty()) {
        outErr = "MSVC installation not found via vswhere.exe";
        return false;
    }

    std::filesystem::path vsPath(utf8ToWide(vsPathStr));
    std::filesystem::path vcvarsall = vsPath / "VC" / "Auxiliary" / "Build" / "vcvarsall.bat";
    if (!std::filesystem::exists(vcvarsall)) {
        outErr = "vcvarsall.bat not found in MSVC installation: " + vsPathStr;
        return false;
    }

    if (!checkTargetToolsetInstalled(vsPath, arch)) {
        outErr = std::string("MSVC target toolset for '") + (arch == TargetArch::Arm64 ? "arm64" : "x64") + "' is not installed";
        return false;
    }

    std::wstring verQuery = L"\"" + vswhere.wstring() + L"\" -latest -products * -property installationVersion";
    ExecResult verRes = spawnCaptured(verQuery, nullptr, false);
    std::string vsVerStr = verRes.launched ? trimCrLf(verRes.stdoutText) : "unknown";

    std::string archTag = (arch == TargetArch::Arm64) ? "arm64" : "x64";
    std::filesystem::path cacheFile = cacheDir / ("vcvars_" + archTag + ".cache");
    if (loadCachedEnv(cacheFile, vsPathStr, vsVerStr, arch, outEnv)) {
        return true;
    }

    std::wstring vcvarsArg = (arch == TargetArch::Arm64) ? L"amd64_arm64" : L"x64";
    wchar_t hostArch[64] = {0};
    if (GetEnvironmentVariableW(L"PROCESSOR_ARCHITECTURE", hostArch, 64) > 0 && _wcsicmp(hostArch, L"ARM64") == 0) {
        vcvarsArg = (arch == TargetArch::Arm64) ? L"arm64" : L"arm64_amd64";
    }

    std::wstring cmd = L"cmd.exe /d /s /c \"call \"" + vcvarsall.wstring() + L"\" " + vcvarsArg + L" >nul && echo __YK_ENV_START__ && set\"";
    ExecResult envRes = spawnCaptured(cmd, nullptr, false);
    if (!envRes.launched || envRes.exitCode != 0) {
        outErr = "failed to execute vcvarsall.bat for " + archTag + ": " + envRes.stderrText;
        return false;
    }

    MsvcEnv parsed;
    parsed.arch = arch;
    parsed.vsPath = vsPathStr;
    parsed.vsVersion = vsVerStr;

    std::istringstream iss(envRes.stdoutText);
    std::string line;
    bool inEnv = false;
    while (std::getline(iss, line)) {
        line = trimCrLf(line);
        if (!inEnv) {
            if (line == "__YK_ENV_START__") {
                inEnv = true;
            }
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        if (iequals(key, "PATH")) {
            parsed.path = val;
        } else if (iequals(key, "INCLUDE")) {
            parsed.include = val;
        } else if (iequals(key, "LIB")) {
            parsed.lib = val;
        } else if (iequals(key, "LIBPATH")) {
            parsed.libPath = val;
        }
    }

    if (parsed.path.empty() || parsed.include.empty() || parsed.lib.empty() || !existsClInPath(parsed.path)) {
        outErr = "vcvarsall.bat did not yield a valid MSVC environment for " + archTag;
        return false;
    }

    saveCachedEnv(cacheFile, parsed);
    outEnv = std::move(parsed);
    return true;
}

bool compileImageSupportObj(const MsvcEnv& env, const std::filesystem::path& supportCFile, const std::filesystem::path& outObjFile, const std::filesystem::path& includeDir, std::string& outErr) {
    std::filesystem::path clExe = findToolInPath(env.path, L"cl.exe");
    if (clExe.empty()) {
        outErr = "cannot find cl.exe in MSVC PATH";
        return false;
    }

    std::error_code ec;
    if (outObjFile.has_parent_path()) {
        std::filesystem::create_directories(outObjFile.parent_path(), ec);
    }

    std::filesystem::path tmpObj = outObjFile;
    tmpObj += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L".obj";

    std::wstring clCmd = L"\"" + clExe.wstring() + L"\" /nologo /std:c11 /utf-8 /W4 /WX /permissive- /O2 /GS- /guard:cf- /Zl /DWIN32_LEAN_AND_MEAN /DNOMINMAX /I\"" + includeDir.wstring() + L"\" /c \"" + supportCFile.wstring() +
                         L"\" /Fo\"" + tmpObj.wstring() + L"\"";
    ExecResult clRes = spawnCaptured(clCmd, &env, false);
    if (!clRes.launched || clRes.exitCode != 0) {
        std::filesystem::remove(tmpObj, ec);
        outErr = "cl.exe failed compiling image_support.c:\n" + clRes.stdoutText + clRes.stderrText;
        return false;
    }
    if (!MoveFileExW(tmpObj.c_str(), outObjFile.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::filesystem::remove(tmpObj, ec);
        if (!std::filesystem::exists(outObjFile, ec)) {
            outErr = "failed moving compiled image_support.obj into cache";
            return false;
        }
    }
    return true;
}

bool compileC11ToYkn(const MsvcEnv& env, const std::filesystem::path& cFile, const std::filesystem::path& yknFile, const std::filesystem::path& includeDir, const std::filesystem::path& imageSupportObj, bool debugMode, std::string& outErr) {
    std::filesystem::path clExe = findToolInPath(env.path, L"cl.exe");
    std::filesystem::path linkExe = findToolInPath(env.path, L"link.exe");
    if (clExe.empty() || linkExe.empty()) {
        outErr = "cannot find cl.exe or link.exe in MSVC PATH";
        return false;
    }

    std::error_code ec;
    if (yknFile.has_parent_path()) {
        std::filesystem::create_directories(yknFile.parent_path(), ec);
    }

    std::filesystem::path objFile = yknFile;
    objFile.replace_extension(".ykn.obj");
    std::filesystem::path vcPdbFile = yknFile;
    vcPdbFile.replace_extension(".vc.pdb");
    std::filesystem::path pdbFile = yknFile;
    pdbFile.replace_extension(".pdb");
    std::filesystem::path tmpImplib = yknFile;
    tmpImplib += L".tmp.lib";
    std::filesystem::path tmpExp = yknFile;
    tmpExp += L".tmp.exp";

    std::wstring optFlag = debugMode ? (L"/Od /Zi /Fd\"" + vcPdbFile.wstring() + L"\"") : L"/O2";
    std::wstring clCmd = L"\"" + clExe.wstring() + L"\" /nologo /std:c11 /utf-8 /W4 /WX /permissive- /GS- /guard:cf- /Zl /DYK_AOT_IMAGE /DWIN32_LEAN_AND_MEAN /DNOMINMAX " + optFlag + L" /I\"" + includeDir.wstring() + L"\" /c \"" +
                         cFile.wstring() + L"\" /Fo\"" + objFile.wstring() + L"\"";
    ExecResult clRes = spawnCaptured(clCmd, &env, false);
    if (!clRes.launched || clRes.exitCode != 0) {
        std::filesystem::remove(objFile, ec);
        std::filesystem::remove(vcPdbFile, ec);
        outErr = "cl.exe failed:\n" + clRes.stdoutText + clRes.stderrText;
        return false;
    }

    std::wstring machineFlag = (env.arch == TargetArch::Arm64) ? L"/MACHINE:ARM64" : L"/MACHINE:X64";
    std::wstring debugFlag = debugMode ? (L"/DEBUG /PDB:\"" + pdbFile.wstring() + L"\" ") : L"";
    std::wstring linkCmd = L"\"" + linkExe.wstring() + L"\" /nologo /DLL /NOENTRY /NODEFAULTLIB /INCREMENTAL:NO " + machineFlag + L" " + debugFlag + L"/IMPLIB:\"" + tmpImplib.wstring() + L"\" /OUT:\"" + yknFile.wstring() + L"\" \"" +
                           objFile.wstring() + L"\" \"" + imageSupportObj.wstring() + L"\" libcmt.lib";
    ExecResult linkRes = spawnCaptured(linkCmd, &env, false);

    std::filesystem::remove(objFile, ec);
    std::filesystem::remove(vcPdbFile, ec);
    std::filesystem::remove(tmpImplib, ec);
    std::filesystem::remove(tmpExp, ec);

    if (!linkRes.launched || linkRes.exitCode != 0) {
        outErr = "link.exe failed:\n" + linkRes.stdoutText + linkRes.stderrText;
        return false;
    }
    return true;
}

ExecResult runExecutable(const std::filesystem::path& exePath, bool inheritStd) {
    std::wstring cmd = L"\"" + exePath.wstring() + L"\"";
    return spawnCaptured(cmd, nullptr, inheritStd);
}

} // namespace yk::cli
