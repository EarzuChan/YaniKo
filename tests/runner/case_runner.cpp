#include "runner/case_runner.hpp"

#include <windows.h>

#include <algorithm>
#include <fstream>
#include <iostream>
#include <sstream>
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
    // 分别读取标准输出与错误输出后再等待退出，避免管线阻塞
    readPipeToString(outRead, res.stdoutText);
    readPipeToString(errRead, res.stderrText);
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

} // namespace yk::test
