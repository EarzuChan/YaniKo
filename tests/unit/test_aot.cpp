#include "backend/c11_emitter.hpp"
#include "backend/mangler.hpp"
#include "common/diagnostic.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "frontend/typechecker.hpp"
#include "lowering/lowering.hpp"
#include "test_framework.hpp"
#include "yaniko/compiler.h"

#include <cctype>
#include <string>

YK_TEST(mangler_format_and_long_symbol_truncation) {
    yk::TypeTable types;
    std::vector<yk::TypeId> params = {types.intType(), types.booleanType()};
    std::string shortSym = yk::mangleFuncSymbol("demo", "", "add", params, types, false);
    YK_ASSERT_TRUE(shortSym.rfind("yk_", 0) == 0);
    // yk_ 后紧跟数字长度前缀
    YK_ASSERT_TRUE(std::isdigit(static_cast<unsigned char>(shortSym[3])) != 0);
    YK_ASSERT_EQ(shortSym, std::string("yk_4demo_0_3add_P2_iz"));

    std::string longName(250, 'x');
    std::string longSym = yk::mangleFuncSymbol("mod", "ns", longName, params, types, false);
    YK_ASSERT_EQ(longSym.size(), static_cast<size_t>(200));
    YK_ASSERT_EQ(longSym[183], '_');

    // 确定性校验：相同输入应生成相同截断符号，不同末尾应生成不同哈希
    std::string longName2(249, 'x');
    longName2.push_back('y');
    std::string longSym2 = yk::mangleFuncSymbol("mod", "ns", longName2, params, types, false);
    YK_ASSERT_EQ(longSym2.size(), static_cast<size_t>(200));
    YK_ASSERT_TRUE(longSym != longSym2);
}

YK_TEST(c11_emitter_contains_line_frame_and_space_globals) {
    const std::string src = R"(
var count = 3
fun main(): Int {
    count += 4
    return count
}
)";
    yk::DiagnosticEngine diag("sample.yk");
    yk::Lexer lexer(src, diag);
    auto tokens = lexer.tokenize();
    yk::Parser parser(std::move(tokens), diag);
    auto ast = parser.parseModule();
    yk::TypeChecker checker("sample", "sample.yk", diag);
    auto hir = checker.check(ast);
    YK_ASSERT_FALSE(diag.hasErrors());
    yk::Lowering lowering;
    auto lir = lowering.lower(hir);
    auto c11 = yk::emitC11(lir);

    YK_ASSERT_EQ(c11.moduleSymbol, std::string("yk_module_sample"));
    YK_ASSERT_CONTAINS(c11.cSource, "#line ");
    YK_ASSERT_CONTAINS(c11.cSource, "YkFrame _frame");
    YK_ASSERT_CONTAINS(c11.cSource, "yk_frame_push");
    YK_ASSERT_CONTAINS(c11.cSource, "yk_space_module_globals");
    YK_ASSERT_CONTAINS(c11.cSource, "const YkModuleDesc yk_module_sample");
}

YK_TEST(c11_emitter_contains_shadow_stack_roots_for_strings) {
    const std::string src = R"(
struct BoxStr(val label: String, val n: Int)
fun greet(name: String): String {
    val bs = BoxStr("hi " + name, 1)
    return bs.label
}
fun main() { println(greet("yk")) }
)";
    yk::DiagnosticEngine diag("str.yk");
    yk::Lexer lexer(src, diag);
    auto tokens = lexer.tokenize();
    yk::Parser parser(std::move(tokens), diag);
    auto ast = parser.parseModule();
    yk::TypeChecker checker("str", "str.yk", diag);
    auto hir = checker.check(ast);
    YK_ASSERT_FALSE(diag.hasErrors());
    yk::Lowering lowering;
    auto lir = lowering.lower(hir);
    auto c11 = yk::emitC11(lir);

    YK_ASSERT_CONTAINS(c11.cSource, "void* _roots[");
    YK_ASSERT_CONTAINS(c11.cSource, "YkString*");
}

YK_TEST(c11_compile_api_succeeds) {
    const std::string src = "fun main(): Int = 7";
    YkCompileOptions opts{};
    opts.module_name = "capi";
    opts.file_path = "capi.yk";
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_C11;
    opts.arch = YK_ARCH_X64;

    YkCompileResult* res = yk_compile(&opts);
    YK_ASSERT_TRUE(res != nullptr);
    YK_ASSERT_EQ(yk_compile_succeeded(res), 1);
    YK_ASSERT_EQ(std::string(yk_compile_module_symbol(res)), std::string("yk_module_capi"));
    size_t sz = 0;
    const uint8_t* bytes = yk_compile_output_bytes(res, &sz);
    YK_ASSERT_TRUE(bytes != nullptr && sz > 0);
    yk_compile_result_destroy(res);
}
