#include "runner/case_runner.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#include <vector>

namespace yk::test {

namespace {

struct ProcessResult {
    bool launched = false;
    int exitCode = -1;
    std::string stdoutText;
    std::string stderrText;
};

std::string normalizeLf(std::string s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') {
            continue;
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string readWholeFile(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) {
        return "";
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return normalizeLf(ss.str());
}

void readPipeToString(HANDLE hRead, std::string& out) {
    char buf[4096];
    DWORD bytesRead = 0;
    while (ReadFile(hRead, buf, sizeof(buf), &bytesRead, nullptr) && bytesRead > 0) {
        out.append(buf, bytesRead);
    }
}

ProcessResult runProcess(const std::wstring& cmdLine) {
    ProcessResult res;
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
        CloseHandle(outRead);
        CloseHandle(errRead);
        return res;
    }

    res.launched = true;
    // 并发读取标准输出与错误输出，避免任一管道写满导致父子进程互相阻塞
    std::thread errThread([&]() { readPipeToString(errRead, res.stderrText); });
    readPipeToString(outRead, res.stdoutText);
    errThread.join();
    CloseHandle(outRead);
    CloseHandle(errRead);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    res.exitCode = static_cast<int>(code);

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    res.stdoutText = normalizeLf(res.stdoutText);
    res.stderrText = normalizeLf(res.stderrText);
    return res;
}

bool verifyZeroImportYknPe(const std::filesystem::path& yknPath, uint16_t expectedMachine, std::string& outErr) {
    std::ifstream ifs(yknPath, std::ios::binary);
    if (!ifs) {
        outErr = "cannot open .ykn file";
        return false;
    }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (bytes.size() < sizeof(IMAGE_DOS_HEADER)) {
        outErr = "file too small";
        return false;
    }
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(bytes.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > bytes.size()) {
        outErr = "invalid DOS/PE header";
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(bytes.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        outErr = "invalid PE32+ signature";
        return false;
    }
    if (nt->FileHeader.Machine != expectedMachine) {
        outErr = "PE machine mismatch";
        return false;
    }
    const auto& opt = nt->OptionalHeader;
    if (opt.AddressOfEntryPoint != 0u) {
        outErr = "AddressOfEntryPoint is non-zero";
        return false;
    }
    auto hasDir = [&](uint32_t idx) { return idx < opt.NumberOfRvaAndSizes && (opt.DataDirectory[idx].VirtualAddress != 0u || opt.DataDirectory[idx].Size != 0u); };
    if (hasDir(IMAGE_DIRECTORY_ENTRY_IMPORT) || hasDir(IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT) || hasDir(IMAGE_DIRECTORY_ENTRY_BOUND_IMPORT)) {
        outErr = "unexpected PE import directory";
        return false;
    }
    if (hasDir(IMAGE_DIRECTORY_ENTRY_TLS)) {
        outErr = "unexpected PE TLS directory";
        return false;
    }
    if (hasDir(IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG)) {
        outErr = "unexpected PE LoadConfig directory";
        return false;
    }
    if (!hasDir(IMAGE_DIRECTORY_ENTRY_EXPORT)) {
        outErr = "missing PE export directory";
        return false;
    }
    return true;
}

} // namespace

CaseRunnerStats runDualModeCases(const std::filesystem::path& selfExe, const std::filesystem::path& yaniExe, const std::filesystem::path& yaniHostExe, const std::filesystem::path& casesDir, bool runAot,
                                 const std::filesystem::path& extDllPath) {
    CaseRunnerStats stats;
    if (!std::filesystem::exists(casesDir)) {
        return stats;
    }

    std::vector<std::filesystem::path> caseFiles;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(casesDir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".yk") {
            caseFiles.push_back(entry.path());
        }
    }
    std::sort(caseFiles.begin(), caseFiles.end());

