#include "yaniko/compiler.h"

#include "backend/bytecode_emitter.hpp"
#include "backend/c11_emitter.hpp"
#include "common/diagnostic.hpp"
#include "frontend/hir_inliner.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "frontend/typechecker.hpp"
#include "lowering/lowering.hpp"

#include <exception>
#include <string>
#include <vector>

struct YkCompileResult {
    int succeeded = 0;
    std::vector<yk::Diagnostic> diags;
    std::vector<YkDiagnostic> cDiags;
    std::vector<uint8_t> outputBytes;
    std::string moduleSymbol;
};

extern "C" {

YkCompileResult* yk_compile(const YkCompileOptions* options) {
    auto* res = new (std::nothrow) YkCompileResult();
    if (res == nullptr) {
        return nullptr;
    }

    try {
        if (options == nullptr || options->source_utf8 == nullptr || options->module_name == nullptr) {
            res->diags.push_back(yk::Diagnostic{"<compiler>", 1, 1, true, "invalid compile options"});
            res->cDiags.push_back(YkDiagnostic{res->diags.back().file.c_str(), 1, 1, 1, res->diags.back().message.c_str()});
            return res;
        }

        std::string modName = options->module_name;
        std::string filePath = options->file_path != nullptr ? options->file_path : "<memory>";
        std::string source(options->source_utf8, options->source_len);

        yk::DiagnosticEngine diag(filePath);
        yk::Lexer lexer(std::move(source), diag);
        auto tokens = lexer.tokenize();

        yk::Parser parser(std::move(tokens), diag);
        auto ast = parser.parseModule();

        yk::TypeChecker checker(modName, filePath, diag);
        auto hir = checker.check(ast);
        if (!diag.hasErrors()) {
            yk::inlineHirModule(hir, diag);
        }

        res->diags = diag.items();
        res->cDiags.reserve(res->diags.size());
        for (const auto& d : res->diags) {
            res->cDiags.push_back(YkDiagnostic{d.file.c_str(), d.line, d.column, d.isError ? 1 : 0, d.message.c_str()});
        }

        if (diag.hasErrors()) {
            res->succeeded = 0;
            return res;
        }

        yk::Lowering lowering;
        auto lir = lowering.lower(hir);

        if (options->mode == YK_COMPILE_BYTECODE) {
            res->outputBytes = yk::emitBytecode(lir, diag);
            res->diags = diag.items();
            res->cDiags.clear();
            res->cDiags.reserve(res->diags.size());
            for (const auto& d : res->diags) {
                res->cDiags.push_back(YkDiagnostic{d.file.c_str(), d.line, d.column, d.isError ? 1 : 0, d.message.c_str()});
            }
            res->succeeded = diag.hasErrors() ? 0 : 1;
        } else {
            auto c11 = yk::emitC11(lir);
            res->outputBytes.assign(c11.cSource.begin(), c11.cSource.end());
            res->moduleSymbol = std::move(c11.moduleSymbol);
            res->succeeded = 1;
        }
    } catch (const std::exception& ex) {
        res->diags.push_back(yk::Diagnostic{"<compiler>", 1, 1, true, std::string("internal compiler error: ") + ex.what()});
        res->cDiags.push_back(YkDiagnostic{res->diags.back().file.c_str(), 1, 1, 1, res->diags.back().message.c_str()});
        res->succeeded = 0;
    } catch (...) {
        res->diags.push_back(yk::Diagnostic{"<compiler>", 1, 1, true, "unknown internal compiler error"});
        res->cDiags.push_back(YkDiagnostic{res->diags.back().file.c_str(), 1, 1, 1, res->diags.back().message.c_str()});
        res->succeeded = 0;
    }

    return res;
}

int yk_compile_succeeded(const YkCompileResult* result) {
    return (result != nullptr) ? result->succeeded : 0;
}

size_t yk_compile_diag_count(const YkCompileResult* result) {
    return (result != nullptr) ? result->cDiags.size() : 0;
}

const YkDiagnostic* yk_compile_diag_at(const YkCompileResult* result, size_t index) {
    if (result == nullptr || index >= result->cDiags.size()) {
        return nullptr;
    }
    return &result->cDiags[index];
}

const uint8_t* yk_compile_output_bytes(const YkCompileResult* result, size_t* out_size) {
    if (result == nullptr) {
        if (out_size != nullptr) {
            *out_size = 0;
        }
        return nullptr;
    }
    if (out_size != nullptr) {
        *out_size = result->outputBytes.size();
    }
    return result->outputBytes.empty() ? nullptr : result->outputBytes.data();
}

const char* yk_compile_module_symbol(const YkCompileResult* result) {
    return (result != nullptr) ? result->moduleSymbol.c_str() : "";
}

void yk_compile_result_destroy(YkCompileResult* result) {
    delete result;
}

} // extern "C"
