#include "common/manifest.hpp"
#include "discovery.hpp"
#include "llvm_toolchain.hpp"
#include "yaniko/plugin.h"
#include "yaniko/runtime.h"

#include <windows.h>
#if defined(_MSC_VER) && defined(_DEBUG)
#include <crtdbg.h>
#endif

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

constexpr int EXIT_USAGE_OR_IO = 100;
constexpr int EXIT_COMPILE_FAIL = 101;
constexpr int EXIT_PANIC = 102;
constexpr SIZE_T CLI_WORKER_STACK_BYTES = 16u * 1024u * 1024u;

struct ScopeTempDir {
    std::filesystem::path dir;
    ~ScopeTempDir() {
        if (!dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    }
};

std::string wideToUtf8(const std::wstring& ws) {
    if (ws.empty()) {
        return "";
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) {
        return "";
    }
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string pathToUtf8(const std::filesystem::path& p) {
    return wideToUtf8(p.wstring());
}

std::filesystem::path utf8ToPath(const std::string& s) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string sanitizeModuleName(const std::filesystem::path& p) {
    auto u8 = p.stem().u8string();
    std::string stem(reinterpret_cast<const char*>(u8.data()), u8.size());
    std::string out;
    for (unsigned char ch : stem) {
        if (std::isalnum(ch) != 0) {
            out.push_back(static_cast<char>(std::tolower(ch)));
        } else {
            out.push_back('_');
        }
    }
    if (out.empty()) {
        out = "main";
    }
    if (!std::isalpha(static_cast<unsigned char>(out[0]))) {
        out = "m_" + out;
    }
    return out;
}

bool readFileBytes(const std::filesystem::path& path, std::string& out, std::string& err) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        err = "cannot open file: " + pathToUtf8(path);
        return false;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    out = ss.str();
    return true;
}

bool writeFileBytes(const std::filesystem::path& path, const void* data, size_t size, std::string& err) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        err = "cannot write file: " + pathToUtf8(path);
        return false;
    }
    if (size > 0) {
        ofs.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    }
    if (!ofs) {
        err = "failed writing file: " + pathToUtf8(path);
        return false;
    }
    return true;
}

std::filesystem::path getExecutableDir() {
    wchar_t buf[MAX_PATH * 4];
    DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0) {
        return std::filesystem::current_path();
    }
    return std::filesystem::path(std::wstring(buf, len)).parent_path();
}

yk::cli::TargetArch hostBinaryArch() {
#if defined(_M_ARM64) || defined(__aarch64__)
    return yk::cli::TargetArch::Arm64;
#else
    return yk::cli::TargetArch::X64;
#endif
}

struct SdkPaths {
    std::filesystem::path includeDir;
    std::filesystem::path libDir;
    std::filesystem::path binDir;
    std::filesystem::path stdDir;
    std::filesystem::path imageSupportSrc;
    std::filesystem::path cacheDir;
};

bool locateSdkPaths(SdkPaths& out, std::string& err) {
    std::filesystem::path exeDir = getExecutableDir();
    out.binDir = exeDir;
    out.cacheDir = exeDir / ".yani_cache";

    std::vector<std::filesystem::path> incCandidates = {
        exeDir / "include",
        exeDir.parent_path() / "include",
    };
#ifdef YK_DEFAULT_INCLUDE_DIR
    incCandidates.emplace_back(YK_DEFAULT_INCLUDE_DIR);
#endif
    for (const auto& c : incCandidates) {
        if (std::filesystem::exists(c / "yaniko" / "runtime.h")) {
            out.includeDir = c;
            break;
        }
    }
    if (out.includeDir.empty()) {
        err = "cannot locate yaniko include directory";
        return false;
    }

    std::vector<std::filesystem::path> libCandidates = {
        exeDir,
        exeDir.parent_path() / "lib",
    };
#ifdef YK_DEFAULT_LIB_DIR
    libCandidates.emplace_back(YK_DEFAULT_LIB_DIR);
#endif
    for (const auto& dir : libCandidates) {
        if (std::filesystem::exists(dir)) {
            if (std::filesystem::exists(dir / "ykimage_support_x64.obj") || std::filesystem::exists(dir / "ykimage_support_arm64.obj") || std::filesystem::exists(dir / "ykimage_support.obj")) {
                out.libDir = dir;
                break;
            }
        }
    }

    std::vector<std::filesystem::path> srcCandidates = {
        exeDir / "image_support.c",
        exeDir.parent_path() / "lib" / "image_support.c",
    };
#ifdef YK_DEFAULT_IMAGE_SUPPORT_SRC
    srcCandidates.emplace_back(YK_DEFAULT_IMAGE_SUPPORT_SRC);
#endif
    for (const auto& s : srcCandidates) {
        if (std::filesystem::exists(s)) {
            out.imageSupportSrc = s;
            break;
        }
    }

    std::vector<std::filesystem::path> stdCandidates = {
        exeDir / "std",
        exeDir.parent_path() / "std",
    };
#ifdef YK_DEFAULT_STD_DIR
    stdCandidates.emplace_back(YK_DEFAULT_STD_DIR);
#endif
    for (const auto& s : stdCandidates) {
        if (std::filesystem::exists(s / "yaniko.module.yaml")) {
            out.stdDir = s;
            break;
        }
    }

    if (out.libDir.empty() && out.imageSupportSrc.empty()) {
        err = "cannot locate ykimage_support.obj or image_support.c";
        return false;
    }
    return true;
}

