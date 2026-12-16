#include "yaniko/compiler.h"

#include "backend/bytecode_emitter.hpp"
#include "backend/c11_emitter.hpp"
#include "common/diagnostic.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "frontend/plugin_host.hpp"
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
    yk::ModulePlan plan;
    std::vector<std::pair<std::string, std::string>> sources;
};

#ifdef YK_FAULT_TEST
namespace yk {
thread_local int compileFault = 0;
}
#endif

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

static void compileModuleImpl(const YkCompileModuleOptions* options, YkCompileResult* res, yk::DiagnosticEngine& diag, std::span<const YkPluginPass> passes, const YkCompileResult* const* dependencies) {
    std::string modName = options->module_name;
    std::string primaryFile = (options->files[0].file_path != nullptr) ? options->files[0].file_path : "<memory>";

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
    std::vector<const yk::ModulePlan*> plans;
    res->plan.module = modName;
    if (dependencies) {
        for (size_t i = 0; i < options->dep_count; ++i) {
            auto* result = dependencies[i];
            if (!result)
                continue;
            const auto& dep = options->deps[i];
            if (!result->succeeded || !dep.module_name || result->plan.module != dep.module_name || dep.file_count != result->sources.size()) {
                diag.error({}, "invalid dependency compile result");
                return;
            }
            for (size_t j = 0; j < dep.file_count; ++j) {
                auto& file = dep.files[j];
                auto& [path, text] = result->sources[j];
                if (path != (file.file_path ? file.file_path : "<memory>") || !file.source_utf8 || text != std::string_view(file.source_utf8, file.source_len)) {
                    diag.error({}, "dependency source mismatch for '" + result->plan.module + "'");
                    return;
                }
            }
            if (!result->plan.edits.empty())
                plans.push_back(&result->plan);
        }
    }
    auto hir = passes.empty() && plans.empty() ? checker.checkFiles(inputs) : yk::runPlugins(checker, inputs, passes, diag, res->plan, plans);
    for (size_t i = 0; i < options->file_count; ++i) {
        auto& file = options->files[i];
        res->sources.emplace_back(file.file_path ? file.file_path : "<memory>", std::string(file.source_utf8 ? file.source_utf8 : "", file.source_len));
    }

#ifdef YK_FAULT_TEST
    if (yk::compileFault) {
        throw std::bad_alloc();
    }
#endif
    if (diag.hasErrors()) {
        res->succeeded = 0;
        return;
    }

    yk::Lowering lowering;
    auto lir = lowering.lower(hir);

    if (options->mode == YK_COMPILE_BYTECODE) {
        res->outputBytes = yk::emitBytecode(lir, diag);
        res->succeeded = diag.hasErrors() ? 0 : 1;
    } else {
        auto c11 = yk::emitC11(lir);
        res->outputBytes.assign(c11.cSource.begin(), c11.cSource.end());
        res->moduleSymbol = std::move(c11.moduleSymbol);
        res->succeeded = 1;
    }
}

YkCompileResult* yk_compile_module(const YkCompileModuleOptions* options) {
    return yk_compile_with_plugins(options, nullptr, 0);
}

YkCompileResult* yk_compile_with_plugins(const YkCompileModuleOptions* options, const YkPluginPass* passes, size_t count) {
    return yk_compile_linked(options, passes, count, nullptr);
}

YkCompileResult* yk_compile_linked(const YkCompileModuleOptions* options, const YkPluginPass* passes, size_t count, const YkCompileResult* const* dependencies) {
    try {
        auto res = std::make_unique<YkCompileResult>();
        const bool valid = options && options->module_name && options->module_name[0] && options->files && options->file_count;
        yk::DiagnosticEngine diag(valid && options->files[0].file_path ? options->files[0].file_path : "<memory>");
        try {
            if (valid && (!count || passes)) {
                compileModuleImpl(options, res.get(), diag, {passes, count}, dependencies);
            } else {
                diag.error("<compiler>", {}, "invalid compile options");
            }
        } catch (const std::exception& ex) {
#ifdef YK_FAULT_TEST
            if (yk::compileFault == 2) {
                throw std::bad_alloc();
            }
#endif
            diag.error("<compiler>", {}, std::string("internal compiler error: ") + ex.what());
        } catch (...) {
            diag.error("<compiler>", {}, "unknown internal compiler error");
        }
        if (diag.hasErrors()) {
            res->succeeded = 0;
            res->outputBytes.clear();
            res->moduleSymbol.clear();
        }
        // 字符串归属固定之后才发布借用指针。
        res->diags = std::move(diag).takeItems();
        res->cDiags.reserve(res->diags.size());
        for (const auto& d : res->diags) {
            res->cDiags.push_back(YkDiagnostic{d.file.c_str(), d.line, d.column, d.isError ? 1 : 0, d.message.c_str()});
        }
        return res.release();
    } catch (...) {
        return nullptr;
    }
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
