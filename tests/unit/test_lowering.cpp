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
    YK_ASSERT_CONTAINS(dump, "store.global.Int @0");
    YK_ASSERT_CONTAINS(dump, "<init>(): Unit");
}

YK_TEST(lowering_defer_when_dowhile_and_lifted_local_func) {
    const std::string dump = lowerToDump(R"(
fun work(n: Int): Int {
    val factor = 3
    fun mul(x: Int): Int = x * factor
    var s = 0
    do {
        val k = n
        defer { s += 1 }
        if (k == 0) continue
    } while (k < 0)
    return when (s) {
        1 -> mul(2)
        else -> 0
    }
}
)");
    YK_ASSERT_CONTAINS(dump, "do_body");
    YK_ASSERT_CONTAINS(dump, "when_arm");
    YK_ASSERT_CONTAINS(dump, "work$mul$");
}

YK_TEST(lowering_phase3_nullable_cast_enum_and_lateinit) {
    const std::string dump = lowerToDump(R"(
enum Res {
    None,
    Ok(v: Int)
}
class Box {
    lateinit var s: String
    fun getLen(): Int = s.length
}
fun checkOps(a: AnyRef, n: Int?, r: Res): Int {
    val u = (if (a is Box) 1 else 0) + (a as Box).getLen()
    val x = n ?: 5
    val ord = r.ordinal
    val v = when (r) {
        is Res.Ok -> r.v
        None -> 0
    }
    return u + x + ord + v
}
)");
    YK_ASSERT_CONTAINS(dump, "is.instance");
    YK_ASSERT_CONTAINS(dump, "cast.ref");
    YK_ASSERT_CONTAINS(dump, "nullable.get_has");
    YK_ASSERT_CONTAINS(dump, "enum.get_tag");
    YK_ASSERT_CONTAINS(dump, "enum.field.get");
    YK_ASSERT_CONTAINS(dump, "panic.lateinit");
}

YK_TEST(lowering_phase4_closures_and_boxing) {
    const std::string dump = lowerToDump(R"(
fun interface Mapper {
    fun apply(x: Int): Int
}
fun makeAcc(start: Int): () -> Int {
    var acc = start
    return {
        acc += 1
        acc
    }
}
fun runSam(m: Mapper, v: Int): Int = m.apply(v)
fun main(): Int {
    val fn = makeAcc(10)
    return fn() + runSam(Mapper { it * 2 }, 5)
}
)");
    YK_ASSERT_CONTAINS(dump, "closure.new");
    YK_ASSERT_CONTAINS(dump, "closure.call");
    YK_ASSERT_CONTAINS(dump, "class.alloc.YkBox<Int>");
    YK_ASSERT_CONTAINS(dump, "class.field.get");
    YK_ASSERT_CONTAINS(dump, "class.field.set");
}

YK_TEST(lowering_m2_function_equality_nullable_cast_and_unit) {
    const std::string dump = lowerToDump(R"(
interface Animal
class Cat : Animal
struct Box(val fn: (Int) -> Int, val u: Unit)
fun test(a: Animal, f: (Int) -> Int, optF: ((Int) -> Int)?): String {
    val c = a as Cat?
    val b = Box(f, Unit)
    val same = (f == optF)
    val h = optF.hashCode()
    return "$b|$same|$h|${f.toString()}|$c"
}
)");
    YK_ASSERT_CONTAINS(dump, "cast.ref.Cat?");
    YK_ASSERT_CONTAINS(dump, "any.eq");
    YK_ASSERT_CONTAINS(dump, "any.hash");
    YK_ASSERT_CONTAINS(dump, "any.to_string");
}