bool isFileNewerOrMissing(const std::filesystem::path& objPath, const std::vector<std::filesystem::path>& deps) {
    std::error_code ec;
    if (!std::filesystem::exists(objPath, ec)) {
        return true;
    }
    auto objTime = std::filesystem::last_write_time(objPath, ec);
    if (ec) {
        return true;
    }
    for (const auto& dep : deps) {
        if (dep.empty() || !std::filesystem::exists(dep, ec)) {
            continue;
        }
        auto depTime = std::filesystem::last_write_time(dep, ec);
        if (!ec && depTime > objTime) {
            return true;
        }
    }
    return false;
}

bool resolveImageSupportObj(const SdkPaths& sdk, const yk::cli::LlvmToolchain& llvmTc, yk::cli::TargetArch arch, std::filesystem::path& outObj, std::string& err) {
    std::string archTag = (arch == yk::cli::TargetArch::Arm64) ? "arm64" : "x64";
    std::string taggedName = "ykimage_support_" + archTag + ".obj";
    if (!sdk.libDir.empty()) {
        std::filesystem::path prebuilt = sdk.libDir / taggedName;
        if (std::filesystem::exists(prebuilt)) {
            outObj = prebuilt;
            return true;
        }
        if (arch == hostBinaryArch()) {
            std::filesystem::path fallback = sdk.libDir / "ykimage_support.obj";
            if (std::filesystem::exists(fallback)) {
                outObj = fallback;
                return true;
            }
        }
    }

    if (sdk.imageSupportSrc.empty()) {
        err = "cannot locate " + taggedName + " and image_support.c is unavailable";
        return false;
    }

    std::filesystem::path cachedObj = sdk.cacheDir / taggedName;
    std::vector<std::filesystem::path> deps = {
        sdk.imageSupportSrc,
        sdk.includeDir / "yaniko" / "aot.h",
        sdk.includeDir / "yaniko" / "runtime.h",
    };
    if (isFileNewerOrMissing(cachedObj, deps)) {
        if (!yk::cli::compileImageSupportObj(llvmTc, sdk.imageSupportSrc, cachedObj, sdk.includeDir, err)) {
            return false;
        }
    }
    outObj = cachedObj;
    return true;
}

void printDiagnostics(const YkCompileResult* res) {
    size_t diagCount = yk_compile_diag_count(res);
    for (size_t i = 0; i < diagCount; ++i) {
        const YkDiagnostic* d = yk_compile_diag_at(res, i);
        if (d != nullptr) {
            std::cerr << d->file << ":" << d->line << ":" << d->column << ": " << (d->is_error != 0 ? "error" : "warning") << ": " << d->message << "\n";
        }
    }
}

struct PluginList {
    std::unordered_map<std::string, std::shared_ptr<YkCompileResult>> modules;
    std::vector<HMODULE> libraries;
    std::vector<YkPluginPass> passes;
    ~PluginList() {
        modules.clear();
        for (auto it = libraries.rbegin(); it != libraries.rend(); ++it)
            if (*it)
                FreeLibrary(*it);
    }
    bool load(const std::wstring& path) {
        std::error_code ec;
        auto absolute = std::filesystem::absolute(path, ec);
        libraries.push_back(nullptr);
        auto& dll = libraries.back();
        if (path.empty() || ec || !(dll = LoadLibraryExW(absolute.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS))) {
            std::cerr << "error: cannot load plugin '" << wideToUtf8(path) << "'\n";
            return false;
        }
        auto entry = reinterpret_cast<YkGetPluginPass>(GetProcAddress(dll, "yk_plugin_pass"));
        try {
            auto p = entry ? entry() : nullptr;
            if (p && p->abi_version == YK_PLUGIN_ABI_VERSION && p->run && p->plugin_name && p->pass_name) {
                passes.push_back(*p);
                return true;
            }
        } catch (...) {
            std::cerr << "error: plugin entry threw an exception in '" << wideToUtf8(path) << "'\n";
            return false;
        }
        std::cerr << "error: missing or invalid yk_plugin_pass or plugin ABI version mismatch in '" << wideToUtf8(path) << "'\n";
        return false;
    }
};

PluginList plugins;
yk::cli::Registry* testRegistry = nullptr;

YkCompileResult* compileSingle(const YkCompileOptions& o) {
    YkSourceFile file{o.file_path, o.source_utf8, o.source_len};
    YkCompileModuleOptions module{o.module_name, &file, 1, nullptr, 0, o.mode, o.arch};
    auto passes = plugins.passes;
    if (testRegistry)
        passes.push_back(yk::cli::discovery(*testRegistry));
    return yk_compile_with_plugins(&module, passes.data(), passes.size());
}

void printUsage() {
    std::cerr << "Usage:\n"
              << "  yani test [--plugin=<path.dll>]... [--llvm-dir <dir>] <dir | yaniko.module.yaml>\n"
              << "  yani run [--plugin=<path.dll>]... [--aot] [--llvm-dir <dir>] <file.yk | dir | yaniko.module.yaml>\n"
              << "  yani build [--plugin=<path.dll>]... <file.yk | dir | yaniko.module.yaml> [--aot | --bytecode] [--target x64|arm64] [--llvm-dir <dir>] [-o|--out <dir>]\n";
}

