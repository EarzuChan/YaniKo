#include "yaniko/compiler.h"
#include "yaniko/runtime.h"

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

std::string sanitizeModuleName(const std::filesystem::path& p) {
    std::string stem = p.stem().u8string().empty() ? "main" : std::string(reinterpret_cast<const char*>(p.stem().u8string().data()), p.stem().u8string().size());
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
        err = "cannot open file: " + path.string();
        return false;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    out = ss.str();
    return true;
}

void printUsage() {
    std::cerr << "Usage:\n"
              << "  yani run <file.yk>\n";
}

int cmdRun(const std::string& fileArg) {
    std::filesystem::path filePath(fileArg);
    std::string source;
    std::string ioErr;
    if (!readFileBytes(filePath, source, ioErr)) {
        std::cerr << "error: " << ioErr << "\n";
        return EXIT_USAGE_OR_IO;
    }

    std::string modName = sanitizeModuleName(filePath);
    std::string fileStr = filePath.string();

    YkCompileOptions opts{};
    opts.module_name = modName.c_str();
    opts.file_path = fileStr.c_str();
    opts.source_utf8 = source.data();
    opts.source_len = source.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;

    YkCompileResult* res = yk_compile(&opts);
    if (res == nullptr) {
        std::cerr << "error: out of memory\n";
        return EXIT_COMPILE_FAIL;
    }

    size_t diagCount = yk_compile_diag_count(res);
    for (size_t i = 0; i < diagCount; ++i) {
        const YkDiagnostic* d = yk_compile_diag_at(res, i);
        if (d != nullptr) {
            std::cerr << d->file << ":" << d->line << ":" << d->column << ": " << (d->is_error != 0 ? "error" : "warning") << ": " << d->message << "\n";
        }
    }

    if (yk_compile_succeeded(res) == 0) {
        yk_compile_result_destroy(res);
        return EXIT_COMPILE_FAIL;
    }

    size_t bcSize = 0;
    const uint8_t* bcData = yk_compile_output_bytes(res, &bcSize);
    std::vector<uint8_t> bytecode(bcData, bcData + bcSize);
    yk_compile_result_destroy(res);

    yk_vm_install();
    YkSpace* space = yk_space_create();
    if (space == nullptr) {
        std::cerr << "error: failed to create runtime space\n";
        return EXIT_USAGE_OR_IO;
    }

    char loadedName[256] = {0};
    YkStatus loadStatus = yk_space_load_bytecode(space, bytecode.data(), bytecode.size(), loadedName, sizeof(loadedName));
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
    if (runStatus == YK_ERR_NOT_FOUND) {
        std::cerr << "error: " << yk_space_last_error(space) << "\n";
        yk_space_destroy(space);
        return EXIT_USAGE_OR_IO;
    }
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

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        printUsage();
        return EXIT_USAGE_OR_IO;
    }

    std::string cmd = argv[1];
    if (cmd == "--help" || cmd == "-h") {
        printUsage();
        return 0;
    }

    if (cmd == "run") {
        if (argc != 3) {
            printUsage();
            return EXIT_USAGE_OR_IO;
        }
        return cmdRun(argv[2]);
    }

    std::cerr << "error: unknown command '" << cmd << "'\n";
    printUsage();
    return EXIT_USAGE_OR_IO;
}
