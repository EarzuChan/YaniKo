#include "yaniko/compiler.h"

#include "backend/bytecode_emitter.hpp"
#include "backend/c11_emitter.hpp"
#include "common/diagnostic.hpp"
#include "compile_result_internal.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "frontend/plugin_host.hpp"
#include "frontend/typechecker.hpp"
#include "lowering/lowering.hpp"
#include "yk_std_sources.hpp"
#ifndef YK_FAULT_TEST
#include "yklib_archive.hpp"
#endif

#include <exception>
#include <string>
#include <vector>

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

    res->plan.sharedGenericCallDeps = hir.sharedGenericCallDeps;
    res->plan.specializedGenericDeps = hir.specializedGenericDeps;
    res->plan.embeddedBodyDeps = hir.embeddedBodyDeps;

    yk::Lowering lowering;
    auto lir = lowering.lower(hir);

    res->contracts.moduleName = modName;
    res->contracts.requiredDepModules = hir.requiredDepModules;
    res->contracts.exportedTypeContracts = hir.exportedTypeContracts;
    res->contracts.importedTypeContracts = hir.importedTypeContracts;
    res->contracts.exportedBodyContracts = hir.exportedBodyContracts;
    res->contracts.importedBodyContracts = hir.importedBodyContracts;
    res->contracts.hostTypeContracts = hir.hostTypeContracts;
    res->contracts.nativeRequirements = hir.nativeRequirements;
    for (const auto& fn : lir.functions) {
        if (fn.isExported && !fn.isImported) {
            res->contracts.exportedFuncs.push_back(yk::CompiledFuncContract{modName, fn.exportSymbolKey.empty() ? fn.name : fn.exportSymbolKey, fn.sigHash});
        }
    }
    for (const auto& imp : lir.imports) {
        res->contracts.importedFuncs.push_back(yk::CompiledFuncContract{imp.moduleName, imp.symbolKey, imp.sigHash});
    }
    for (const auto& t : hir.templates) {
        if (!t.dependency && t.published && !t.contractKey.empty()) {
            res->contracts.exportedTemplates.push_back(yk::CompiledTemplateLoc{t.contractKey, t.name, t.sourceFile, t.loc.line, t.loc.column, t.loc.offset, t.typeDeclaration});
        }
    }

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

#ifndef YK_FAULT_TEST
const ModulePlan& compileResultPlan(const YkCompileResult& result) {
    return result.plan;
}

const CompiledContractSnapshot& compileResultContracts(const YkCompileResult& result) {
    return result.contracts;
}

const std::vector<std::pair<std::string, std::string>>& compileResultSources(const YkCompileResult& result) {
    return result.sources;
}

