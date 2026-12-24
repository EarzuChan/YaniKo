#pragma once

#include "yaniko/compiler.h"
#include "yaniko/runtime.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

/* 各组以进入前后的计数差报告失败数 */
namespace hosttest {

inline int& failures() {
    static int count = 0;
    return count;
}

} // namespace hosttest

#define HOST_EXPECT(cond, label)                                                                                                                                                                                                               \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            ++hosttest::failures();                                                                                                                                                                                                            \
            std::cerr << "[host] FAIL " << (label) << " (" << __FILE__ << ":" << __LINE__ << "): " << #cond << "\n";                                                                                                                           \
        }                                                                                                                                                                                                                                      \
    } while (false)

#define HOST_REQUIRE(cond)                                                                                                                                                                                                                     \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            std::cerr << "[host] REQUIRE FAILED at " << __FILE__ << ":" << __LINE__ << ": " << #cond << "\n";                                                                                                                                  \
            std::exit(1);                                                                                                                                                                                                                      \
        }                                                                                                                                                                                                                                      \
    } while (false)

namespace hosttest {

inline std::vector<uint8_t> compileVm(const std::string& modName, const std::string& src) {
    std::string filePath = modName + ".yk";
    YkCompileOptions opts{};
    opts.module_name = modName.c_str();
    opts.file_path = filePath.c_str();
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    YkCompileResult* res = yk_compile(&opts);
    HOST_REQUIRE(res != nullptr);
    if (!yk_compile_succeeded(res)) {
        for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
            std::cerr << "compile diag: " << yk_compile_diag_at(res, i)->message << "\n";
        }
        HOST_REQUIRE(false);
    }
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> out(ptr, ptr + sz);
    yk_compile_result_destroy(res);
    return out;
}

/* 以 provider 源码为依赖编译下游字节码模块 */
inline std::vector<uint8_t> compileVmWithDep(const std::string& modName, const std::string& src, const std::string& depName, const std::string& depSrc) {
    std::string filePath = modName + ".yk";
    std::string depPath = depName + ".yk";
    YkSourceFile file{filePath.c_str(), src.data(), src.size()};
    YkSourceFile depFile{depPath.c_str(), depSrc.data(), depSrc.size()};
    YkDepModule dep{depName.c_str(), 1, &depFile, 1};
    YkCompileModuleOptions opts{modName.c_str(), &file, 1, &dep, 1, YK_COMPILE_BYTECODE, YK_ARCH_X64};
    YkCompileResult* res = yk_compile_module(&opts);
    HOST_REQUIRE(res != nullptr);
    if (!yk_compile_succeeded(res)) {
        for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
            std::cerr << "compile diag: " << yk_compile_diag_at(res, i)->message << "\n";
        }
        HOST_REQUIRE(false);
    }
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> out(ptr, ptr + sz);
    yk_compile_result_destroy(res);
    return out;
}

inline void writeLf(const std::filesystem::path& p, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    HOST_REQUIRE(static_cast<bool>(ofs));
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

inline std::vector<uint8_t> readBytes(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    HOST_REQUIRE(static_cast<bool>(ifs));
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

inline void runYani(const std::string& args) {
    std::string cmd = "\"" + std::string(YK_YANI_EXE_PATH) + "\" " + args;
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    HOST_REQUIRE(CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi) != 0);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    HOST_REQUIRE(exitCode == 0);
}

/* 在临时目录为单文件模块生成 .ykb 与 .ykn，返回两者路径 */
struct BuiltModule {
    std::filesystem::path ykb;
    std::filesystem::path ykn;
};

inline BuiltModule buildModuleFiles(const std::string& tag, const std::string& modName, const std::string& src) {
    std::filesystem::path root = std::filesystem::path(YK_STD_YKB_PATH).parent_path() / "host__runs" / (tag + "_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::path modDir = root / modName;
    writeLf(modDir / "yaniko.module.yaml", "name: " + modName + "\n");
    writeLf(modDir / "src" / (modName + ".yk"), src);
    std::filesystem::path outVm = root / "out_vm";
    std::filesystem::path outAot = root / "out_aot";
    std::filesystem::create_directories(outVm, ec);
    std::filesystem::create_directories(outAot, ec);
    runYani("build --bytecode \"" + modDir.string() + "\" --out \"" + outVm.string() + "\"");
    runYani("build --aot \"" + modDir.string() + "\" --out \"" + outAot.string() + "\"");
    BuiltModule bm;
    bm.ykb = outVm / (modName + ".ykb");
    bm.ykn = outAot / (modName + ".ykn");
    HOST_REQUIRE(std::filesystem::exists(bm.ykb) && std::filesystem::exists(bm.ykn));
    return bm;
}

inline YkSpace* newVmSpace() {
    YkSpace* sp = yk_space_create();
    HOST_REQUIRE(sp != nullptr);
    HOST_REQUIRE(yk_space_register_std_natives(sp) == YK_OK);
    HOST_REQUIRE(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u) == YK_OK);
    return sp;
}

inline YkSpace* newAotSpace() {
    YkSpace* sp = yk_space_create();
    HOST_REQUIRE(sp != nullptr);
    HOST_REQUIRE(yk_space_register_std_natives(sp) == YK_OK);
    HOST_REQUIRE(yk_space_load_module_file(sp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
    return sp;
}

inline int32_t callInt(YkSpace* sp, const char* mod, const char* fn, YkStatus* outSt = nullptr) {
    const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    int32_t v = -1;
    YkStatus st = yk_space_call(sp, mod, fn, &sig, nullptr, &v);
    if (outSt != nullptr) {
        *outSt = st;
    }
    return (st == YK_OK) ? v : -1000 - static_cast<int32_t>(st);
}

inline YkStatus loadVm(YkSpace* sp, const std::string& mod, const std::string& src) {
    auto bc = compileVm(mod, src);
    return yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u);
}

inline YkStatus hotReplace(YkSpace* sp, const std::string& mod, const std::string& src) {
    auto bc = compileVm(mod, src);
    return yk_space_hot_replace_module(sp, bc.data(), bc.size());
}

inline std::string lastError(const YkSpace* sp) {
    const char* e = yk_space_last_error(sp);
    return e != nullptr ? std::string(e) : std::string();
}

} // namespace hosttest
