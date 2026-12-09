#include "common/diagnostic.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "frontend/typechecker.hpp"
#include "lowering/lowering.hpp"
#include "test_framework.hpp"

#include <string>

namespace {

std::string lowerToDump(const std::string& src) {
    yk::DiagnosticEngine diag("test.yk");
    yk::Lexer lexer(src, diag);
    auto tokens = lexer.tokenize();
    yk::Parser parser(std::move(tokens), diag);
    auto ast = parser.parseModule();
    yk::TypeChecker checker("mod", "test.yk", diag);
    auto hir = checker.check(ast);
    YK_ASSERT_FALSE(diag.hasErrors());
    yk::Lowering lowering;
    auto lir = lowering.lower(hir);
    return yk::dumpLir(lir);
}

} // namespace

YK_TEST(lowering_short_circuit_and_if_expr) {
    const std::string dump = lowerToDump(R"(
fun check(a: Boolean, b: Boolean): Int {
    val x = if (a && b) 10 else 20
    return x
}
)");
    YK_ASSERT_CONTAINS(dump, "and_rhs");
    YK_ASSERT_CONTAINS(dump, "and_false");
    YK_ASSERT_CONTAINS(dump, "if_then");
    YK_ASSERT_CONTAINS(dump, "if_else");
    YK_ASSERT_CONTAINS(dump, "if_merge");
}

YK_TEST(lowering_while_break_continue_and_compound_assign) {
    const std::string dump = lowerToDump(R"(
var acc = 0
fun main(): Int {
    var i = 0
    while (i < 10) {
        i += 1
        if (i == 3) continue
        if (i == 7) break
        acc += i
    }
    return acc
}
)");
    YK_ASSERT_CONTAINS(dump, "while_cond");
    YK_ASSERT_CONTAINS(dump, "while_body");
    YK_ASSERT_CONTAINS(dump, "while_exit");
    YK_ASSERT_CONTAINS(dump, "store.global @0");
    YK_ASSERT_CONTAINS(dump, "fn #1 <init>");
}
