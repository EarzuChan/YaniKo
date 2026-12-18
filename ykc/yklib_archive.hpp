#pragma once

#include "frontend/ast.hpp"
#include "frontend/plugin_host.hpp"
#include "frontend/typechecker.hpp"
#include "lowering/lir.hpp"
#include "yaniko/compiler.h"
#include "yaniko/plugin.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace yk {

struct YklibDirectDep {
    std::string name;
    bool isApi = false;
};

struct YklibExternalImport {
    std::string dllName;
    std::string symbolName;
};

struct YklibManifestContract {
    std::string moduleName;
    std::string moduleVersion;
    std::vector<YklibDirectDep> directDeps;
    std::vector<YklibExternalImport> externalImports;
    std::vector<CompiledFuncContract> exportedFuncs;
    std::vector<HirContractEntry> exportedTypeContracts;
    std::vector<HirContractEntry> exportedBodyContracts;
    std::vector<HostTypeContract> hostTypeContracts;
    std::vector<HostNativeReq> nativeRequirements;
    std::vector<CompiledTemplateLoc> exportedTemplates;
};

struct YklibDeserializedFile {
    std::string ownerModule;
    std::string filePath;
    bool isOpaquePrivateDepStub = false;
    AstModule ast;
};

struct YklibAotSlice {
    YkTargetArch arch = YK_ARCH_X64;
    const uint8_t* data = nullptr;
    size_t size = 0;
};

struct YklibLoadedPackage {
    YklibManifestContract manifest;
    std::vector<YklibDeserializedFile> files;
    ModulePlan plan;
    bool hasBytecode = false;
    const uint8_t* bytecodeData = nullptr;
    size_t bytecodeSize = 0;
    std::vector<YklibAotSlice> aotImages;
};

struct YklibAotImageInput {
    YkTargetArch arch = YK_ARCH_X64;
    std::vector<uint8_t> yknBytes;
};

struct YklibPackCompileInput {
    std::string moduleName;
    std::string moduleVersion = "0.1.0";
    std::vector<YklibDirectDep> directDeps;
    std::vector<YkSourceFile> files;
    std::vector<YkDepModule> sourceDeps;
    std::vector<const YkCompileResult*> sourceDepResults;
    std::vector<YkPrecompiledDep> precompiledDeps;
    std::span<const YkPluginPass> pluginPasses;
    bool includeBytecode = true;
    bool emitC11ForAot = false;
};

struct YklibPackCompileArtifacts {
    bool succeeded = false;
    std::vector<Diagnostic> diags;
    std::vector<uint8_t> manifestContractSection;
    std::vector<uint8_t> typedHirSection;
    std::vector<uint8_t> bytecodeSection;
    std::string c11Source;
    std::string moduleSymbol;
    YkCompileResult* compileResult = nullptr;
};

struct YklibInterfaceExtractor {
    static bool extractAndSerialize(const TypeChecker& checker, const HirModule& hir, const LirModule& lir, const std::string& moduleName, const std::string& moduleVersion, const std::vector<YklibDirectDep>& directDeps,
                                    const std::vector<ModuleFileInput>& moduleInputs, const ModulePlan& plan, std::vector<uint8_t>& outManifestSection, std::vector<uint8_t>& outTypedHirSection, std::string& outErr);

    static bool verifyLoadedPackageAgainstChecker(TypeChecker& checker, HirModule& hir, const LirModule& lir, const YklibLoadedPackage& pkg, std::string& outErr);
};

// 仅解析并校验 .yklib 头部、校验和与清单契约段（供模块依赖图扫描快速读取元数据与直接依赖列表）
bool inspectYklibManifest(const uint8_t* data, size_t size, YklibManifestContract& outManifest, std::string& outErr);

// 完整校验 .yklib 外层头、ABI 版本、校验和、内嵌 .ykb/.ykn 一致性并反序列化无源码 Typed-HIR 段
bool validateAndLoadYklib(const uint8_t* data, size_t size, const std::string& expectedModuleName, YklibLoadedPackage& outPkg, std::string& outErr);

// 编译上游模块以准备 .yklib 各段与可选 C11 产物（单次运行前端与插件）
YklibPackCompileArtifacts compileModuleForYklib(const YklibPackCompileInput& input);

// 将清单契约段、无源码 Typed-HIR 段、可选 .ykb 段与各架构 .ykn 段封装为带 64 位校验和的 .yklib 归档
bool assembleYklibArchive(const std::vector<uint8_t>& manifestContractSection, const std::vector<uint8_t>& typedHirSection, const std::vector<uint8_t>* bytecodeSection, std::span<const YklibAotImageInput> aotImages,
                          std::vector<uint8_t>& outYklibBytes, std::string& outErr);

// 从已校验的 .yklib 构建只读编译快照（供 ykdev 热重载会话登记预编译依赖）
YkCompileResult* createCompileResultSnapshotFromYklib(const uint8_t* data, size_t size, std::string& outErr);

} // namespace yk
