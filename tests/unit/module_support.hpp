#pragma once

#include "backend/bytecode_emitter.hpp"
#include "core/dev_bridge.h"
#include "core/image_meta.h"
#include "core/yklib_format.h"
#include "frontend/hir_visit.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "frontend/plugin_host.hpp"
#include "frontend/sym_type.hpp"
#include "frontend/typechecker.hpp"
#include "lowering/lowering.hpp"
#include "test_framework.hpp"
#include "temp_dir.hpp"
#include "vm/vm_compat.h"
#include "vm/ykb_internal.h"
#include "yaniko/aot.h"
#include "yaniko/bind.hpp"
#include "yaniko/compiler.h"
#include "yaniko/dev.h"
#include "yaniko/plugin.h"
#include "yaniko/runtime.h"
#include "yk_std_sources.hpp"
#include "yklib_archive.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace yk;

extern "C" const YkPluginPass* yk_memory_context();

namespace {

namespace fs = std::filesystem;

static_assert(YK_RUNTIME_ABI_VERSION == 32u, "Coroutine contracts require runtime ABI 32");
static_assert(YK_BYTECODE_MAJOR_VERSION == 15u, "Coroutine contracts require bytecode major version 15");
static_assert(YK_YKB_FORMAT_MAJOR == YK_BYTECODE_MAJOR_VERSION && YK_YKB_FORMAT_MINOR == 0u, "Coroutine contracts require .ykb format 15.0");
static_assert(sizeof(YkTypeContext) == sizeof(void*), "YkTypeContext must occupy one pointer");

inline YkStatus callExport0(YkSpace* sp, const char* mod, const char* fn, const char* retSig, void* ret) {
    const YkHostFuncSig sig{0u, 0u, nullptr, retSig};
    return yk_space_call(sp, mod, fn, &sig, nullptr, ret);
}

inline YkStatus callExport(YkSpace* sp, const char* mod, const char* fn, std::initializer_list<const char*> params, const char* retSig, void* args, void* ret) {
    const YkHostFuncSig sig{0u, static_cast<uint32_t>(params.size()), params.size() > 0u ? params.begin() : nullptr, retSig};
    return yk_space_call(sp, mod, fn, &sig, args, ret);
}

struct ProcOut {
    int exitCode = -1;
    std::string out;
    std::string err;
};

inline void writeLfFile(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::string lf;
    lf.reserve(content.size());
    for (size_t i = 0; i < content.size(); ++i) {
        if (content[i] == '\r' && i + 1 < content.size() && content[i + 1] == '\n') {
            continue;
        }
        lf.push_back(content[i]);
    }
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    YK_ASSERT_TRUE(static_cast<bool>(ofs));
    ofs.write(lf.data(), static_cast<std::streamsize>(lf.size()));
}

inline ProcOut runCmdCapture(const std::wstring& cmdLine) {
    ProcOut res;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE outR = nullptr;
    HANDLE outW = nullptr;
    HANDLE errR = nullptr;
    HANDLE errW = nullptr;
    if (!CreatePipe(&outR, &outW, &sa, 0) || !CreatePipe(&errR, &errW, &sa, 0)) {
        return res;
    }
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errR, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = outW;
    si.hStdError = errW;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdLine;
    BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    CloseHandle(outW);
    CloseHandle(errW);
    if (!ok) {
        CloseHandle(outR);
        CloseHandle(errR);
        return res;
    }

    auto drain = [](HANDLE h, std::string& dst) {
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n > 0) {
            dst.append(buf, n);
        }
    };
    std::thread tErr([&]() { drain(errR, res.err); });
    drain(outR, res.out);
    tErr.join();
    CloseHandle(outR);
    CloseHandle(errR);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    res.exitCode = static_cast<int>(code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return res;
}

using yk::test::TempDirGuard;

struct ParsedUnit {
    std::string moduleName;
    std::string filePath;
    bool isDep = false;
    bool isApiDep = true;
    AstModule ast;
};

inline HirModule checkWithStd(const std::string& modName, const std::string& primaryFile, const std::vector<std::tuple<std::string, std::string, bool, bool, std::string>>& units, DiagnosticEngine& diag,
                              const std::vector<EmbeddedStdFile>& stdFiles = builtinStdSourceFiles()) {
    std::vector<ParsedUnit> parsed;
    parsed.reserve(stdFiles.size() + units.size());
    for (const auto& ef : stdFiles) {
        Lexer lex(std::string(ef.sourceUtf8, ef.sourceLen), diag);
        Parser par(lex.tokenize(), diag, true);
        parsed.push_back(ParsedUnit{"std", ef.filePath, true, true, par.parseModule()});
    }
    for (const auto& [m, path, isDep, isApi, src] : units) {
        Lexer lex(src, diag);
        Parser par(lex.tokenize(), diag);
        parsed.push_back(ParsedUnit{m, path, isDep, isApi, par.parseModule()});
    }
    std::vector<ModuleFileInput> inputs;
    inputs.reserve(parsed.size());
    for (const auto& pu : parsed) {
        inputs.push_back(ModuleFileInput{pu.moduleName, pu.filePath, pu.isDep, pu.isApiDep, &pu.ast});
    }
    TypeChecker checker(modName, primaryFile, diag);
    return checker.checkFiles(inputs);
}

inline size_t countLocalBodiesForTemplate(const HirModule& mod, const std::string& tmplName, bool includeDepTemplates = true) {
    size_t count = 0;
    for (const auto& t : mod.templates) {
        if (t.typeDeclaration || t.name != tmplName) {
            continue;
        }
        if (!includeDepTemplates && t.dependency) {
            continue;
        }
        for (uint32_t fid : t.instances) {
            if (fid < mod.functions.size() && mod.functions[fid].body != nullptr && !mod.functions[fid].isImported) {
                ++count;
            }
        }
    }
    return count;
}

} // namespace
