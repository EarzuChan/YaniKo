#pragma once
#include "frontend/typechecker.hpp"
#include "yaniko/compiler.h"
#include "yaniko/plugin.h"

namespace yk {
struct ModulePlan {
    struct Edit {
        std::string key;
        std::optional<SymbolicExpr> replacement;
        std::vector<BodyEdit> layers;
        uint32_t provider;
        bool propagate;
    };
    std::string module;
    std::vector<std::string> symbols;
    std::vector<Edit> edits;
    std::vector<HirSharedGenericCallDep> sharedGenericCallDeps;
    std::vector<HirSpecializedGenericDep> specializedGenericDeps;
    std::vector<HirEmbeddedBodyDep> embeddedBodyDeps;
};

struct CompiledTemplateLoc {
    std::string contractKey;
    std::string name;
    std::string sourceFile;
    uint32_t line = 0;
    uint32_t column = 0;
    uint32_t offset = 0;
    bool isType = false;
};

struct CompiledFuncContract {
    std::string moduleName;
    std::string symbolKey;
    uint64_t sigHash = 0;
};

struct CompiledContractSnapshot {
    std::string moduleName;
    std::vector<std::string> requiredDepModules;
    std::vector<CompiledFuncContract> exportedFuncs;
    std::vector<CompiledFuncContract> importedFuncs;
    std::vector<HirContractEntry> exportedTypeContracts;
    std::vector<HirContractEntry> importedTypeContracts;
    std::vector<HirContractEntry> exportedBodyContracts;
    std::vector<HirContractEntry> importedBodyContracts;
    std::vector<HostTypeContract> hostTypeContracts;
    std::vector<HostNativeReq> nativeRequirements;
    std::vector<CompiledTemplateLoc> exportedTemplates;
};

struct SharedVerifyDepInput {
    std::string moduleName;
    bool isApi = true;
    std::vector<std::pair<std::string, std::string>> sources;
    const YkCompileResult* compileResult = nullptr;
    const uint8_t* yklibData = nullptr;
    size_t yklibSize = 0;
};

HirModule runPlugins(TypeChecker& checker, const std::vector<ModuleFileInput>& files, std::span<const YkPluginPass> passes, DiagnosticEngine& diag, ModulePlan& plan, std::span<const ModulePlan* const> dependencies,
                     std::unique_ptr<TypeChecker>* outChecker = nullptr, std::unique_ptr<LogicalProgram>* outProgram = nullptr);
const ModulePlan& compileResultPlan(const YkCompileResult& result);
const CompiledContractSnapshot& compileResultContracts(const YkCompileResult& result);
const std::vector<std::pair<std::string, std::string>>& compileResultSources(const YkCompileResult& result);
bool verifySharedGenericDeps(const std::string& consumerModule, const std::vector<std::pair<std::string, std::string>>& consumerSources, const std::vector<SharedVerifyDepInput>& visibleDeps,
                             const std::vector<HirSharedGenericCallDep>& probesToVerify, std::string& outFailureReason);
} // namespace yk