bool verifySharedGenericDeps(const std::string& consumerModule, const std::vector<std::pair<std::string, std::string>>& consumerSources, const std::vector<SharedVerifyDepInput>& visibleDeps,
                             const std::vector<HirSharedGenericCallDep>& probesToVerify, std::string& outFailureReason) {
    outFailureReason.clear();
    if (probesToVerify.empty()) {
        return true;
    }

    std::vector<TypeChecker::SharedGenericVerifyProbe> probes;
    probes.reserve(probesToVerify.size());
    for (const auto& dep : probesToVerify) {
        const SharedVerifyDepInput* targetDep = nullptr;
        for (const auto& vd : visibleDeps) {
            if (vd.moduleName == dep.moduleName) {
                targetDep = &vd;
                break;
            }
        }
        if (targetDep == nullptr || targetDep->compileResult == nullptr || !targetDep->compileResult->succeeded) {
            outFailureReason = "module '" + consumerModule + "' depends on unavailable module '" + dep.moduleName + "' for shared generic '" + dep.templateKey + "'";
            return false;
        }
        const auto& snap = targetDep->compileResult->contracts;
        const CompiledTemplateLoc* matchedLoc = nullptr;
        for (const auto& tl : snap.exportedTemplates) {
            if (tl.contractKey == dep.templateKey) {
                matchedLoc = &tl;
                break;
            }
        }
        bool hasBodyExport = false;
        for (const auto& bc : snap.exportedBodyContracts) {
            if (bc.key == dep.templateKey) {
                hasBodyExport = true;
                break;
            }
        }
        if (matchedLoc == nullptr || !hasBodyExport) {
            outFailureReason = "module '" + consumerModule + "' depends on shared generic template '" + dep.templateKey + "' in '" + dep.moduleName + "', which was removed or changed signature";
            return false;
        }
        probes.push_back(TypeChecker::SharedGenericVerifyProbe{dep.moduleName, dep.templateKey, dep.exportSymbolKey, dep.logicalTypeArgs, dep.sigHash, matchedLoc->sourceFile, matchedLoc->offset, matchedLoc->name, matchedLoc->isType});
    }

    struct OwnedParsedFile {
        std::string moduleName;
        std::string filePath;
        bool isDep = false;
        bool isApiDep = true;
        AstModule ast;
    };
    std::vector<OwnedParsedFile> parsed;
    std::unordered_set<std::string> seenFilePaths;
    DiagnosticEngine diag("__ykdev_probe__.yk");

    auto parseFile = [&](const std::string& modName, std::string fpath, const std::string& srcText, bool isDep, bool isApiDep, bool disambiguatePath) {
        if (fpath.empty()) {
            fpath = modName + ".yk";
        }
        if (disambiguatePath && seenFilePaths.contains(fpath)) {
            fpath = "__consumer__:" + modName + ":" + std::to_string(parsed.size()) + ":" + fpath;
        }
        seenFilePaths.insert(fpath);
        DiagnosticEngine fdiag(fpath);
        Lexer lexer(srcText, fdiag);
        auto tokens = lexer.tokenize();
        Parser parser(std::move(tokens), fdiag, modName == "std");
        auto ast = parser.parseModule();
        for (const auto& d : fdiag.items()) {
            diag.error(d.file, SourceLoc{d.line, d.column, 0, 0}, d.message);
        }
        parsed.push_back(OwnedParsedFile{modName, std::move(fpath), isDep, isApiDep, std::move(ast)});
    };

    bool hasExplicitStd = false;
    for (const auto& vd : visibleDeps) {
        if (vd.moduleName == "std") {
            hasExplicitStd = true;
            break;
        }
    }
    if (!hasExplicitStd && consumerModule != "std") {
        for (const auto& ef : builtinStdSourceFiles()) {
            parseFile("std", ef.filePath, std::string(ef.sourceUtf8, ef.sourceLen), true, true, false);
        }
    }

    std::vector<YklibLoadedPackage> loadedYklibDeps;
    loadedYklibDeps.reserve(visibleDeps.size());
    std::vector<const ModulePlan*> plans;
    for (const auto& vd : visibleDeps) {
        if (vd.yklibData != nullptr && vd.yklibSize > 0u) {
            YklibLoadedPackage pkg;
            std::string loadErr;
            if (!validateAndLoadYklib(vd.yklibData, vd.yklibSize, vd.moduleName, pkg, loadErr)) {
                outFailureReason = "shared generic re-verification failed loading .yklib '" + vd.moduleName + "': " + loadErr;
                return false;
            }
            if (!pkg.plan.edits.empty()) {
                plans.push_back(&pkg.plan);
            }
            loadedYklibDeps.push_back(std::move(pkg));
            continue;
        }
        for (const auto& [fpath, text] : vd.sources) {
            parseFile(vd.moduleName, fpath, text, true, vd.isApi, false);
        }
        if (vd.compileResult != nullptr && !vd.compileResult->plan.edits.empty()) {
            plans.push_back(&vd.compileResult->plan);
        }
    }
    for (const auto& [fpath, text] : consumerSources) {
        parseFile(consumerModule, fpath, text, true, false, true);
    }

    std::string probeModName = "__ykdev_probe__";
    std::string probeFileName = "__ykdev_probe__.yk";
    while (seenFilePaths.contains(probeFileName)) {
        probeFileName = "_" + probeFileName;
    }
    parsed.push_back(OwnedParsedFile{probeModName, probeFileName, false, true, AstModule{}});

    if (diag.hasErrors()) {
        outFailureReason = "shared generic re-verification parse error for '" + consumerModule + "': " + diag.items().front().message;
        return false;
    }

    std::unordered_set<std::string> providedNames;
    providedNames.insert("std");
    for (const auto& vd : visibleDeps) {
        providedNames.insert(vd.moduleName);
    }

    std::vector<ModuleFileInput> inputs;
    for (const auto& p : parsed) {
        if (p.moduleName == probeModName) {
            continue;
        }
        inputs.push_back(ModuleFileInput{p.moduleName, p.filePath, p.isDep, p.isApiDep, &p.ast});
    }
    size_t yklibIdx = 0;
    for (const auto& vd : visibleDeps) {
        if (vd.yklibData != nullptr && vd.yklibSize > 0u) {
            const auto& pkg = loadedYklibDeps[yklibIdx++];
            for (const auto& df : pkg.files) {
                if (df.isOpaquePrivateDepStub && providedNames.contains(df.ownerModule)) {
                    continue;
                }
                inputs.push_back(ModuleFileInput{df.ownerModule, df.filePath, true, df.isOpaquePrivateDepStub ? false : vd.isApi, &df.ast});
            }
        }
    }
    for (const auto& p : parsed) {
        if (p.moduleName == probeModName) {
            inputs.push_back(ModuleFileInput{p.moduleName, p.filePath, p.isDep, p.isApiDep, &p.ast});
        }
    }

    TypeChecker checker(probeModName, probeFileName, diag);
    checker.setSharedGenericVerifyProbes(std::move(probes));
    ModulePlan probePlan;
    probePlan.module = probeModName;
    HirModule hir = plans.empty() ? checker.checkFiles(inputs) : runPlugins(checker, inputs, {}, diag, probePlan, plans);
    if (diag.hasErrors()) {
        outFailureReason = "module '" + consumerModule + "' shared generic call incompatible after edit: " + diag.items().front().message;
        return false;
    }

    for (const auto& dep : probesToVerify) {
        for (const auto& spec : hir.specializedGenericDeps) {
            if (spec.moduleName == dep.moduleName && spec.templateKey == dep.templateKey && spec.logicalTypeArgs == dep.logicalTypeArgs) {
                outFailureReason = "module '" + consumerModule + "' shared generic call to '" + dep.templateKey + "' in '" + dep.moduleName + "' now requires local specialization due to binding divergence";
                return false;
            }
        }
        const HirSharedGenericCallDep* matched = nullptr;
        for (const auto& sh : hir.sharedGenericCallDeps) {
            if (sh.moduleName == dep.moduleName && sh.templateKey == dep.templateKey && sh.logicalTypeArgs == dep.logicalTypeArgs) {
                matched = &sh;
                break;
            }
        }
        if (matched == nullptr) {
            outFailureReason = "module '" + consumerModule + "' shared generic call to '" + dep.templateKey + "' in '" + dep.moduleName + "' is no longer shared";
            return false;
        }
        if (matched->exportSymbolKey != dep.exportSymbolKey || matched->sigHash != dep.sigHash) {
            outFailureReason = "module '" + consumerModule + "' shared generic call to '" + dep.templateKey + "' in '" + dep.moduleName + "' changed exported symbol or TypeWitness signature";
            return false;
        }
    }
    return true;
}
#endif

} // namespace yk
