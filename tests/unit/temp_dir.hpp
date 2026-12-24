#pragma once

#include <windows.h>

#include <filesystem>
#include <string>
#include <system_error>

namespace yk::test {

struct TempDirGuard {
    std::filesystem::path dir;

    explicit TempDirGuard(const std::string& tag) : dir(std::filesystem::temp_directory_path() / ("yk_unit_" + tag + "_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()))) {
        // 只清理本次成功创建的目录
        if (!std::filesystem::create_directory(dir))
            throw std::filesystem::filesystem_error("Test directory already exists", dir, std::make_error_code(std::errc::file_exists));
    }
    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

} // namespace yk::test
