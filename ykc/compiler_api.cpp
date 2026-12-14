#include "yaniko/compiler.h"

#include "backend/bytecode_emitter.hpp"
#include "backend/c11_emitter.hpp"
#include "common/diagnostic.hpp"
#include "frontend/hir_inliner.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "frontend/typechecker.hpp"
#include "lowering/lowering.hpp"
#include "yk_std_sources.hpp"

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
    if (options == nullptr || options->source_utf8 == nullptr || options->module_name == nullptr) {
        YkCompileModuleOptions bad{};
        return yk_compile_module(&bad);
    }
    YkSourceFile sf;
    sf.file_path = options->file_path != nullptr ? options->file_path : "<memory>";
    sf.source_utf8 = options->source_utf8;
    sf.source_len = options->source_len;

    YkCompileModuleOptions mopt{};
    mopt.module_name = options->module_name;
    mopt.files = &sf;
    mopt.file_count = 1u;
    mopt.deps = nullptr;
    mopt.dep_count = 0u;
    mopt.mode = options->mode;
    mopt.arch = options->arch;
    return yk_compile_module(&mopt);
}

YkCompileResult* yk_compile_module(const YkCompileModuleOptions* options) {
    auto* res = new (std::nothrow) YkCompileResult();
    if (res == nullptr) {
        return nullptr;
    }

    try {
        if (options == nullptr || options->module_name == nullptr || options->module_name[0] == '\0' || options->files == nullptr || options->file_count == 0u) {
            res->diags.push_back(yk::Diagnostic{"<compiler>", 1, 1, true, "invalid compile options"});
            res->cDiags.push_back(YkDiagnostic{res->diags.back().file.c_str(), 1, 1, 1, res->diags.back().message.c_str()});
            return res;
        }

        std::string modName = options->module_name;
        std::string primaryFile = (options->files[0].file_path != nullptr) ? options->files[0].file_path : "<memory>";
        yk::DiagnosticEngine diag(primaryFile);

        struct OwnedParsedFile {
            std::string moduleName;
            std::string filePath;
            bool isDep = false;
            bool isApiDep = true;
            yk::AstModule ast;
        };
        std::vector<OwnedParsedFile> parsed;
        size_t totalFiles = options->file_count;
        bool hasExplicitStdDep = false;
        if (options->deps != nullptr) {
            for (size_t di = 0; di < options->dep_count; ++di) {
                if (options->deps[di].module_name != nullptr && std::string(options->deps[di].module_name) == "std") {
                    hasExplicitStdDep = true;
                }
                totalFiles += options->deps[di].file_count;
            }
        }
        const bool injectBuiltinStd = (modName != "std" && !hasExplicitStdDep);
        if (injectBuiltinStd) {
            totalFiles += yk::builtinStdSourceFiles().size();
        }
        parsed.reserve(totalFiles);

        auto parseOne = [&](const char* fmod, const YkSourceFile& sf, bool isDep, bool isApiDep) {
            std::string fpath = (sf.file_path != nullptr) ? sf.file_path : "<memory>";
            std::string src(sf.source_utf8 != nullptr ? sf.source_utf8 : "", sf.source_len);
            yk::DiagnosticEngine fdiag(fpath);
            yk::Lexer lexer(std::move(src), fdiag);
            auto tokens = lexer.tokenize();
            yk::Parser parser(std::move(tokens), fdiag, std::string(fmod) == "std");
            auto ast = parser.parseModule();
            for (const auto& d : fdiag.items()) {
                diag.error(d.file, yk::SourceLoc{d.line, d.column, 0, 0}, d.message);
            }
            parsed.push_back(OwnedParsedFile{fmod, std::move(fpath), isDep, isApiDep, std::move(ast)});
        };

        if (injectBuiltinStd) {
            for (const auto& ef : yk::builtinStdSourceFiles()) {
                YkSourceFile sf{ef.filePath, ef.sourceUtf8, ef.sourceLen};
                parseOne("std", sf, true, true);
            }
        }
        if (options->deps != nullptr) {
            for (size_t di = 0; di < options->dep_count; ++di) {
                const auto& dep = options->deps[di];
                if (dep.module_name == nullptr || dep.files == nullptr) {
                    continue;
                }
                for (size_t fi = 0; fi < dep.file_count; ++fi) {
                    parseOne(dep.module_name, dep.files[fi], true, dep.is_api != 0);
                }
            }
        }
        for (size_t fi = 0; fi < options->file_count; ++fi) {
            parseOne(modName.c_str(), options->files[fi], false, true);
        }

        std::vector<yk::ModuleFileInput> inputs;
        inputs.reserve(parsed.size());
        for (const auto& p : parsed) {
            inputs.push_back(yk::ModuleFileInput{p.moduleName, p.filePath, p.isDep, p.isApiDep, &p.ast});
        }

        yk::TypeChecker checker(modName, primaryFile, diag);
        auto hir = checker.checkFiles(inputs);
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

namespace yk {

std::string compileWithStdToLirDump(const std::string& src, std::string* outFirstErr) {
    DiagnosticEngine diag("test.yk");
    struct ParsedEntry {
        std::string modName;
        std::string filePath;
        bool isDep = false;
        bool isApiDep = false;
        AstModule ast;
    };
    std::vector<ParsedEntry> parsed;
    for (const auto& ef : builtinStdSourceFiles()) {
        Lexer lex(std::string(ef.sourceUtf8, ef.sourceLen), diag);
        Parser par(lex.tokenize(), diag, true);
        parsed.push_back(ParsedEntry{"std", ef.filePath, true, true, par.parseModule()});
    }
    {
        Lexer lex(src, diag);
        Parser par(lex.tokenize(), diag);
        parsed.push_back(ParsedEntry{"mod", "test.yk", false, true, par.parseModule()});
    }
    std::vector<ModuleFileInput> inputs;
    inputs.reserve(parsed.size());
    for (const auto& pe : parsed) {
        inputs.push_back(ModuleFileInput{pe.modName, pe.filePath, pe.isDep, pe.isApiDep, &pe.ast});
    }
    TypeChecker checker("mod", "test.yk", diag);
    auto hir = checker.checkFiles(inputs);
    if (!diag.hasErrors()) {
        inlineHirModule(hir, diag);
    }
    if (diag.hasErrors()) {
        if (outFirstErr != nullptr && !diag.items().empty()) {
            *outFirstErr = diag.items()[0].message;
        }
        return {};
    }
    Lowering lowering;
    auto lir = lowering.lower(hir);
    return dumpLir(lir);
}

} // namespace yk
