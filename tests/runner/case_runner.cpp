#include "runner/case_runner.hpp"

#include <windows.h>

#include <algorithm>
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

} // namespace

CaseRunnerStats runDualModeCases(const std::filesystem::path& yaniExe, const std::filesystem::path& casesDir, bool runAot) {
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

        std::wstring vmCmd = L"\"" + yaniExe.wstring() + L"\" run \"" + ykPath.wstring() + L"\"";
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
            std::wstring aotCmd = L"\"" + yaniExe.wstring() + L"\" run --aot \"" + ykPath.wstring() + L"\"";
            ProcessResult aotRes = runProcess(aotCmd);
            if (!aotRes.launched) {
                ok = false;
                failMsg << "failed to launch AOT process";
            } else {
                if (aotRes.exitCode != expectedCode) {
                    ok = false;
                    failMsg << "AOT exit code " << aotRes.exitCode << " != expected " << expectedCode << "\nstderr: " << aotRes.stderrText;
                }
                if ((!expectErr || hasExpectedOut) && aotRes.stdoutText != expectedOut) {
                    ok = false;
                    failMsg << "AOT stdout mismatch:\n--- actual ---\n" << aotRes.stdoutText << "--- expected ---\n" << expectedOut;
                }
                if ((!expectErr || hasExpectedOut) && aotRes.stdoutText != vmRes.stdoutText) {
                    ok = false;
                    failMsg << "VM vs AOT stdout diverged";
                }
                if (expectErr && aotRes.stderrText.find(expectedErrSub) == std::string::npos) {
                    ok = false;
                    failMsg << "AOT stderr missing '" << expectedErrSub << "', got:\n" << aotRes.stderrText;
                }
            }
        }

        std::string rel = std::filesystem::relative(ykPath, casesDir).generic_string();
        if (ok) {
            ++stats.passed;
            std::cout << "[PASS] case: " << rel << "\n";
        } else {
            ++stats.failed;
            std::cout << "[FAIL] case: " << rel << "\n  " << failMsg.str() << "\n";
        }
    }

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

    // 2. yani build --aot --target x64
    std::filesystem::path x64Out = tmpDir / "x64";
    std::wstring buildX64 = L"\"" + yaniExe.wstring() + L"\" build \"" + sampleYk.wstring() + L"\" --aot --target x64 --crt md --out \"" + x64Out.wstring() + L"\"";
    checkCmd(buildX64, 0, "", "yani build --aot x64");
    if (!std::filesystem::exists(x64Out / "recursion.c") || !std::filesystem::exists(x64Out / "recursion.lib")) {
        std::cout << "[FAIL] smoke: missing x64 .c or .lib\n";
        ok = false;
    }

    // 3. yani build --aot --target arm64（交叉编译产出 ARM64 COFF .lib）
    std::filesystem::path armOut = tmpDir / "arm64";
    std::wstring buildArm64 = L"\"" + yaniExe.wstring() + L"\" build \"" + sampleYk.wstring() + L"\" --aot --target arm64 --crt md --out \"" + armOut.wstring() + L"\"";
    checkCmd(buildArm64, 0, "", "yani build --aot arm64");
    if (!std::filesystem::exists(armOut / "recursion.c") || !std::filesystem::exists(armOut / "recursion.lib")) {
        std::cout << "[FAIL] smoke: missing arm64 .c or .lib\n";
        ok = false;
    }

    // 4. Windows Unicode 中文路径（yani build / run / run --aot / yani-host，且不污染工作目录 vc140.pdb）
    {
        std::filesystem::path uniDir = tmpDir / L"\u4e2d\u6587\u76ee\u5f55";
        std::filesystem::create_directories(uniDir, ec);
        std::filesystem::path uniYk = uniDir / L"\u4f60\u597d.yk";
        {
            std::ofstream ofs(uniYk, std::ios::binary | std::ios::trunc);
            ofs << "fun main(): Int {\n    println(\"unicode-ok\")\n    return 23\n}\n";
        }
        std::wstring runVmUni = L"\"" + yaniExe.wstring() + L"\" run \"" + uniYk.wstring() + L"\"";
        checkCmd(runVmUni, 23, "unicode-ok\n", "yani run unicode path");
        std::wstring runAotUni = L"\"" + yaniExe.wstring() + L"\" run --aot \"" + uniYk.wstring() + L"\"";
        checkCmd(runAotUni, 23, "unicode-ok\n", "yani run --aot unicode path");
        std::wstring buildUniYkb = L"\"" + yaniExe.wstring() + L"\" build \"" + uniYk.wstring() + L"\" --out \"" + uniDir.wstring() + L"\"";
        checkCmd(buildUniYkb, 0, "", "yani build unicode path");
        std::filesystem::path uniYkb = uniDir / L"\u4f60\u597d.ykb";
        if (!std::filesystem::exists(uniYkb)) {
            std::cout << "[FAIL] smoke: missing unicode .ykb\n";
            ok = false;
        } else if (!yaniHostExe.empty()) {
            std::wstring runHostUni = L"\"" + yaniHostExe.wstring() + L"\" \"" + uniYkb.wstring() + L"\"";
            checkCmd(runHostUni, 23, "unicode-ok\n", "yani-host unicode path");
        }
    }

    std::filesystem::remove_all(tmpDir, ec);
    return ok;
}

} // namespace yk::test
