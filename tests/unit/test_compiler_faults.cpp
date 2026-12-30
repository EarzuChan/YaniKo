#include "frontend/typechecker.hpp"
#include "frontend/parser.hpp"
#include "frontend/lexer.hpp"
#include "backend/bytecode_emitter.hpp"
#include "lowering/lowering.hpp"
#include "frontend/hir_verify.hpp"
#include "frontend/hir_visit.hpp"
#include "test_framework.hpp"
#include "yaniko/compiler.h"
#include "yaniko/runtime.h"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_set>

namespace yk {
extern thread_local int compileFault;
}

namespace {
thread_local const char* failSite = nullptr;
thread_local std::unordered_set<void*> live;
thread_local bool sawImports = false;
using Result = std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)>;
Result compile(const std::string& src) {
    YkCompileOptions opts{"probe", "a.yk", src.data(), src.size(), YK_COMPILE_BYTECODE, YK_ARCH_X64};
    return Result(yk_compile(&opts), yk_compile_result_destroy);
}
} // namespace

extern "C" void* ykvm_test_calloc(size_t count, size_t size, const char* site) {
    if (failSite && strstr(site, "YkVmBoundImport"))
        sawImports = true;
    if (failSite && strstr(site, failSite))
        return nullptr;
    void* ptr = std::calloc(count, size);
    if (failSite && sawImports && ptr)
        live.insert(ptr);
    return ptr;
}
extern "C" void ykvm_test_free(void* ptr) {
    if (failSite)
        live.erase(ptr);
    std::free(ptr);
}

YK_TEST(vm_partial_module_cleanup) {
    auto res = compile(R"(
internal struct TripleValue(internal val x: Long, internal val y: Long, internal val z: Long)
internal val VALUE = TripleValue(1L,2L,3L)
internal object Sample { internal val text = "ok" }
internal fun main() { println(Sample.text) }
)");
    YK_ASSERT_EQ(yk_compile_succeeded(res.get()), 1);
    size_t size = 0;
    auto data = yk_compile_output_bytes(res.get(), &size);
    yk_vm_install();
    std::string leaks;
    for (auto site : {"YkVmValue", "global_agg_size", "YkString*", "YkSingletonSlot"}) {
        auto space = yk_space_create();
        yk_space_register_std_natives(space);
        YK_ASSERT_EQ(yk_space_load_module_file(space, YK_STD_YKB_PATH, nullptr, 0), YK_OK);
        sawImports = false;
        failSite = site;
        auto status = yk_space_load_module(space, data, size, nullptr, 0);
        failSite = nullptr;
        yk_space_destroy(space);
        YK_ASSERT_TRUE(sawImports);
        YK_ASSERT_EQ(status, YK_ERR_OOM);
        if (!live.empty())
            leaks += std::string(site) + " ";
        live.clear();
    }
    YK_ASSERT_EQ(leaks, std::string());
}

YK_TEST(compiler_diagnostic_lifetime) {
    auto base = compile("internal fun a(): Int = missing");
    yk::compileFault = 1;
    auto result = compile("internal fun a(): Int = missing");
    yk::compileFault = 0;
    auto n = yk_compile_diag_count(base.get());
    YK_ASSERT_TRUE(n > 0);
    YK_ASSERT_EQ(yk_compile_diag_count(result.get()), n + 1);
    for (size_t i = 0; i < n; ++i) {
        auto d = yk_compile_diag_at(result.get(), i);
        YK_ASSERT_EQ(std::string(d->file), std::string("a.yk"));
        YK_ASSERT_EQ(std::string(d->message), std::string(yk_compile_diag_at(base.get(), i)->message));
    }
    YK_ASSERT_CONTAINS(std::string(yk_compile_diag_at(result.get(), n)->message), "internal compiler error");
}

YK_TEST(compiler_diagnostic_oom) {
    struct Reset {
        ~Reset() {
            yk::compileFault = 0;
        }
    } reset;
    yk::compileFault = 2;
    auto result = compile("internal fun a(): Int = missing");
    YK_ASSERT_EQ(yk_compile_succeeded(result.get()), 0);
    size_t n = 1;
    YK_ASSERT_TRUE(!yk_compile_output_bytes(result.get(), &n) && n == 0);
}

YK_TEST(inline_lvalue_recursion) {
    for (const std::string src :
         {"internal inline fun f(a: Array<Int>): Int { a[f(a)] = 1; return 0 }", "internal inline fun f(a: Array<Int>): Int { a[g(a)] = 1; return 0 }\ninternal inline fun g(a: Array<Int>): Int = f(a)",
          "internal inline fun f(): Array<Int> { f()[0] = 1; return arrayOf(0) }", "internal struct V(internal var x: Int) { internal mutating fun incX() { x++ } }\ninternal inline fun f(a: Array<V>): Int { a[f(a)].incX(); return 0 }",
          "internal class G { internal operator fun get(i: Int,j: Int): Int = i\ninternal operator fun set(i: Int,j: Int,v: Int) {} }\ninternal inline fun f(g: G): Int { g[0,f(g)] = 1; return 0 }"}) {
        auto r = compile(src);
        YK_ASSERT_TRUE(yk_compile_diag_count(r.get()) > 0);
        YK_ASSERT_CONTAINS(std::string(yk_compile_diag_at(r.get(), 0)->message), "recursive");
    }
    auto ok = compile("internal inline fun id(x: Int): Int = x\ninternal fun main(): Int = id(id(3))");
    YK_ASSERT_EQ(yk_compile_succeeded(ok.get()), 1);
}

YK_TEST(inline_depth_diagnostic) {
    std::string src = "internal fun main(): Int = f0()\n";
    for (int i = 0; i < 70; ++i)
        src += "internal inline fun f" + std::to_string(i) + "(): Int = f" + std::to_string(i + 1) + "()\n";
    auto r = compile(src + "internal inline fun f70(): Int = 1");
    YK_ASSERT_TRUE(yk_compile_diag_count(r.get()) > 0);
    YK_ASSERT_CONTAINS(std::string(yk_compile_diag_at(r.get(), 0)->message), "inline expansion depth");
}
