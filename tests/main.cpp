#include "runner/case_runner.hpp"
#include "test_framework.hpp"

#include <filesystem>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    std::filesystem::path yaniExe;
    std::filesystem::path casesDir;
    bool runAot = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--yani" && i + 1 < argc) {
            yaniExe = argv[++i];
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
    if (!yaniExe.empty() && !casesDir.empty()) {
        caseStats = yk::test::runDualModeCases(yaniExe, casesDir, runAot);
    }

    std::cout << "\nSummary: unit " << unitPassed << "/" << (unitPassed + unitFailed) << " passed";
    if (caseStats.total > 0) {
        std::cout << ", cases " << caseStats.passed << "/" << caseStats.total << " passed" << (runAot ? " (VM + AOT)" : " (VM)");
    }
    std::cout << "\n";

    return (unitFailed == 0 && caseStats.failed == 0) ? 0 : 1;
}
