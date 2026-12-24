#pragma once

#include "yaniko/compiler.h"
#include "yk_std_sources.hpp"

#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace yk::test {

struct FixtureFile {
    std::string path;
    std::string source;
};

struct FixtureModule {
    std::string name;
    std::vector<FixtureFile> files;
    std::vector<FixtureModule> deps;
};

inline YkTargetArch hostTargetArch() {
#if defined(__aarch64__) || defined(_M_ARM64)
    return YK_ARCH_ARM64;
#else
    return YK_ARCH_X64;
#endif
}

struct CompiledFixture {
    std::vector<uint8_t> bytes;
    std::string descSymbol;
};

inline CompiledFixture compileFixture(const FixtureModule& unit, YkCompileMode mode) {
    std::vector<YkSourceFile> files;
    for (const auto& f : unit.files) {
        files.push_back({f.path.c_str(), f.source.data(), f.source.size()});
    }
    std::vector<std::vector<YkSourceFile>> depFiles;
    for (const auto& d : unit.deps) {
        auto& list = depFiles.emplace_back();
        for (const auto& f : d.files) {
            list.push_back({f.path.c_str(), f.source.data(), f.source.size()});
        }
    }
    std::vector<YkDepModule> deps;
    for (size_t i = 0; i < unit.deps.size(); ++i) {
        deps.push_back({unit.deps[i].name.c_str(), 1, depFiles[i].data(), depFiles[i].size()});
    }
    YkCompileModuleOptions opts{unit.name.c_str(), files.data(), files.size(), deps.data(), deps.size(), mode, hostTargetArch()};
    std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile_module(&opts), yk_compile_result_destroy);
    if (!res || yk_compile_succeeded(res.get()) != 1) {
        std::string msg = "failed to compile module '" + unit.name + "'";
        for (size_t i = 0; res && i < yk_compile_diag_count(res.get()); ++i) {
            const YkDiagnostic* d = yk_compile_diag_at(res.get(), i);
            msg += "\n  " + std::string(d->file) + ":" + std::to_string(d->line) + ": " + d->message;
        }
        throw std::runtime_error(msg);
    }
    size_t size = 0;
    const uint8_t* data = yk_compile_output_bytes(res.get(), &size);
    const char* symbol = yk_compile_module_symbol(res.get());
    return {{data, data + size}, symbol != nullptr ? symbol : ""};
}

inline FixtureModule stdModule() {
    FixtureModule unit{"std", {}, {}};
    for (const auto& f : builtinStdSourceFiles()) {
        unit.files.push_back({f.filePath, std::string(f.sourceUtf8, f.sourceLen)});
    }
    return unit;
}

inline std::string readFixture(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        throw std::runtime_error("cannot read fixture '" + path + "'");
    }
    return {std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()};
}

// 按依赖次序返回：标准库、原语、中间层、场景、性能对照
inline std::vector<FixtureModule> loadFixtureModules(const std::string& dir) {
    FixtureModule prims{"coro_prims", {{"prims.yk", readFixture(dir + "/prims.yk")}}, {}};
    FixtureModule relay{"coro_relay", {{"relay.yk", readFixture(dir + "/relay.yk")}}, {prims}};
    FixtureModule flow{"coro_flow", {{"flow.yk", readFixture(dir + "/flow.yk")}}, {prims, relay}};
    FixtureModule bench{"coro_bench", {{"bench.yk", readFixture(dir + "/bench.yk")}}, {prims}};
    return {stdModule(), prims, relay, flow, bench};
}

} // namespace yk::test