    std::filesystem::path aotTmpRoot = std::filesystem::temp_directory_path() / ("yk_cases_ykn_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(aotTmpRoot, ec);
    std::filesystem::create_directories(aotTmpRoot, ec);

    for (const auto& ykPath : caseFiles) {
        ++stats.total;
        std::filesystem::path stem = ykPath;
        stem.replace_extension("");

        std::filesystem::path outPath = stem;
        outPath += ".out";
        std::filesystem::path codePath = stem;
        codePath += ".code";
        std::filesystem::path errPath = stem;
        errPath += ".err";

        int expectedCode = 0;
        if (std::filesystem::exists(codePath)) {
            expectedCode = std::stoi(readWholeFile(codePath));
        }
        bool hasExpectedOut = std::filesystem::exists(outPath);
        std::string expectedOut = hasExpectedOut ? readWholeFile(outPath) : "";
        bool expectErr = std::filesystem::exists(errPath);
        std::string expectedErrSub = expectErr ? readWholeFile(errPath) : "";
        while (!expectedErrSub.empty() && expectedErrSub.back() == '\n') {
            expectedErrSub.pop_back();
        }

        std::string rel = std::filesystem::relative(ykPath, casesDir).generic_string();
        bool needsExtDll = (!extDllPath.empty() && std::filesystem::exists(extDllPath) && rel.rfind("interop/", 0) == 0);
        std::filesystem::path caseOutDir = aotTmpRoot / ("c_" + std::to_string(stats.total));
        std::filesystem::path runYkPath = ykPath;
        if (needsExtDll) {
            std::filesystem::create_directories(caseOutDir, ec);
            runYkPath = caseOutDir / ykPath.filename();
            std::filesystem::copy_file(ykPath, runYkPath, std::filesystem::copy_options::overwrite_existing, ec);
            std::filesystem::copy_file(extDllPath, caseOutDir / extDllPath.filename(), std::filesystem::copy_options::overwrite_existing, ec);
        }

        std::wstring vmCmd = L"\"" + yaniExe.wstring() + L"\" run \"" + runYkPath.wstring() + L"\"";
        ProcessResult vmRes = runProcess(vmCmd);

        bool ok = true;
        std::ostringstream failMsg;

        if (!vmRes.launched) {
            ok = false;
            failMsg << "failed to launch VM process";
        } else {
            if (vmRes.exitCode != expectedCode) {
                ok = false;
                failMsg << "VM exit code " << vmRes.exitCode << " != expected " << expectedCode << "\nstderr: " << vmRes.stderrText;
            }
            if ((!expectErr || hasExpectedOut) && vmRes.stdoutText != expectedOut) {
                ok = false;
                failMsg << "VM stdout mismatch:\n--- actual ---\n" << vmRes.stdoutText << "--- expected ---\n" << expectedOut;
            }
            if (expectErr && vmRes.stderrText.find(expectedErrSub) == std::string::npos) {
                ok = false;
                failMsg << "VM stderr missing '" << expectedErrSub << "', got:\n" << vmRes.stderrText;
            }
        }

        if (ok && runAot) {
            std::filesystem::create_directories(caseOutDir, ec);
            std::wstring buildCmd = L"\"" + yaniExe.wstring() + L"\" build \"" + runYkPath.wstring() + L"\" --aot --out \"" + caseOutDir.wstring() + L"\"";
            ProcessResult buildRes = runProcess(buildCmd);

            if (!buildRes.launched) {
                ok = false;
                failMsg << "failed to launch AOT build process";
            } else if (buildRes.exitCode != 0) {
                // 编译失败类用例：直接比对退出码与诊断文本
                if (buildRes.exitCode != expectedCode) {
                    ok = false;
                    failMsg << "AOT build exit code " << buildRes.exitCode << " != expected " << expectedCode << "\nstderr: " << buildRes.stderrText;
                }
                if (expectErr && buildRes.stderrText.find(expectedErrSub) == std::string::npos) {
                    ok = false;
                    failMsg << "AOT build stderr missing '" << expectedErrSub << "', got:\n" << buildRes.stderrText;
                }
            } else {
                std::filesystem::path yknPath = caseOutDir / (runYkPath.stem().wstring() + L".ykn");
                auto checkRunRes = [&](const ProcessResult& r, const char* modeLabel) {
                    if (!r.launched) {
                        ok = false;
                        failMsg << "failed to launch " << modeLabel;
                        return;
                    }
                    if (r.exitCode != expectedCode) {
                        ok = false;
                        failMsg << modeLabel << " exit code " << r.exitCode << " != expected " << expectedCode << "\nstderr: " << r.stderrText;
                    }
                    if ((!expectErr || hasExpectedOut) && r.stdoutText != expectedOut) {
                        ok = false;
                        failMsg << modeLabel << " stdout mismatch:\n--- actual ---\n" << r.stdoutText << "--- expected ---\n" << expectedOut;
                    }
                    if ((!expectErr || hasExpectedOut) && r.stdoutText != vmRes.stdoutText) {
                        ok = false;
                        failMsg << "VM vs " << modeLabel << " stdout diverged";
                    }
                    if (expectErr && r.stderrText.find(expectedErrSub) == std::string::npos) {
                        ok = false;
                        failMsg << modeLabel << " stderr missing '" << expectedErrSub << "', got:\n" << r.stderrText;
                    }
                };

                // 同一 .ykn 分别走文件装载（LoadLibraryW）与内存字节自装载两条路径
                if (!yaniHostExe.empty()) {
                    std::wstring fileCmd = L"\"" + yaniHostExe.wstring() + L"\" \"" + yknPath.wstring() + L"\"";
                    ProcessResult fileRes = runProcess(fileCmd);
                    checkRunRes(fileRes, "AOT(file)");
                }
                if (ok && !selfExe.empty()) {
                    std::wstring memCmd = L"\"" + selfExe.wstring() + L"\" --run-ykn-bytes \"" + yknPath.wstring() + L"\"";
                    ProcessResult memRes = runProcess(memCmd);
                    checkRunRes(memRes, "AOT(bytes)");
                }
            }
        }
        std::filesystem::remove_all(caseOutDir, ec);

        if (ok) {
            ++stats.passed;
            std::cout << "[PASS] case: " << rel << "\n";
        } else {
            ++stats.failed;
            std::cout << "[FAIL] case: " << rel << "\n  " << failMsg.str() << "\n";
        }
    }

    std::filesystem::remove_all(aotTmpRoot, ec);
    return stats;
}

bool runBuildAndHostSmoke(const std::filesystem::path& yaniExe, const std::filesystem::path& yaniHostExe, const std::filesystem::path& casesDir) {
    std::filesystem::path sampleYk = casesDir / "basic" / "recursion.yk";
    if (!std::filesystem::exists(sampleYk)) {
        return true;
    }

    std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / ("yk_smoke_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    bool ok = true;
    auto checkCmd = [&](const std::wstring& cmd, int expectCode, const std::string& expectOut, const char* label) {
        ProcessResult r = runProcess(cmd);
        if (!r.launched || r.exitCode != expectCode || (!expectOut.empty() && r.stdoutText != expectOut)) {
            std::cout << "[FAIL] smoke: " << label << " (rc=" << r.exitCode << ")\n" << r.stderrText << "\n";
            ok = false;
        } else {
            std::cout << "[PASS] smoke: " << label << "\n";
        }
    };

    // 1. yani build -> .ykb + yani-host 运行
    std::wstring buildYkb = L"\"" + yaniExe.wstring() + L"\" build \"" + sampleYk.wstring() + L"\" --out \"" + tmpDir.wstring() + L"\"";
    checkCmd(buildYkb, 0, "", "yani build .ykb");
    std::filesystem::path ykbFile = tmpDir / "recursion.ykb";
    if (!std::filesystem::exists(ykbFile)) {
        std::cout << "[FAIL] smoke: missing built .ykb\n";
        ok = false;
    } else if (!yaniHostExe.empty()) {
        std::wstring runHost = L"\"" + yaniHostExe.wstring() + L"\" \"" + ykbFile.wstring() + L"\"";
        checkCmd(runHost, 14, "55\n720\n", "yani-host recursion.ykb");
    }

    // 2. yani build --aot --target x64 -> 零导入 x64 .ykn + yani-host 运行 + yani run --aot
    std::filesystem::path x64Out = tmpDir / "x64";
    std::wstring buildX64 = L"\"" + yaniExe.wstring() + L"\" build \"" + sampleYk.wstring() + L"\" --aot --target x64 --out \"" + x64Out.wstring() + L"\"";
    checkCmd(buildX64, 0, "", "yani build --aot x64 (.ykn)");
    std::filesystem::path x64Ykn = x64Out / "recursion.ykn";
    if (!std::filesystem::exists(x64Out / "recursion.c") || !std::filesystem::exists(x64Ykn)) {
        std::cout << "[FAIL] smoke: missing x64 .c or .ykn\n";
        ok = false;
    } else {
        std::string peErr;
        if (!verifyZeroImportYknPe(x64Ykn, IMAGE_FILE_MACHINE_AMD64, peErr)) {
            std::cout << "[FAIL] smoke: x64 .ykn PE check failed: " << peErr << "\n";
            ok = false;
        } else {
            std::cout << "[PASS] smoke: x64 .ykn zero-import PE verified\n";
        }
        if (!yaniHostExe.empty()) {
            std::wstring runHostYkn = L"\"" + yaniHostExe.wstring() + L"\" \"" + x64Ykn.wstring() + L"\"";
            checkCmd(runHostYkn, 14, "55\n720\n", "yani-host recursion.ykn");
        }
    }

    std::wstring runAotSample = L"\"" + yaniExe.wstring() + L"\" run --aot \"" + sampleYk.wstring() + L"\"";
    checkCmd(runAotSample, 14, "55\n720\n", "yani run --aot recursion.yk");

    // 3. yani build --aot --target arm64 -> 交叉编译链接零导入 ARM64 .ykn
    std::filesystem::path armOut = tmpDir / "arm64";
    std::wstring buildArm64 = L"\"" + yaniExe.wstring() + L"\" build \"" + sampleYk.wstring() + L"\" --aot --target arm64 --out \"" + armOut.wstring() + L"\"";
    checkCmd(buildArm64, 0, "", "yani build --aot arm64 (.ykn)");
    std::filesystem::path armYkn = armOut / "recursion.ykn";
    if (!std::filesystem::exists(armOut / "recursion.c") || !std::filesystem::exists(armYkn)) {
        std::cout << "[FAIL] smoke: missing arm64 .c or .ykn\n";
        ok = false;
    } else {
        std::string peErr;
        if (!verifyZeroImportYknPe(armYkn, IMAGE_FILE_MACHINE_ARM64, peErr)) {
            std::cout << "[FAIL] smoke: arm64 .ykn PE check failed: " << peErr << "\n";
            ok = false;
        } else {
            std::cout << "[PASS] smoke: arm64 .ykn zero-import PE verified\n";
        }
    }

    // 4. Windows Unicode 中文路径（yani build / run / run --aot / yani-host .ykb & .ykn）
    {
        std::filesystem::path uniDir = tmpDir / L"\u4e2d\u6587\u76ee\u5f55";
        std::filesystem::create_directories(uniDir, ec);
        std::filesystem::path uniYk = uniDir / L"\u4f60\u597d.yk";
        {
            std::ofstream ofs(uniYk, std::ios::binary | std::ios::trunc);
            ofs << "internal fun main(): Int {\n    println(\"unicode-ok\")\n    return 23\n}\n";
        }
        std::wstring runVmUni = L"\"" + yaniExe.wstring() + L"\" run \"" + uniYk.wstring() + L"\"";
        checkCmd(runVmUni, 23, "unicode-ok\n", "yani run unicode path");
        std::wstring runAotUni = L"\"" + yaniExe.wstring() + L"\" run --aot \"" + uniYk.wstring() + L"\"";
        checkCmd(runAotUni, 23, "unicode-ok\n", "yani run --aot unicode path");
        std::wstring buildUniYkb = L"\"" + yaniExe.wstring() + L"\" build \"" + uniYk.wstring() + L"\" --out \"" + uniDir.wstring() + L"\"";
        checkCmd(buildUniYkb, 0, "", "yani build unicode .ykb");
        std::wstring buildUniYkn = L"\"" + yaniExe.wstring() + L"\" build \"" + uniYk.wstring() + L"\" --aot --out \"" + uniDir.wstring() + L"\"";
        checkCmd(buildUniYkn, 0, "", "yani build unicode .ykn");
        std::filesystem::path uniYkb = uniDir / L"\u4f60\u597d.ykb";
        std::filesystem::path uniYkn = uniDir / L"\u4f60\u597d.ykn";
        if (!std::filesystem::exists(uniYkb) || !std::filesystem::exists(uniYkn)) {
            std::cout << "[FAIL] smoke: missing unicode .ykb or .ykn\n";
            ok = false;
        } else if (!yaniHostExe.empty()) {
            std::wstring runHostUniYkb = L"\"" + yaniHostExe.wstring() + L"\" \"" + uniYkb.wstring() + L"\"";
            checkCmd(runHostUniYkb, 23, "unicode-ok\n", "yani-host unicode .ykb");
            std::wstring runHostUniYkn = L"\"" + yaniHostExe.wstring() + L"\" \"" + uniYkn.wstring() + L"\"";
            checkCmd(runHostUniYkn, 23, "unicode-ok\n", "yani-host unicode .ykn");
        }
    }

    std::filesystem::remove_all(tmpDir, ec);
    return ok;
}

} // namespace yk::test