// 查找 SDK 目录下的预编译 std 产物（std.ykb 或 std_<arch>.ykn）
std::filesystem::path locatePrebuiltStdArtifact(const SdkPaths& sdk, bool isAot, yk::cli::TargetArch arch) {
    std::string fname = isAot ? (arch == yk::cli::TargetArch::Arm64 ? "std_arm64.ykn" : "std_x64.ykn") : "std.ykb";
    std::vector<std::filesystem::path> cands = {
        sdk.binDir / fname,
        sdk.binDir.parent_path() / "bin" / fname,
    };
#ifdef YK_DEFAULT_BIN_DIR
    cands.emplace_back(std::filesystem::path(YK_DEFAULT_BIN_DIR) / fname);
#endif
    std::error_code ec;
    for (const auto& c : cands) {
        if (std::filesystem::exists(c, ec)) {
            return c;
        }
    }
    return {};
}

struct ModuleSourceBundle {
    std::string name;
    std::vector<std::string> filePaths;
    std::vector<std::string> fileContents;
    std::vector<std::pair<std::string, bool>> directDeps;
    std::vector<std::string> externalDirs;
    std::string manifestDir;
};

// 计算某模块在拓扑图中所有可见依赖（直接依赖 + 传递 api: true 依赖）
std::vector<std::pair<std::string, bool>> computeVisibleDepsForModule(const std::string& modName, const std::vector<ModuleSourceBundle>& topoBundles) {
    std::unordered_map<std::string, const ModuleSourceBundle*> byName;
    for (const auto& b : topoBundles) {
        byName[b.name] = &b;
    }
    auto it = byName.find(modName);
    if (it == byName.end()) {
        return {};
    }
    std::unordered_map<std::string, bool> visible; // depName -> isApiForTarget
    auto dfs = [&](auto&& self, const std::string& curName, bool curIsApi) -> void {
        auto bit = byName.find(curName);
        if (bit == byName.end()) {
            return;
        }
        for (const auto& [dname, depIsApi] : bit->second->directDeps) {
            if (!depIsApi) {
                continue;
            }
            bool effApi = curIsApi && depIsApi;
            auto vit = visible.find(dname);
            if (vit == visible.end()) {
                visible[dname] = effApi;
                self(self, dname, effApi);
            } else if (effApi && !vit->second) {
                vit->second = true;
                self(self, dname, true);
            }
        }
    };
    // 先遍历直接依赖
    for (const auto& [dname, isApi] : it->second->directDeps) {
        auto vit = visible.find(dname);
        if (vit == visible.end()) {
            visible[dname] = isApi;
        } else if (isApi) {
            vit->second = true;
        }
        // 只透出直接依赖的 api: true 传递依赖
        dfs(dfs, dname, isApi);
    }

    std::vector<std::pair<std::string, bool>> ordered;
    for (const auto& b : topoBundles) {
        auto vit = visible.find(b.name);
        if (vit != visible.end() && b.name != modName) {
            ordered.push_back({b.name, vit->second});
        }
    }
    return ordered;
}

bool compileBundleToOutputBytes(const ModuleSourceBundle& target, const std::vector<ModuleSourceBundle>& topoBundles, YkCompileMode mode, YkTargetArch arch, std::vector<uint8_t>& outBytes) {
    std::unordered_map<std::string, const ModuleSourceBundle*> byName;
    for (const auto& b : topoBundles) {
        byName[b.name] = &b;
    }

    std::vector<YkSourceFile> targetFiles;
    targetFiles.reserve(target.filePaths.size());
    for (size_t i = 0; i < target.filePaths.size(); ++i) {
        targetFiles.push_back(YkSourceFile{target.filePaths[i].c_str(), target.fileContents[i].data(), target.fileContents[i].size()});
    }

    auto visibleDeps = computeVisibleDepsForModule(target.name, topoBundles);
    std::vector<std::vector<YkSourceFile>> depFileArrays;
    depFileArrays.reserve(visibleDeps.size());
    std::vector<YkDepModule> depMods;
    depMods.reserve(visibleDeps.size());
    for (const auto& [dname, isApi] : visibleDeps) {
        const auto* db = byName[dname];
        if (db == nullptr) {
            continue;
        }
        std::vector<YkSourceFile> dfs;
        dfs.reserve(db->filePaths.size());
        for (size_t i = 0; i < db->filePaths.size(); ++i) {
            dfs.push_back(YkSourceFile{db->filePaths[i].c_str(), db->fileContents[i].data(), db->fileContents[i].size()});
        }
        depFileArrays.push_back(std::move(dfs));
        depMods.push_back(YkDepModule{db->name.c_str(), isApi ? 1 : 0, depFileArrays.back().data(), depFileArrays.back().size()});
    }

    YkCompileModuleOptions mopts{};
    mopts.module_name = target.name.c_str();
    mopts.files = targetFiles.data();
    mopts.file_count = targetFiles.size();
    mopts.deps = depMods.empty() ? nullptr : depMods.data();
    mopts.dep_count = depMods.size();
    mopts.mode = mode;
    mopts.arch = arch;

    auto passes = plugins.passes;
    if (testRegistry && &target == &topoBundles.back() && target.name != "std")
        passes.push_back(yk::cli::discovery(*testRegistry));
    std::vector<const YkCompileResult*> deps;
    for (auto& dep : depMods) {
        auto it = plugins.modules.find(dep.module_name);
        deps.push_back(it == plugins.modules.end() ? nullptr : it->second.get());
    }
    YkCompileResult* res = yk_compile_linked(&mopts, passes.data(), passes.size(), deps.data());
    if (res == nullptr) {
        std::cerr << "error: out of memory compiling module '" << target.name << "'\n";
        return false;
    }
    printDiagnostics(res);
    if (yk_compile_succeeded(res) == 0) {
        yk_compile_result_destroy(res);
        return false;
    }
    size_t outSize = 0;
    const uint8_t* outData = yk_compile_output_bytes(res, &outSize);
    outBytes.assign(outData, outData + outSize);
    if (!plugins.passes.empty())
        plugins.modules[target.name] = std::shared_ptr<YkCompileResult>(res, yk_compile_result_destroy);
    else
        yk_compile_result_destroy(res);
    return true;
}

