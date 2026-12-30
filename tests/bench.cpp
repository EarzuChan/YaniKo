#include <algorithm>
#include "backend/bytecode_emitter.hpp"
#include "backend/c11_emitter.hpp"
#include "frontend/hir_inliner.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "frontend/typechecker.hpp"
#include "lowering/lowering.hpp"
#include "yk_std_sources.hpp"
#include "yaniko/compiler.h"
#include "yaniko/aot.h"
#include "core/space_internal.h"
#include <windows.h>
#include <psapi.h>
#include <chrono>
#include <iostream>
#include <fstream>
#include <array>

namespace {
using Clock = std::chrono::steady_clock;
double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}
void require(bool ok, const char* why) {
    if (!ok) {
        std::cerr << why << "\n";
        std::exit(1);
    }
}
void compileBench(const std::string& src, int rep, bool exports = false, int scale = 0) {
    using namespace yk;
    auto t = Clock::now();
    DiagnosticEngine diag("Bench.yk");
    std::vector<AstModule> files;
    files.reserve(builtinStdSourceFiles().size() + 1);
    std::vector<ModuleFileInput> inputs;
    auto parse = [&](std::string code, const char* file, bool dep) {
        Lexer lexer(std::move(code), diag);
        Parser parser(lexer.tokenize(), diag, dep);
        files.push_back(parser.parseModule());
        inputs.push_back({dep ? "std" : "bench", file, dep, true, &files.back()});
    };
    for (auto& f : builtinStdSourceFiles())
        parse(std::string(f.sourceUtf8, f.sourceLen), f.filePath, true);
    double stdTime = elapsed(t);
    parse(src, "Bench.yk", false);
    double parseTime = elapsed(t);
    t = Clock::now();
    TypeChecker tc("bench", "Bench.yk", diag);
    HirTimings timings;
    auto hir = tc.checkFiles(inputs, {}, &timings);
    double inlineTime = timings.inlineMs;
    double checkTime = elapsed(t) - inlineTime;
    if (diag.hasErrors())
        require(false, diag.items().front().message.c_str());
    t = Clock::now();
    Lowering lowering;
    auto lir = lowering.lower(hir);
    double lowerTime = elapsed(t);
    t = Clock::now();
    auto bytes = emitBytecode(lir, diag);
    double bc = elapsed(t);
    require(!diag.hasErrors() && !bytes.empty(), "bytecode failed");
    t = Clock::now();
    auto c = emitC11(lir);
    double cTime = elapsed(t);
    PROCESS_MEMORY_COUNTERS mem{};
    require(GetProcessMemoryInfo(GetCurrentProcess(), &mem, sizeof(mem)) != 0, "memory stats failed");
    size_t shared = 0, specialized = 0;
    for (auto& fn : hir.functions) {
        if (fn.canonicalArguments.empty() || fn.isInline || !fn.body || fn.sourceFile != "Bench.yk")
            continue;
        if (std::ranges::all_of(fn.canonicalArguments, [&](TypeId t) { return t == hir.types.anyRefType(); }))
            ++shared;
        else
            ++specialized;
    }
    std::cout << (scale     ? "scale" + std::to_string(scale) + " "
                  : exports ? "exports "
                            : "compile ")
              << rep << " " << stdTime << " " << parseTime << " " << checkTime << " " << inlineTime << " " << lowerTime << " " << bc << " " << cTime << " " << mem.PeakWorkingSetSize << " " << timings.verifyMs << " " << timings.contractMs
              << " " << timings.sharedMs << " " << timings.symbolicMs << " " << timings.fingerprintMs << " " << timings.proofMs << " " << timings.templateMs << " " << timings.comparisonMs << " " << shared << " " << specialized << "\n";
    if (!exports && rep == 7)
        std::ofstream("bench.c") << c.cSource;
}

