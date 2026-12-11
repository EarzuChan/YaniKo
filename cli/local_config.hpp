#pragma once

#include <filesystem>
#include <string>

namespace yk::cli {

struct LocalConfig {
    bool found = false;
    bool hasLlvmDir = false;
    std::filesystem::path configPath;
    std::filesystem::path llvmDir;
};

// 解析严格 YAML 1.2 子集的 yaniko.local.yaml 文本（首期仅接受可选键 llvm_dir，未知键直接报错）
bool parseLocalConfigYaml(const std::string& yamlText, const std::filesystem::path& configPath, LocalConfig& outConfig, std::string& outError);

// 从起始目录向上逐级父目录查找最近的 yaniko.local.yaml（找到即止；文件可选，未找到返回 true 且 outConfig.found == false）
bool discoverLocalConfig(const std::filesystem::path& startDir, LocalConfig& outConfig, std::string& outError);

} // namespace yk::cli