struct RunSequenceArgs {
    std::vector<std::filesystem::path> moduleFiles;
    std::vector<std::vector<uint8_t>> moduleByteBlobs;
    std::vector<std::filesystem::path> searchDirs;
    bool useFiles = true;
    int exitCode = EXIT_USAGE_OR_IO;
};

int runModuleSequenceInSpace(const RunSequenceArgs& args) {
    yk_vm_install();
    YkSpace* space = yk_space_create();
    if (space == nullptr) {
        std::cerr << "error: failed to create runtime space\n";
        return EXIT_USAGE_OR_IO;
    }
    yk_space_register_std_natives(space);
    yk_space_set_external_enabled(space, 1);
    for (const auto& dir : args.searchDirs) {
        if (!dir.empty()) {
            yk_space_add_external_search_dir(space, pathToUtf8(dir).c_str());
        }
    }

    char entryName[256] = {0};
    if (args.useFiles) {
        for (size_t i = 0; i < args.moduleFiles.size(); ++i) {
            char loadedName[256] = {0};
            std::string pathUtf8 = pathToUtf8(args.moduleFiles[i]);
            YkStatus st = yk_space_load_module_file(space, pathUtf8.c_str(), loadedName, sizeof(loadedName));
            if (st != YK_OK) {
                if (st == YK_ERR_PANIC) {
                    yk_space_destroy(space);
                    return EXIT_PANIC;
                }
                std::cerr << "error: " << yk_space_last_error(space) << "\n";
                yk_space_destroy(space);
                return EXIT_USAGE_OR_IO;
            }
            if (i + 1 == args.moduleFiles.size()) {
                snprintf(entryName, sizeof(entryName), "%s", loadedName);
            }
        }
    } else {
        for (size_t i = 0; i < args.moduleByteBlobs.size(); ++i) {
            char loadedName[256] = {0};
            const auto& blob = args.moduleByteBlobs[i];
            YkStatus st = yk_space_load_module(space, blob.data(), blob.size(), loadedName, sizeof(loadedName));
            if (st != YK_OK) {
                if (st == YK_ERR_PANIC) {
                    yk_space_destroy(space);
                    return EXIT_PANIC;
                }
                std::cerr << "error: " << yk_space_last_error(space) << "\n";
                yk_space_destroy(space);
                return EXIT_USAGE_OR_IO;
            }
            if (i + 1 == args.moduleByteBlobs.size()) {
                snprintf(entryName, sizeof(entryName), "%s", loadedName);
            }
        }
    }

    if (testRegistry) {
        size_t passed = 0;
        auto mode = args.useFiles ? "AOT" : "VM";
        for (auto& entry : *testRegistry) {
            uint64_t result = 0;
            auto status = yk_space_call(space, entryName, entry.symbol.c_str(), nullptr, &result);
            if (status == YK_OK)
                ++passed;
            std::cout << (status == YK_OK ? "[PASS] " : "[FAIL] ") << mode << " " << entry.name << "\n";
            if (status != YK_OK && status != YK_ERR_PANIC)
                std::cerr << "error: " << yk_space_last_error(space) << "\n";
        }
        std::cout << mode << " " << passed << "/" << testRegistry->size() << " passed\n";
        yk_space_destroy(space);
        return passed == testRegistry->size() ? 0 : 1;
    }
    int32_t exitCode = 0;
    YkStatus runStatus = yk_space_call_main(space, entryName, &exitCode);
    if (runStatus == YK_ERR_PANIC) {
        yk_space_destroy(space);
        return EXIT_PANIC;
    }
    if (runStatus != YK_OK) {
        std::cerr << "error: " << yk_space_last_error(space) << "\n";
        yk_space_destroy(space);
        return EXIT_USAGE_OR_IO;
    }
    yk_space_destroy(space);
    return static_cast<int>(exitCode);
}

DWORD WINAPI runSeqWorkerProc(LPVOID param) {
    auto* args = static_cast<RunSequenceArgs*>(param);
    args->exitCode = runModuleSequenceInSpace(*args);
    return 0;
}

