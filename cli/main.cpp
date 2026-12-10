#include "msvc_toolchain.hpp"
#include "yaniko/compiler.h"
#include "yaniko/runtime.h"

#include <windows.h>

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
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
    std::filesystem::path imageSupportSrc;
    std::filesystem::path cacheDir;
};

bool locateSdkPaths(SdkPaths& out, std::string& err) {
    std::filesystem::path exeDir = getExecutableDir();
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

bool resolveImageSupportObj(const SdkPaths& sdk, const yk::cli::MsvcEnv& msvcEnv, yk::cli::TargetArch arch, std::filesystem::path& outObj, std::string& err) {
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
        if (!yk::cli::compileImageSupportObj(msvcEnv, sdk.imageSupportSrc, cachedObj, sdk.includeDir, err)) {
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

void printUsage() {
    std::cerr << "Usage:\n"
              << "  yani run [--aot] <file.yk>\n"
              << "  yani build <file.yk> [--aot] [--target x64|arm64] [--out <dir>]\n";
}

void configureRunSpace(YkSpace* space, const std::filesystem::path& sourceFilePath) {
    yk_space_register_std_natives(space);
    yk_space_set_external_enabled(space, 1);
    std::error_code ec;
    std::filesystem::path absPath = std::filesystem::absolute(sourceFilePath, ec);
    if (!ec && absPath.has_parent_path()) {
        yk_space_add_external_search_dir(space, pathToUtf8(absPath.parent_path()).c_str());
    }
}

int runLoadedModuleBytesInSpace(const std::vector<uint8_t>& moduleBytes, const std::filesystem::path& sourceFilePath) {
    yk_vm_install();
    YkSpace* space = yk_space_create();
    if (space == nullptr) {
        std::cerr << "error: failed to create runtime space\n";
        return EXIT_USAGE_OR_IO;
    }
    configureRunSpace(space, sourceFilePath);

    char loadedName[256] = {0};
    YkStatus loadStatus = yk_space_load_module(space, moduleBytes.data(), moduleBytes.size(), loadedName, sizeof(loadedName));
    if (loadStatus != YK_OK) {
        if (loadStatus == YK_ERR_PANIC) {
            yk_space_destroy(space);
            return EXIT_PANIC;
        }
        std::cerr << "error: " << yk_space_last_error(space) << "\n";
        yk_space_destroy(space);
        return EXIT_USAGE_OR_IO;
    }

    int32_t exitCode = 0;
    YkStatus runStatus = yk_space_call_main(space, loadedName, &exitCode);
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

int runLoadedModuleFileInSpace(const std::filesystem::path& moduleFilePath, const std::filesystem::path& sourceFilePath) {
    yk_vm_install();
    YkSpace* space = yk_space_create();
    if (space == nullptr) {
        std::cerr << "error: failed to create runtime space\n";
        return EXIT_USAGE_OR_IO;
    }
    configureRunSpace(space, sourceFilePath);

    char loadedName[256] = {0};
    std::string yknUtf8 = pathToUtf8(moduleFilePath);
    YkStatus loadStatus = yk_space_load_module_file(space, yknUtf8.c_str(), loadedName, sizeof(loadedName));
    if (loadStatus != YK_OK) {
        if (loadStatus == YK_ERR_PANIC) {
            yk_space_destroy(space);
            return EXIT_PANIC;
        }
        std::cerr << "error: " << yk_space_last_error(space) << "\n";
        yk_space_destroy(space);
        return EXIT_USAGE_OR_IO;
    }

    int32_t exitCode = 0;
    YkStatus runStatus = yk_space_call_main(space, loadedName, &exitCode);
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

struct RunWorkerArgs {
    const std::vector<uint8_t>* bytes = nullptr;
    const std::filesystem::path* moduleFile = nullptr;
    const std::filesystem::path* sourceFile = nullptr;
    int exitCode = EXIT_USAGE_OR_IO;
};

DWORD WINAPI runWorkerProc(LPVOID param) {
    auto* args = static_cast<RunWorkerArgs*>(param);
    if (args->bytes != nullptr) {
        args->exitCode = runLoadedModuleBytesInSpace(*args->bytes, *args->sourceFile);
    } else {
        args->exitCode = runLoadedModuleFileInSpace(*args->moduleFile, *args->sourceFile);
    }
    return 0;
}

int runOnWorkerThread(RunWorkerArgs& workerArgs) {
    HANDLE thread = CreateThread(nullptr, CLI_WORKER_STACK_BYTES, runWorkerProc, &workerArgs, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (thread == nullptr) {
        runWorkerProc(&workerArgs);
        return workerArgs.exitCode;
    }
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    return workerArgs.exitCode;
}

int cmdRunVm(const std::filesystem::path& filePath, const std::string& source) {
    std::string modName = sanitizeModuleName(filePath);
    std::string fileStr = pathToUtf8(filePath);

    YkCompileOptions opts{};
    opts.module_name = modName.c_str();
    opts.file_path = fileStr.c_str();
    opts.source_utf8 = source.data();
    opts.source_len = source.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = (hostBinaryArch() == yk::cli::TargetArch::Arm64) ? YK_ARCH_ARM64 : YK_ARCH_X64;

    YkCompileResult* res = yk_compile(&opts);
    if (res == nullptr) {
        std::cerr << "error: out of memory\n";
        return EXIT_COMPILE_FAIL;
    }
    printDiagnostics(res);
    if (yk_compile_succeeded(res) == 0) {
        yk_compile_result_destroy(res);
        return EXIT_COMPILE_FAIL;
    }

    size_t bcSize = 0;
    const uint8_t* bcData = yk_compile_output_bytes(res, &bcSize);
    std::vector<uint8_t> bytecode(bcData, bcData + bcSize);
    yk_compile_result_destroy(res);

    RunWorkerArgs workerArgs{};
    workerArgs.bytes = &bytecode;
    workerArgs.sourceFile = &filePath;
    return runOnWorkerThread(workerArgs);
}

int cmdRunAot(const std::filesystem::path& filePath, const std::string& source) {
    yk::cli::TargetArch targetArch = hostBinaryArch();
    std::string modName = sanitizeModuleName(filePath);
    std::string fileStr = pathToUtf8(filePath);

    YkCompileOptions opts{};
    opts.module_name = modName.c_str();
    opts.file_path = fileStr.c_str();
    opts.source_utf8 = source.data();
    opts.source_len = source.size();
    opts.mode = YK_COMPILE_C11;
    opts.arch = (targetArch == yk::cli::TargetArch::Arm64) ? YK_ARCH_ARM64 : YK_ARCH_X64;

    YkCompileResult* res = yk_compile(&opts);
    if (res == nullptr) {
        std::cerr << "error: out of memory\n";
        return EXIT_COMPILE_FAIL;
    }
    printDiagnostics(res);
    if (yk_compile_succeeded(res) == 0) {
        yk_compile_result_destroy(res);
        return EXIT_COMPILE_FAIL;
    }

    size_t cSize = 0;
    const uint8_t* cData = yk_compile_output_bytes(res, &cSize);
    std::string cSource(reinterpret_cast<const char*>(cData), cSize);
    yk_compile_result_destroy(res);

    SdkPaths sdk;
    std::string err;
    if (!locateSdkPaths(sdk, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

    yk::cli::MsvcEnv msvcEnv;
    if (!yk::cli::discoverMsvcEnv(targetArch, sdk.cacheDir, msvcEnv, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

    std::filesystem::path supportObj;
    if (!resolveImageSupportObj(sdk, msvcEnv, targetArch, supportObj, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

    ScopeTempDir tmp;
    tmp.dir = std::filesystem::temp_directory_path() / ("yani_aot_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
    std::error_code ec;
    std::filesystem::create_directories(tmp.dir, ec);

    std::filesystem::path cFile = tmp.dir / (modName + ".c");
    std::filesystem::path yknFile = tmp.dir / (modName + ".ykn");

    if (!writeFileBytes(cFile, cSource.data(), cSource.size(), err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

#ifdef NDEBUG
    bool builtDebug = false;
#else
    bool builtDebug = true;
#endif

    if (!yk::cli::compileC11ToYkn(msvcEnv, cFile, yknFile, sdk.includeDir, supportObj, builtDebug, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_COMPILE_FAIL;
    }

    RunWorkerArgs workerArgs{};
    workerArgs.moduleFile = &yknFile;
    workerArgs.sourceFile = &filePath;
    return runOnWorkerThread(workerArgs);
}

int cmdRun(int argc, wchar_t** argv) {
    bool isAot = false;
    std::wstring fileArgW;
    for (int i = 2; i < argc; ++i) {
        std::wstring argW = argv[i];
        std::string arg = wideToUtf8(argW);
        if (arg == "--aot") {
            isAot = true;
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "error: unknown flag '" << arg << "'\n";
            printUsage();
            return EXIT_USAGE_OR_IO;
        } else if (fileArgW.empty()) {
            fileArgW = std::move(argW);
        } else {
            printUsage();
            return EXIT_USAGE_OR_IO;
        }
    }

    if (fileArgW.empty()) {
        printUsage();
        return EXIT_USAGE_OR_IO;
    }

    std::filesystem::path filePath(fileArgW);
    std::string source;
    std::string ioErr;
    if (!readFileBytes(filePath, source, ioErr)) {
        std::cerr << "error: " << ioErr << "\n";
        return EXIT_USAGE_OR_IO;
    }

    if (isAot) {
        return cmdRunAot(filePath, source);
    }
    return cmdRunVm(filePath, source);
}

int cmdBuild(int argc, wchar_t** argv) {
    bool isAot = false;
    yk::cli::TargetArch arch = hostBinaryArch();
    std::filesystem::path outDir = std::filesystem::current_path();
    std::wstring fileArgW;

    for (int i = 2; i < argc; ++i) {
        std::wstring argW = argv[i];
        std::string arg = wideToUtf8(argW);
        if (arg == "--aot") {
            isAot = true;
        } else if (arg == "--target") {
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
        } else if (arg == "--out") {
            if (i + 1 >= argc) {
                printUsage();
                return EXIT_USAGE_OR_IO;
            }
            outDir = std::filesystem::path(argv[++i]);
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "error: unknown flag '" << arg << "'\n";
            printUsage();
            return EXIT_USAGE_OR_IO;
        } else if (fileArgW.empty()) {
            fileArgW = std::move(argW);
        } else {
            printUsage();
            return EXIT_USAGE_OR_IO;
        }
    }

    if (fileArgW.empty()) {
        printUsage();
        return EXIT_USAGE_OR_IO;
    }

    std::filesystem::path filePath(fileArgW);
    std::string source;
    std::string err;
    if (!readFileBytes(filePath, source, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

    std::string modName = sanitizeModuleName(filePath);
    std::string fileStr = pathToUtf8(filePath);

    YkCompileOptions opts{};
    opts.module_name = modName.c_str();
    opts.file_path = fileStr.c_str();
    opts.source_utf8 = source.data();
    opts.source_len = source.size();
    opts.mode = isAot ? YK_COMPILE_C11 : YK_COMPILE_BYTECODE;
    opts.arch = (arch == yk::cli::TargetArch::Arm64) ? YK_ARCH_ARM64 : YK_ARCH_X64;

    YkCompileResult* res = yk_compile(&opts);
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

    std::wstring baseStem = filePath.stem().wstring();
    if (!isAot) {
        std::filesystem::path ykbPath = outDir / (baseStem + L".ykb");
        if (!writeFileBytes(ykbPath, bytes.data(), bytes.size(), err)) {
            std::cerr << "error: " << err << "\n";
            return EXIT_USAGE_OR_IO;
        }
        std::cout << "Built " << pathToUtf8(ykbPath) << "\n";
        return 0;
    }

    SdkPaths sdk;
    if (!locateSdkPaths(sdk, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

    yk::cli::MsvcEnv msvcEnv;
    if (!yk::cli::discoverMsvcEnv(arch, sdk.cacheDir, msvcEnv, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

    std::filesystem::path supportObj;
    if (!resolveImageSupportObj(sdk, msvcEnv, arch, supportObj, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

    std::filesystem::path cPath = outDir / (baseStem + L".c");
    std::filesystem::path yknPath = outDir / (baseStem + L".ykn");
    if (!writeFileBytes(cPath, bytes.data(), bytes.size(), err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_USAGE_OR_IO;
    }

#ifdef NDEBUG
    bool builtDebug = false;
#else
    bool builtDebug = true;
#endif

    if (!yk::cli::compileC11ToYkn(msvcEnv, cPath, yknPath, sdk.includeDir, supportObj, builtDebug, err)) {
        std::cerr << "error: " << err << "\n";
        return EXIT_COMPILE_FAIL;
    }

    std::cout << "Built " << pathToUtf8(cPath) << " and " << pathToUtf8(yknPath) << "\n";
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    if (argc < 2) {
        printUsage();
        return EXIT_USAGE_OR_IO;
    }

    std::string cmd = wideToUtf8(argv[1]);
    if (cmd == "--help" || cmd == "-h") {
        printUsage();
        return 0;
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
