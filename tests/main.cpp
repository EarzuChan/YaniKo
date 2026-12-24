#include "runner/case_runner.hpp"
#include "test_framework.hpp"
#include "yaniko/runtime.h"

#include <windows.h>
#include <shellapi.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

constexpr int EXIT_HOST_USAGE = 100;
constexpr int EXIT_HOST_PANIC = 102;
constexpr SIZE_T WORKER_STACK_BYTES = 16u * 1024u * 1024u;

struct YknBytesWorkerArgs {
    std::vector<uint8_t> bytes;
    std::string searchDirUtf8;
    int exitCode = EXIT_HOST_USAGE;
};

int runYknBytesInSpace(std::vector<uint8_t> bytes, const std::string& searchDirUtf8) {
    YkSpace* space = yk_space_create();
    if (space == nullptr) {
        std::cerr << "error: failed to create runtime space\n";
        return EXIT_HOST_USAGE;
    }
    yk_space_register_std_natives(space);
    yk_space_set_external_enabled(space, 1);
    if (!searchDirUtf8.empty()) {
        yk_space_add_external_search_dir(space, searchDirUtf8.c_str());
    }

#ifdef YK_STD_YKN_PATH
    if (yk_space_load_module_file(space, YK_STD_YKN_PATH, nullptr, 0u) != YK_OK) {
        std::cerr << "error: failed to preload std native module: " << yk_space_last_error(space) << "\n";
        yk_space_destroy(space);
        return EXIT_HOST_USAGE;
    }
#endif

    char modName[256] = {0};
    YkStatus st = yk_space_load_module(space, bytes.data(), bytes.size(), modName, sizeof(modName));
    // 装载返回后立即清空源缓冲区，确保自装载映像不依赖调用方缓冲区生命周期
    bytes.clear();
    bytes.shrink_to_fit();
    if (st != YK_OK) {
        int code = (st == YK_ERR_PANIC) ? EXIT_HOST_PANIC : EXIT_HOST_USAGE;
        if (st != YK_ERR_PANIC) {
            std::cerr << "error: " << yk_space_last_error(space) << "\n";
        }
        yk_space_destroy(space);
        return code;
    }

    int32_t exitCode = 0;
    st = yk_space_call_main(space, modName, &exitCode);
    if (st != YK_OK) {
        int code = (st == YK_ERR_PANIC) ? EXIT_HOST_PANIC : EXIT_HOST_USAGE;
        if (st != YK_ERR_PANIC) {
            std::cerr << "error: " << yk_space_last_error(space) << "\n";
        }
        yk_space_destroy(space);
        return code;
    }

    yk_space_destroy(space);
    return static_cast<int>(exitCode);
}

DWORD WINAPI yknBytesWorkerProc(LPVOID param) {
    auto* args = static_cast<YknBytesWorkerArgs*>(param);
    args->exitCode = runYknBytesInSpace(std::move(args->bytes), args->searchDirUtf8);
    return 0;
}

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) {
        return {};
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

int runYknBytesChild(const std::filesystem::path& yknPath) {
    std::ifstream ifs(yknPath, std::ios::binary);
    if (!ifs) {
        std::cerr << "error: cannot read .ykn file\n";
        return EXIT_HOST_USAGE;
    }
    YknBytesWorkerArgs args;
    args.bytes.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (yknPath.has_parent_path()) {
        args.searchDirUtf8 = wideToUtf8(yknPath.parent_path().wstring());
    }
    HANDLE thread = CreateThread(nullptr, WORKER_STACK_BYTES, yknBytesWorkerProc, &args, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (thread == nullptr) {
        return runYknBytesInSpace(std::move(args.bytes), args.searchDirUtf8);
    }
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    return args.exitCode;
}

std::filesystem::path getSelfExePath() {
    wchar_t buf[MAX_PATH * 4];
    DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0u) {
        return {};
    }
    return std::filesystem::path(std::wstring(buf, len));
}

} // namespace

int main(int argc, char** argv) {
    std::cout << std::unitbuf;
    if (argc == 3 && std::string(argv[1]) == "--run-ykn-bytes") {
        int wargc = 0;
        LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
        if (wargv != nullptr && wargc >= 3) {
            std::filesystem::path p(wargv[2]);
            LocalFree(wargv);
            return runYknBytesChild(p);
        }
        if (wargv != nullptr) {
            LocalFree(wargv);
        }
        return runYknBytesChild(std::filesystem::path(argv[2]));
    }

    std::filesystem::path yaniExe;
    std::filesystem::path yaniHostExe;
    std::filesystem::path casesDir;
    std::filesystem::path extDllPath;
    bool runAot = false;
    std::string onlyFilter;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--only" && i + 1 < argc) {
            onlyFilter = argv[++i];
        } else if (arg == "--yani" && i + 1 < argc) {
            yaniExe = argv[++i];
        } else if (arg == "--yani-host" && i + 1 < argc) {
            yaniHostExe = argv[++i];
        } else if (arg == "--cases" && i + 1 < argc) {
            casesDir = argv[++i];
        } else if (arg == "--ext-dll" && i + 1 < argc) {
            extDllPath = argv[++i];
        } else if (arg == "--aot") {
            runAot = true;
        } else {
            std::cerr << "Invalid test argument: " << arg << "\n";
            return 2;
        }
    }

    if (yaniExe.empty() != casesDir.empty() || (runAot && (casesDir.empty() || yaniHostExe.empty()))) {
        std::cerr << "Incomplete case runner arguments\n";
        return 2;
    }

    int unitPassed = 0;
    int unitFailed = 0;
    for (const auto& tc : yk::test::registry()) {
        // 针对性回归：只运行名称包含过滤串的单元测试
        if (!onlyFilter.empty() && std::string(tc.name).find(onlyFilter) == std::string::npos) {
            continue;
        }
        try {
            tc.fn();
            ++unitPassed;
            std::cout << "[PASS] unit: " << tc.name << "\n";
        } catch (const std::exception& ex) {
            ++unitFailed;
            std::cout << "[FAIL] unit: " << tc.name << "\n  " << ex.what() << "\n";
        }
    }

    yk::test::CaseRunnerStats caseStats;
    bool smokeOk = true;
    if (!yaniExe.empty() && !casesDir.empty()) {
        std::filesystem::path selfExe = getSelfExePath();
        caseStats = yk::test::runDualModeCases(selfExe, yaniExe, yaniHostExe, casesDir, runAot, extDllPath);
        if (runAot) {
            smokeOk = yk::test::runBuildAndHostSmoke(yaniExe, yaniHostExe, casesDir);
        }
    }

    std::cout << "\nSummary: unit " << unitPassed << "/" << (unitPassed + unitFailed) << " passed";
    if (caseStats.total > 0) {
        std::cout << ", cases " << caseStats.passed << "/" << caseStats.total << " passed" << (runAot ? " (VM + AOT file/bytes)" : " (VM)");
    }
    if (!smokeOk) {
        std::cout << ", smoke FAILED";
    }
    std::cout << "\n";

    if (unitPassed + unitFailed == 0 || (!casesDir.empty() && caseStats.total == 0)) {
        std::cerr << "No matching tests found\n";
        return 2;
    }
    return (unitFailed == 0 && caseStats.failed == 0 && smokeOk) ? 0 : 1;
}