int runSeqOnWorkerThread(RunSequenceArgs& args) {
    HANDLE thread = CreateThread(nullptr, CLI_WORKER_STACK_BYTES, runSeqWorkerProc, &args, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (thread == nullptr) {
        runSeqWorkerProc(&args);
        return args.exitCode;
    }
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    return args.exitCode;
}

bool isManifestTarget(const std::filesystem::path& p) {
    std::error_code ec;
    if (std::filesystem::is_directory(p, ec)) {
        return true;
    }
    return p.filename() == "yaniko.module.yaml";
}

std::filesystem::path resolveTargetStartDir(const std::filesystem::path& targetPath) {
    std::error_code ec;
    std::filesystem::path absPath = std::filesystem::absolute(targetPath, ec);
    if (ec) {
        absPath = targetPath;
    }
    if (std::filesystem::is_directory(absPath, ec)) {
        return absPath;
    }
    if (absPath.has_parent_path()) {
        return absPath.parent_path();
    }
    return std::filesystem::current_path(ec);
}

bool loadTopoBundles(const std::filesystem::path& targetPath, const SdkPaths& sdk, std::vector<ModuleSourceBundle>& outBundles, std::string& err) {
    outBundles.clear();
    std::vector<yk::LoadedModuleNode> nodes;
    std::string stdDirStr = sdk.stdDir.empty() ? "" : pathToUtf8(sdk.stdDir);
    if (!yk::loadModuleGraph(pathToUtf8(targetPath), stdDirStr, nodes, err)) {
        return false;
    }
    outBundles.reserve(nodes.size());
    for (const auto& n : nodes) {
        ModuleSourceBundle b;
        b.name = n.manifest.name;
        b.directDeps = n.directDeps;
        b.externalDirs = n.manifest.externalDirs;
        b.manifestDir = n.manifest.manifestDir;
        b.filePaths = n.sourceFiles;
        b.fileContents.reserve(n.sourceFiles.size());
        for (const auto& fp : n.sourceFiles) {
            std::string content;
            if (!readFileBytes(utf8ToPath(fp), content, err)) {
                return false;
            }
            b.fileContents.push_back(std::move(content));
        }
        outBundles.push_back(std::move(b));
    }
    return true;
}

int cmdRun(int argc, wchar_t** argv) {
    bool isAot = false;
    std::filesystem::path cliLlvmDir;
    std::wstring targetArgW;
    for (int i = 2; i < argc; ++i) {
        std::wstring argW = argv[i];
        std::string arg = wideToUtf8(argW);
        if (arg == "--aot") {
            isAot = true;
        } else if (arg == "--bytecode") {
            isAot = false;
        } else if (arg == "--llvm-dir") {
            if (i + 1 >= argc) {
                printUsage();
                return EXIT_USAGE_OR_IO;
            }
            cliLlvmDir = std::filesystem::path(argv[++i]);
        } else if (arg.rfind("--llvm-dir=", 0) == 0) {
            cliLlvmDir = utf8ToPath(arg.substr(11));
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "error: unknown flag '" << arg << "'\n";
            printUsage();
            return EXIT_USAGE_OR_IO;
        } else if (targetArgW.empty()) {
            targetArgW = std::move(argW);
        } else {
            printUsage();
            return EXIT_USAGE_OR_IO;
        }
    }
    if (targetArgW.empty()) {
        printUsage();
        return EXIT_USAGE_OR_IO;
    }

    SdkPaths sdk;
    std::string err;
    if (!locateSdkPaths(sdk, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

    yk::cli::TargetArch hostArch = hostBinaryArch();
    YkTargetArch ykArch = (hostArch == yk::cli::TargetArch::Arm64) ? YK_ARCH_ARM64 : YK_ARCH_X64;
    std::filesystem::path targetPath(targetArgW);

    ScopeTempDir tmp;
    std::error_code ec;
    auto ensureTmp = [&]() {
        if (tmp.dir.empty()) {
            tmp.dir = std::filesystem::temp_directory_path() / ("yani_run_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
            std::filesystem::create_directories(tmp.dir, ec);
        }
    };

    yk::cli::LlvmToolchain llvmTc;
    std::filesystem::path supportObj;
    bool llvmReady = false;
    auto ensureLlvm = [&]() -> bool {
        if (llvmReady) {
            return true;
        }
        yk::cli::LlvmDiscoveryOptions discOpts;
        discOpts.cliLlvmDir = cliLlvmDir;
        discOpts.targetStartDir = resolveTargetStartDir(targetPath);
        discOpts.exeDir = sdk.binDir;
        if (!yk::cli::discoverLlvmToolchain(hostArch, discOpts, llvmTc, err)) {
            std::cerr << "error: " << err << "\n";
            return false;
        }
        if (!resolveImageSupportObj(sdk, llvmTc, hostArch, supportObj, err)) {
            std::cerr << "error: " << err << "\n";
            return false;
        }
        llvmReady = true;
        return true;
    };

#ifdef NDEBUG
    bool builtDebug = false;
#else
    bool builtDebug = true;
#endif

    // 1. 多模块 yaniko.module.yaml 工程运行
    if (isManifestTarget(targetPath)) {
        std::vector<ModuleSourceBundle> bundles;
        if (!loadTopoBundles(targetPath, sdk, bundles, err)) {
            std::cerr << "error: " << err << "\n";
            return EXIT_COMPILE_FAIL;
        }

        RunSequenceArgs runArgs;
        runArgs.useFiles = isAot;
        for (const auto& b : bundles) {
            if (!b.manifestDir.empty()) {
                runArgs.searchDirs.push_back(utf8ToPath(b.manifestDir));
            }
            for (const auto& ed : b.externalDirs) {
                std::filesystem::path ep = utf8ToPath(ed);
                if (ep.is_relative() && !b.manifestDir.empty()) {
                    ep = utf8ToPath(b.manifestDir) / ep;
                }
                runArgs.searchDirs.push_back(ep);
            }
        }

        std::filesystem::path prebuiltStd = locatePrebuiltStdArtifact(sdk, isAot, hostArch);
        for (const auto& b : bundles) {
            if (b.name == "std" && !prebuiltStd.empty()) {
                if (isAot) {
                    runArgs.moduleFiles.push_back(prebuiltStd);
                } else {
                    std::string sbytes;
                    if (!readFileBytes(prebuiltStd, sbytes, err)) {
                        std::cerr << "error: " << err << "\n";
                        return EXIT_USAGE_OR_IO;
                    }
                    runArgs.moduleByteBlobs.emplace_back(sbytes.begin(), sbytes.end());
                }
                continue;
            }
            std::vector<uint8_t> outBytes;
            if (!compileBundleToOutputBytes(b, bundles, isAot ? YK_COMPILE_C11 : YK_COMPILE_BYTECODE, ykArch, outBytes)) {
                return EXIT_COMPILE_FAIL;
            }
            if (!isAot) {
                runArgs.moduleByteBlobs.push_back(std::move(outBytes));
            } else {
                if (!ensureLlvm()) {
                    return EXIT_USAGE_OR_IO;
                }
                ensureTmp();
                std::filesystem::path cFile = tmp.dir / (b.name + ".c");
                std::filesystem::path yknFile = tmp.dir / (b.name + ".ykn");
                if (!writeFileBytes(cFile, outBytes.data(), outBytes.size(), err)) {
                    std::cerr << "error: " << err << "\n";
                    return EXIT_USAGE_OR_IO;
                }
                if (!yk::cli::compileC11ToYkn(llvmTc, cFile, yknFile, sdk.includeDir, supportObj, builtDebug, err)) {
                    std::cerr << "error: " << err << "\n";
                    return EXIT_COMPILE_FAIL;
                }
                runArgs.moduleFiles.push_back(yknFile);
            }
        }
        return runSeqOnWorkerThread(runArgs);
    }

    // 2. 单文件 .yk 隐式模块运行
    std::string source;
    if (!readFileBytes(targetPath, source, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }
    std::string modName = sanitizeModuleName(targetPath);
    std::string fileStr = pathToUtf8(targetPath);

    YkCompileOptions opts{};
    opts.module_name = modName.c_str();
    opts.file_path = fileStr.c_str();
    opts.source_utf8 = source.data();
    opts.source_len = source.size();
    opts.mode = isAot ? YK_COMPILE_C11 : YK_COMPILE_BYTECODE;
    opts.arch = ykArch;

    YkCompileResult* res = compileSingle(opts);
    if (res == nullptr) {
        std::cerr << "error: out of memory\n";
        return EXIT_COMPILE_FAIL;
    }
    printDiagnostics(res);
    if (yk_compile_succeeded(res) == 0) {
        yk_compile_result_destroy(res);
        return EXIT_COMPILE_FAIL;
    }
    size_t outSize = 0;
    const uint8_t* outData = yk_compile_output_bytes(res, &outSize);
    std::vector<uint8_t> modBytes(outData, outData + outSize);
    yk_compile_result_destroy(res);

    RunSequenceArgs runArgs;
    runArgs.useFiles = isAot;
    std::filesystem::path absSrc = std::filesystem::absolute(targetPath, ec);
    if (!ec && absSrc.has_parent_path()) {
        runArgs.searchDirs.push_back(absSrc.parent_path());
    }

    // 先装入同形态 std（优先 SDK 预编译产物，未找到时现场编一份）
    std::filesystem::path prebuiltStd = locatePrebuiltStdArtifact(sdk, isAot, hostArch);
    if (!prebuiltStd.empty()) {
        if (isAot) {
            runArgs.moduleFiles.push_back(prebuiltStd);
        } else {
            std::string sbytes;
            if (!readFileBytes(prebuiltStd, sbytes, err)) {
                std::cerr << "error: " << err << "\n";
                return EXIT_USAGE_OR_IO;
            }
            runArgs.moduleByteBlobs.emplace_back(sbytes.begin(), sbytes.end());
        }
    } else if (!sdk.stdDir.empty()) {
        std::vector<ModuleSourceBundle> stdBundles;
        if (!loadTopoBundles(sdk.stdDir, sdk, stdBundles, err) || stdBundles.empty()) {
            std::cerr << "error: failed to load std module: " << err << "\n";
            return EXIT_COMPILE_FAIL;
        }
        std::vector<uint8_t> stdOut;
        if (!compileBundleToOutputBytes(stdBundles.back(), stdBundles, isAot ? YK_COMPILE_C11 : YK_COMPILE_BYTECODE, ykArch, stdOut)) {
            return EXIT_COMPILE_FAIL;
        }
        if (!isAot) {
            runArgs.moduleByteBlobs.push_back(std::move(stdOut));
        } else {
            if (!ensureLlvm()) {
                return EXIT_USAGE_OR_IO;
            }
            ensureTmp();
            std::filesystem::path scFile = tmp.dir / "std.c";
            std::filesystem::path syknFile = tmp.dir / "std.ykn";
            if (!writeFileBytes(scFile, stdOut.data(), stdOut.size(), err)) {
                std::cerr << "error: " << err << "\n";
                return EXIT_USAGE_OR_IO;
            }
            if (!yk::cli::compileC11ToYkn(llvmTc, scFile, syknFile, sdk.includeDir, supportObj, builtDebug, err)) {
                std::cerr << "error: " << err << "\n";
                return EXIT_COMPILE_FAIL;
            }
            runArgs.moduleFiles.push_back(syknFile);
        }
    }

    if (!isAot) {
        runArgs.moduleByteBlobs.push_back(std::move(modBytes));
    } else {
        if (!ensureLlvm()) {
            return EXIT_USAGE_OR_IO;
        }
        ensureTmp();
        std::filesystem::path cFile = tmp.dir / (modName + ".c");
        std::filesystem::path yknFile = tmp.dir / (modName + ".ykn");
        if (!writeFileBytes(cFile, modBytes.data(), modBytes.size(), err)) {
            std::cerr << "error: " << err << "\n";
            return EXIT_USAGE_OR_IO;
        }
        if (!yk::cli::compileC11ToYkn(llvmTc, cFile, yknFile, sdk.includeDir, supportObj, builtDebug, err)) {
            std::cerr << "error: " << err << "\n";
            return EXIT_COMPILE_FAIL;
        }
        runArgs.moduleFiles.push_back(yknFile);
    }

    return runSeqOnWorkerThread(runArgs);
}

int cmdBuild(int argc, wchar_t** argv) {
    int explicitMode = -1; // -1=auto, 0=bytecode, 1=aot
    yk::cli::TargetArch arch = hostBinaryArch();
    bool hasExplicitOut = false;
    std::filesystem::path outArg;
    std::filesystem::path cliLlvmDir;
    std::wstring targetArgW;

    for (int i = 2; i < argc; ++i) {
        std::wstring argW = argv[i];
        std::string arg = wideToUtf8(argW);
        if (arg == "--aot") {
            explicitMode = 1;
        } else if (arg == "--bytecode") {
            explicitMode = 0;
        } else if (arg == "--target" || arg == "--arch") {
            if (i + 1 >= argc) {
                printUsage();
                return EXIT_USAGE_OR_IO;
            }
            std::string val = wideToUtf8(argv[++i]);
            if (val == "x64") {
                arch = yk::cli::TargetArch::X64;
            } else if (val == "arm64") {
                arch = yk::cli::TargetArch::Arm64;
            } else {
                std::cerr << "error: unsupported target '" << val << "' (expected x64 or arm64)\n";
                return EXIT_USAGE_OR_IO;
            }
        } else if (arg == "--llvm-dir") {
            if (i + 1 >= argc) {
                printUsage();
                return EXIT_USAGE_OR_IO;
            }
            cliLlvmDir = std::filesystem::path(argv[++i]);
        } else if (arg.rfind("--llvm-dir=", 0) == 0) {
            cliLlvmDir = utf8ToPath(arg.substr(11));
        } else if (arg == "--out" || arg == "-o") {
            if (i + 1 >= argc) {
                printUsage();
                return EXIT_USAGE_OR_IO;
            }
            outArg = std::filesystem::path(argv[++i]);
            hasExplicitOut = true;
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "error: unknown flag '" << arg << "'\n";
            printUsage();
            return EXIT_USAGE_OR_IO;
        } else if (targetArgW.empty()) {
            targetArgW = std::move(argW);
        } else {
            printUsage();
            return EXIT_USAGE_OR_IO;
        }
    }

    if (targetArgW.empty()) {
        printUsage();
        return EXIT_USAGE_OR_IO;
    }

    std::filesystem::path targetPath(targetArgW);
    bool isProject = isManifestTarget(targetPath);
    bool isAot = (explicitMode >= 0) ? (explicitMode == 1) : isProject;
    YkTargetArch ykArch = (arch == yk::cli::TargetArch::Arm64) ? YK_ARCH_ARM64 : YK_ARCH_X64;

    SdkPaths sdk;
    std::string err;
    if (!locateSdkPaths(sdk, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

#ifdef NDEBUG
    bool builtDebug = false;
#else
    bool builtDebug = true;
#endif

    if (isProject) {
        std::vector<ModuleSourceBundle> bundles;
        if (!loadTopoBundles(targetPath, sdk, bundles, err)) {
            std::cerr << "error: " << err << "\n";
            return EXIT_COMPILE_FAIL;
        }
        bool buildingStdSelf = (!bundles.empty() && bundles.back().name == "std");
        std::filesystem::path outDir = hasExplicitOut ? outArg : (utf8ToPath(bundles.back().manifestDir) / "build");
        bool exactOutputFile = buildingStdSelf && hasExplicitOut && (outArg.extension() == ".ykb" || outArg.extension() == ".ykn");

        yk::cli::LlvmToolchain llvmTc;
        std::filesystem::path supportObj;
        if (isAot) {
            yk::cli::LlvmDiscoveryOptions discOpts;
            discOpts.cliLlvmDir = cliLlvmDir;
            discOpts.targetStartDir = resolveTargetStartDir(targetPath);
            discOpts.exeDir = sdk.binDir;
            if (!yk::cli::discoverLlvmToolchain(arch, discOpts, llvmTc, err)) {
                std::cerr << "error: " << err << "\n";
                return EXIT_USAGE_OR_IO;
            }
            if (!resolveImageSupportObj(sdk, llvmTc, arch, supportObj, err)) {
                std::cerr << "error: " << err << "\n";
                return EXIT_USAGE_OR_IO;
            }
        }

        for (const auto& b : bundles) {
            if (b.name == "std" && !buildingStdSelf) {
                continue;
            }
            std::vector<uint8_t> bytes;
            if (!compileBundleToOutputBytes(b, bundles, isAot ? YK_COMPILE_C11 : YK_COMPILE_BYTECODE, ykArch, bytes)) {
                return EXIT_COMPILE_FAIL;
            }
            if (!isAot) {
                std::filesystem::path ykbPath = exactOutputFile ? outArg : (outDir / (b.name + ".ykb"));
                if (!writeFileBytes(ykbPath, bytes.data(), bytes.size(), err)) {
                    std::cerr << "error: " << err << "\n";
                    return EXIT_USAGE_OR_IO;
                }
                std::cout << "Built " << pathToUtf8(ykbPath) << "\n";
            } else {
                std::filesystem::path yknPath = exactOutputFile ? outArg : (outDir / (b.name + ".ykn"));
                std::filesystem::path cPath = yknPath;
                cPath.replace_extension(".c");
                if (!writeFileBytes(cPath, bytes.data(), bytes.size(), err)) {
                    std::cerr << "error: " << err << "\n";
                    return EXIT_USAGE_OR_IO;
                }
                if (!yk::cli::compileC11ToYkn(llvmTc, cPath, yknPath, sdk.includeDir, supportObj, builtDebug, err)) {
                    std::cerr << "error: " << err << "\n";
                    return EXIT_COMPILE_FAIL;
                }
                std::cout << "Built " << pathToUtf8(yknPath) << "\n";
            }
        }
        return 0;
    }

    // 单文件 .yk 构建
    std::filesystem::path outDir = hasExplicitOut ? outArg : std::filesystem::current_path();
    std::string source;
    if (!readFileBytes(targetPath, source, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

    std::string modName = sanitizeModuleName(targetPath);
    std::string fileStr = pathToUtf8(targetPath);

    YkCompileOptions opts{};
    opts.module_name = modName.c_str();
    opts.file_path = fileStr.c_str();
    opts.source_utf8 = source.data();
    opts.source_len = source.size();
    opts.mode = isAot ? YK_COMPILE_C11 : YK_COMPILE_BYTECODE;
    opts.arch = ykArch;

    YkCompileResult* res = compileSingle(opts);
    if (res == nullptr) {
        std::cerr << "error: out of memory\n";
        return EXIT_COMPILE_FAIL;
    }
    printDiagnostics(res);
    if (yk_compile_succeeded(res) == 0) {
        yk_compile_result_destroy(res);
        return EXIT_COMPILE_FAIL;
    }

    size_t outSize = 0;
    const uint8_t* outData = yk_compile_output_bytes(res, &outSize);
    std::vector<uint8_t> bytes(outData, outData + outSize);
    yk_compile_result_destroy(res);

    std::wstring baseStem = targetPath.stem().wstring();
    if (!isAot) {
        std::filesystem::path ykbPath = outDir / (baseStem + L".ykb");
        if (!writeFileBytes(ykbPath, bytes.data(), bytes.size(), err)) {
            std::cerr << "error: " << err << "\n";
            return EXIT_USAGE_OR_IO;
        }
        std::cout << "Built " << pathToUtf8(ykbPath) << "\n";
        return 0;
    }

    yk::cli::LlvmToolchain llvmTc;
    yk::cli::LlvmDiscoveryOptions discOpts;
    discOpts.cliLlvmDir = cliLlvmDir;
    discOpts.targetStartDir = resolveTargetStartDir(targetPath);
    discOpts.exeDir = sdk.binDir;
    if (!yk::cli::discoverLlvmToolchain(arch, discOpts, llvmTc, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

    std::filesystem::path supportObj;
    if (!resolveImageSupportObj(sdk, llvmTc, arch, supportObj, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

    std::filesystem::path cPath = outDir / (baseStem + L".c");
    std::filesystem::path yknPath = outDir / (baseStem + L".ykn");
    if (!writeFileBytes(cPath, bytes.data(), bytes.size(), err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

    if (!yk::cli::compileC11ToYkn(llvmTc, cPath, yknPath, sdk.includeDir, supportObj, builtDebug, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_COMPILE_FAIL;
    }

    std::cout << "Built " << pathToUtf8(cPath) << " and " << pathToUtf8(yknPath) << "\n";
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
#if defined(_MSC_VER) && defined(_DEBUG)
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
    int kept = 1;
    for (int i = 1; i < argc; ++i) {
        std::wstring arg(argv[i]);
        if (arg.starts_with(L"--plugin=")) {
            if (!plugins.load(arg.substr(9)))
                return EXIT_COMPILE_FAIL;
        } else
            argv[kept++] = argv[i];
    }
    argc = kept;
    argv[argc] = nullptr;
    if (argc < 2) {
        printUsage();
        return EXIT_USAGE_OR_IO;
    }

    std::string cmd = wideToUtf8(argv[1]);
    if (cmd == "--help" || cmd == "-h") {
        printUsage();
        return 0;
    }
    if (cmd == "test") {
        yk::cli::Registry registry;
        testRegistry = &registry;
        int result = 0;
        std::vector<wchar_t*> arguments(argv, argv + argc);
        for (std::wstring mode : {L"--bytecode", L"--aot"}) {
            registry.clear();
            arguments.resize(argc);
            arguments.push_back(mode.data());
            int status = cmdRun(argc + 1, arguments.data());
            if (status > 1) {
                result = status;
                break;
            }
            result |= status;
        }
        testRegistry = nullptr;
        return result;
    }
    if (cmd == "run") {
        return cmdRun(argc, argv);
    }
    if (cmd == "build") {
        return cmdBuild(argc, argv);
    }

    std::cerr << "error: unknown command '" << cmd << "'\n";
    printUsage();
    return EXIT_USAGE_OR_IO;
}
