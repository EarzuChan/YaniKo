#pragma once
#include "frontend/typechecker.hpp"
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
};
HirModule runPlugins(TypeChecker& checker, const std::vector<ModuleFileInput>& files, std::span<const YkPluginPass> passes, DiagnosticEngine& diag, ModulePlan& plan, std::span<const ModulePlan* const> dependencies);
} // namespace yk
