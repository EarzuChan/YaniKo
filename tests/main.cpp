#include "runner/case_runner.hpp"
#include "test_framework.hpp"

#include <filesystem>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    std::cout << std::unitbuf;
    std::filesystem::path yaniExe;
    std::filesystem::path yaniHostExe;
    std::filesystem::path casesDir;
    bool runAot = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--yani" && i + 1 < argc) {
            yaniExe = argv[++i];
        } else if (arg == "--yani-host" && i + 1 < argc) {
            yaniHostExe = argv[++i];
        } else if (arg == "--cases" && i + 1 < argc) {
            casesDir = argv[++i];
        } else if (arg == "--aot") {
            runAot = true;
        }
    }

    int unitPassed = 0;
    int unitFailed = 0;
    for (const auto& tc : yk::test::registry()) {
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
        caseStats = yk::test::runDualModeCases(yaniExe, casesDir, runAot);
        if (runAot) {
            smokeOk = yk::test::runBuildAndHostSmoke(yaniExe, yaniHostExe, casesDir);
        }
    }

    std::cout << "\nSummary: unit " << unitPassed << "/" << (unitPassed + unitFailed) << " passed";
    if (caseStats.total > 0) {
        std::cout << ", cases " << caseStats.passed << "/" << caseStats.total << " passed" << (runAot ? " (VM + AOT)" : " (VM)");
    }
    if (!smokeOk) {
        std::cout << ", smoke FAILED";
    }
    std::cout << "\n";

    return (unitFailed == 0 && caseStats.failed == 0 && smokeOk) ? 0 : 1;
}
