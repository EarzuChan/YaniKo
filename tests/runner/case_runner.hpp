#pragma once

#include <filesystem>
#include <string>

namespace yk::test {

struct CaseRunnerStats {
    int total = 0;
    int passed = 0;
    int failed = 0;
};

CaseRunnerStats runDualModeCases(const std::filesystem::path& selfExe, const std::filesystem::path& yaniExe, const std::filesystem::path& yaniHostExe, const std::filesystem::path& casesDir, bool runAot,
                                 const std::filesystem::path& extDllPath = {});
bool runBuildAndHostSmoke(const std::filesystem::path& yaniExe, const std::filesystem::path& yaniHostExe, const std::filesystem::path& casesDir);

} // namespace yk::test
