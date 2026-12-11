#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace yk {

struct DepSpec {
    std::string name;
    std::string path;
    bool isApi = false;
    uint32_t line = 1;
};

struct ModuleManifest {
    std::string name;
    std::string version = "0.1.0";
    std::string srcDir = "src";
    std::vector<DepSpec> dependencies;
    std::vector<std::string> externalDirs;
    std::string manifestPath;
    std::string manifestDir;
};

struct LoadedModuleNode {
    ModuleManifest manifest;
    std::vector<std::string> sourceFiles;
    std::vector<std::pair<std::string, bool>> directDeps;
};

bool isValidModuleName(const std::string& name);

bool parseManifestYaml(const std::string& yamlText, const std::string& filePath, ModuleManifest& out, std::string& outError, bool allowStdName = false);

bool loadManifestFile(const std::string& yamlPath, ModuleManifest& out, std::string& outError, bool allowStdName = false);

bool collectModuleSourceFiles(const ModuleManifest& manifest, std::vector<std::string>& outFilePaths, std::string& outError);

bool loadModuleGraph(const std::string& entryDirOrYaml, const std::string& stdDir, std::vector<LoadedModuleNode>& outTopoOrder, std::string& outError);

} // namespace yk
