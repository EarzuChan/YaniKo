#pragma once

#include "common/diagnostic.hpp"
#include "frontend/plugin_host.hpp"
#include "yaniko/compiler.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct YkCompileResult {
    int succeeded = 0;
    std::vector<yk::Diagnostic> diags;
    std::vector<YkDiagnostic> cDiags;
    std::vector<uint8_t> outputBytes;
    std::string moduleSymbol;
    yk::ModulePlan plan;
    std::vector<std::pair<std::string, std::string>> sources;
    yk::CompiledContractSnapshot contracts;
};

namespace yk {

inline void finalizeCompileResultDiags(YkCompileResult& res, DiagnosticEngine&& diag) {
    if (diag.hasErrors()) {
        res.succeeded = 0;
        res.outputBytes.clear();
        res.moduleSymbol.clear();
    }
    res.diags = std::move(diag).takeItems();
    res.cDiags.clear();
    res.cDiags.reserve(res.diags.size());
    for (const auto& d : res.diags) {
        res.cDiags.push_back(YkDiagnostic{d.file.c_str(), d.line, d.column, d.isError ? 1 : 0, d.message.c_str()});
    }
}

} // namespace yk
