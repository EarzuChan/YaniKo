#include "common/diagnostic.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "frontend/typechecker.hpp"
#include "test_framework.hpp"

#include <string>

namespace {

yk::HirModule compileToHir(const std::string& src, yk::DiagnosticEngine& diag) {
    yk::Lexer lexer(src, diag);
    auto tokens = lexer.tokenize();
    yk::Parser parser(std::move(tokens), diag);
    auto ast = parser.parseModule();
    yk::TypeChecker checker("test", "test.yk", diag);
    return checker.check(ast);
}

} // namespace

YK_TEST(lexer_nested_comments_and_continuation) {
    const std::string src = R"(
/* outer /* inner */ still comment */
fun main(): Int {
    val a = 1 +
        2
    val b = (10
        + 20)
    val c = a
    -5
    return a + b + c
}
)";
    yk::DiagnosticEngine diag("test.yk");
    yk::Lexer lexer(src, diag);
    auto tokens = lexer.tokenize();
    YK_ASSERT_FALSE(diag.hasErrors());

    // 确认 "-5" 前与 "a" 之间保留了 Newline，不把下一行一元 '-' 当作减号续行
    bool sawNewlineBeforeMinus = false;
    for (size_t i = 0; i + 1 < tokens.size(); ++i) {
        if (tokens[i].kind == yk::TokenKind::Newline && tokens[i + 1].kind == yk::TokenKind::Minus) {
            sawNewlineBeforeMinus = true;
            break;
        }
    }
    YK_ASSERT_TRUE(sawNewlineBeforeMinus);
}

YK_TEST(lexer_rejects_octal_lowercase_l_and_bom) {
    yk::DiagnosticEngine diag1("bom.yk");
    yk::Lexer lex1("\xEF\xBB\xBF"
                   "fun main() {}",
                   diag1);
    lex1.tokenize();
    YK_ASSERT_TRUE(diag1.hasErrors());

    yk::DiagnosticEngine diag2("lit.yk");
    yk::Lexer lex2("val x = 077\nval y = 12l", diag2);
    lex2.tokenize();
    YK_ASSERT_EQ(diag2.items().size(), static_cast<size_t>(2));
}

YK_TEST(parser_rejects_reserved_keyword_and_assign_expr) {
    yk::DiagnosticEngine diag("bad.yk");
    compileToHir("fun main() { val try = 1; var a = 0; val b = (a = 2) }", diag);
    YK_ASSERT_TRUE(diag.hasErrors());
    YK_ASSERT_TRUE(diag.items().size() >= 2);
}

YK_TEST(typechecker_int_min_literal_and_overflow) {
    yk::DiagnosticEngine okDiag("ok.yk");
    compileToHir("fun main(): Int { val minV = -2147483648; return minV - minV }", okDiag);
    YK_ASSERT_FALSE(okDiag.hasErrors());

    yk::DiagnosticEngine badDiag("bad.yk");
    compileToHir("fun main(): Int = 2147483648", badDiag);
    YK_ASSERT_TRUE(badDiag.hasErrors());
}

YK_TEST(typechecker_forward_expr_body_and_overloads) {
    yk::DiagnosticEngine diag("fwd.yk");
    auto hir = compileToHir(R"(
fun main(): Int {
    return pick(1) + pick(true)
}
fun pick(x: Int) = x * 2
fun pick(x: Boolean): Int = if (x) 10 else 0
)",
                            diag);
    YK_ASSERT_FALSE(diag.hasErrors());
    YK_ASSERT_EQ(hir.functions.size(), static_cast<size_t>(3));
}

YK_TEST(typechecker_reports_multiple_errors) {
    yk::DiagnosticEngine diag("multi.yk");
    compileToHir(R"(
fun bad(): Int {
    val x = 1
    x = 2
    val y: Int = true
}
)",
                 diag);
    YK_ASSERT_TRUE(diag.hasErrors());
    YK_ASSERT_TRUE(diag.items().size() >= 3);
}