void vmBench(const char* name, const std::string& expr) {
    std::string src = "internal class Cell(internal val x: Int)\ninternal fun step(x: Int): Int = x + 1\ninternal fun main(): Int { var x = 0; while (x < 100000) { x = " + expr + " }; return x }";
    YkCompileOptions o{"bench", "Bench.yk", src.data(), src.size(), YK_COMPILE_BYTECODE, YK_ARCH_X64};
    auto r = yk_compile(&o);
    require(yk_compile_succeeded(r) != 0, "VM compilation failed");
    size_t n = 0;
    auto data = yk_compile_output_bytes(r, &n);
    auto space = yk_space_create();
    yk_space_register_std_natives(space);
    require(yk_space_load_module_file(space, "std.ykb", nullptr, 0) == YK_OK && yk_space_load_module(space, data, n, nullptr, 0) == YK_OK, yk_space_last_error(space));
    for (int i = 0; i < 8; ++i) {
        int32_t ret = 0;
        auto t = Clock::now();
        auto status = yk_space_call_main(space, "bench", &ret);
        auto ms = elapsed(t);
        require(status == YK_OK && ret == 100000, "VM result mismatch");
        if (i)
            std::cout << name << " " << ms << "\n";
    }
    yk_space_destroy(space);
    yk_compile_result_destroy(r);
}
void gcBench(int count, int survival, int wrappers) {
    for (int rep = 0; rep < 8; ++rep) {
        auto space = yk_space_create();
        space->gc_threshold_bytes = SIZE_MAX;
        for (int i = 0; i < count; ++i) {
            void* obj = i % 100 < wrappers ? static_cast<void*>(yk_native_wrapper_new(space, space, [](void*) {})) : static_cast<void*>(yk_string_from_cstr(space, "payload"));
            if ((i / 100) % 10 < survival)
                yk_root_add(space, obj);
        }
        auto t = Clock::now();
        yk_gc_collect(space);
        auto ms = elapsed(t);
        YkGcStats stats{};
        yk_gc_stats(space, &stats);
        require(stats.gc_count == 1 && stats.live_objects == size_t(count * survival / 10), "GC result mismatch");
        if (rep)
            std::cout << "gc-" << count << "-" << survival * 10 << "-" << wrappers << " " << ms << " " << stats.live_bytes << " " << stats.heap_blocks_bytes << "\n";
        yk_space_destroy(space);
    }
}
} // namespace
int main() {
    require(GetEnvironmentVariableA("YK_GC_STRESS", nullptr, 0) == 0, "Unset YK_GC_STRESS for benchmarks");
    std::string src = "internal fun <T> keep(x: T): T = x\ninternal inline fun plusOne(x: Int): Int = x + 1\n";
    for (int i = 0; i < 300; ++i)
        src += "internal fun f" + std::to_string(i) + "(x: Int): Int = plusOne(keep(x + " + std::to_string(i) + "))\n";
    for (int i = 0; i < 8; ++i)
        compileBench(src, i);
    std::string library;
    for (int i = 0; i < 32; ++i)
        library += "public fun <T> identity" + std::to_string(i) + "(x: T): T = x\n";
    for (int i = 0; i < 8; ++i)
        compileBench(library, i, true);
    for (int scale : {8, 32, 128}) {
        std::string calls = "internal fun <T : AnyRef> identity(x: T): T = x\n";
        for (int i = 0; i < scale; i++) {
            auto n = std::to_string(i);
            calls += "internal class A" + n + "\ninternal fun run" + n + "(): A" + n + " = identity(A" + n + "())\n";
        }
        for (int i = 0; i < 5; ++i)
            compileBench(calls, i, true, scale);
    }
    yk_vm_install();
    vmBench("math", "x + 1");
    vmBench("call", "step(x)");
    vmBench("alloc", "Cell(x + 1).x");
    for (int count : {1000, 10000})
        for (int survival : {1, 8})
            for (int wrappers : {0, 50})
                gcBench(count, survival, wrappers);
}
