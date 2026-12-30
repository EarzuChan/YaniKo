#include "common/diagnostic.hpp"
#include "common/types.hpp"
#include "frontend/hir_verify.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "frontend/typechecker.hpp"
#include "module_support.hpp"
#include "test_framework.hpp"
#include "yaniko/compiler.h"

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

size_t countUserFunctions(const yk::HirModule& hir) {
    size_t n = 0;
    for (const auto& f : hir.functions) {
        if (!f.isPrelude) {
            ++n;
        }
    }
    return n;
}

} // namespace

YK_TEST(lexer_coroutine_names_are_identifiers_except_suspend) {
    yk::DiagnosticEngine diag("test.yk");
    yk::Lexer lexer("yield async await suspend", diag);
    const auto tokens = lexer.tokenize();
    YK_ASSERT_FALSE(diag.hasErrors());
    YK_ASSERT_TRUE(tokens.size() >= 4);
    for (size_t i = 0; i < 3; ++i) {
        YK_ASSERT_TRUE(tokens[i].kind == yk::TokenKind::Identifier);
    }
    YK_ASSERT_TRUE(yk::isReservedKeyword(tokens[3].kind));
    YK_ASSERT_TRUE(tokens[3].kind == yk::TokenKind::KwSuspend);
}

YK_TEST(lexer_nested_comments_and_continuation) {
    const std::string src = R"(
/* outer /* inner */ still comment */
internal fun main(): Int {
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
                   "internal fun main() {}",
                   diag1);
    lex1.tokenize();
    YK_ASSERT_TRUE(diag1.hasErrors());

    yk::DiagnosticEngine diag2("lit.yk");
    yk::Lexer lex2("val x = 077\nval y = 12l", diag2);
    lex2.tokenize();
    YK_ASSERT_EQ(diag2.items().size(), static_cast<size_t>(2));
}

YK_TEST(lexer_literals_templates_and_infix_newline) {
    const std::string src = R"(
internal fun main() {
    val a = 0xFF_00
    val b = 0b1010_0101u
    val c = '\u{1F600}'
    val s = "v = ${"nested $a"}, x = $b"
    val d = 1_000.5e-2f
    val m = 1 and 2
}
)";
    yk::DiagnosticEngine diag("lex.yk");
    yk::Lexer lexer(src, diag);
    auto tokens = lexer.tokenize();
    YK_ASSERT_FALSE(diag.hasErrors());

    // 中缀名走在下一行行首时保留换行并视为新语句报错
    yk::DiagnosticEngine diag2("infix.yk");
    compileToHir("fun main(): Int { val a = 1\nand 2\nreturn a }", diag2);
    YK_ASSERT_TRUE(diag2.hasErrors());
}

YK_TEST(parser_rejects_reserved_keyword_and_assign_expr) {
    yk::DiagnosticEngine diag("bad.yk");
    compileToHir("fun main() { val try = 1; var a = 0; val b = (a = 2) }", diag);
    YK_ASSERT_TRUE(diag.hasErrors());
    YK_ASSERT_TRUE(diag.items().size() >= 2);
}

YK_TEST(parser_rejects_incdec_in_expression) {
    yk::DiagnosticEngine diag("inc.yk");
    compileToHir("fun main(): Int { var i = 0; val x = i++; return x }", diag);
    YK_ASSERT_TRUE(diag.hasErrors());
}

YK_TEST(typechecker_int_min_literal_and_overflow) {
    yk::DiagnosticEngine okDiag("ok.yk");
    compileToHir(R"(
internal fun main(): Int {
    val b: Byte = -128
    val s: Short = -32768
    val minV = -2147483648
    val l: Long = -9223372036854775808
    return minV - minV + b.toInt() + s.toInt() + l.toInt()
}
)",
                 okDiag);
    YK_ASSERT_FALSE(okDiag.hasErrors());

    yk::DiagnosticEngine badDiag("bad.yk");
    compileToHir("internal fun main(): Int = 2147483648", badDiag);
    YK_ASSERT_TRUE(badDiag.hasErrors());
}

YK_TEST(typechecker_rejects_implicit_conversions_and_mixing) {
    yk::DiagnosticEngine d1("u.yk");
    compileToHir("internal val u: UByte = 1", d1);
    YK_ASSERT_TRUE(d1.hasErrors());

    yk::DiagnosticEngine d2("f.yk");
    compileToHir("internal val f: Float = 1.0", d2);
    YK_ASSERT_TRUE(d2.hasErrors());

    yk::DiagnosticEngine d3("df.yk");
    compileToHir("internal val d: Double = 1", d3);
    YK_ASSERT_TRUE(d3.hasErrors());

    yk::DiagnosticEngine d4("mix.yk");
    compileToHir("internal fun f(a: Byte, b: Int) = a + b", d4);
    YK_ASSERT_TRUE(d4.hasErrors());

    yk::DiagnosticEngine d5("str.yk");
    compileToHir("internal val s = 1 + \"a\"", d5);
    YK_ASSERT_TRUE(d5.hasErrors());
}

YK_TEST(typechecker_forward_expr_body_and_overloads) {
    yk::DiagnosticEngine diag("fwd.yk");
    auto hir = compileToHir(R"(
internal fun main(): Int {
    return pick(1) + pick(true)
}
internal fun pick(x: Int) = x * 2
internal fun pick(x: Boolean): Int = if (x) 10 else 0
)",
                            diag);
    YK_ASSERT_FALSE(diag.hasErrors());
    YK_ASSERT_EQ(countUserFunctions(hir), static_cast<size_t>(3));
}

YK_TEST(typechecker_literal_overload_priority_and_ambiguity) {
    yk::DiagnosticEngine okDiag("ov_ok.yk");
    compileToHir(R"(
internal fun f(x: Byte): Int = 1
internal fun f(x: Int): Int = 2
internal fun main(): Int = f(1)
)",
                 okDiag);
    YK_ASSERT_FALSE(okDiag.hasErrors());

    yk::DiagnosticEngine ambDiag("ov_amb.yk");
    compileToHir(R"(
internal fun f(x: Byte): Int = 1
internal fun f(x: Short): Int = 2
internal fun main(): Int = f(1)
)",
                 ambDiag);
    YK_ASSERT_TRUE(ambDiag.hasErrors());
}

YK_TEST(typechecker_struct_mutability_cycles_and_array_len) {
    yk::DiagnosticEngine d1("mut.yk");
    compileToHir(R"(
internal struct Vec2(internal var x: Int, internal val y: Int) {
    internal mutating fun bump() { x += 1 }
}
internal fun make(): Vec2 = Vec2(1, 2)
internal fun main() {
    val v = Vec2(1, 2)
    v.x = 3
    v.bump()
    make().bump()
    var v2 = Vec2(1, 2)
    v2.y = 4
}
)",
                 d1);
    YK_ASSERT_TRUE(d1.hasErrors());
    YK_ASSERT_TRUE(d1.items().size() >= 4);

    yk::DiagnosticEngine d2("cyc.yk");
    compileToHir(R"(
internal struct A(internal val b: B)
internal struct B(internal val a: A)
)",
                 d2);
    YK_ASSERT_TRUE(d2.hasErrors());

    yk::DiagnosticEngine d3("arr0.yk");
    compileToHir("internal fun main() { val a = InlineArray<Int, 0> { i -> i } }", d3);
    YK_ASSERT_TRUE(d3.hasErrors());
}

YK_TEST(typechecker_when_defer_and_local_func_rules) {
    yk::DiagnosticEngine d1("when_nonexh.yk");
    compileToHir("internal fun f(x: Int): Int = when (x) { 1 -> 10 }", d1);
    YK_ASSERT_TRUE(d1.hasErrors());

    yk::DiagnosticEngine d2("defer_jump.yk");
    compileToHir("internal fun f() { while (true) { defer { break }; defer { return } } }", d2);
    YK_ASSERT_TRUE(d2.hasErrors());
    YK_ASSERT_TRUE(d2.items().size() >= 2);

    yk::DiagnosticEngine d3("local_var.yk");
    compileToHir(R"(
internal fun f(): Int {
    var x = 1
    fun g(): Int {
        x += 2
        return x
    }
    val fn = {
        x += 3
        x
    }
    return g() + fn()
}
)",
                 d3);
    YK_ASSERT_FALSE(d3.hasErrors());

    yk::DiagnosticEngine d4("local_val.yk");
    compileToHir(R"(
internal fun f(): Int {
    fun g(): Int = 1
    val ref = g
    return 0
}
)",
                 d4);
    YK_ASSERT_TRUE(d4.hasErrors());
}

YK_TEST(typechecker_reports_multiple_errors) {
    yk::DiagnosticEngine diag("multi.yk");
    compileToHir(R"(
internal fun bad(): Int {
    val x = 1
    x = 2
    val y: Int = true
}
)",
                 diag);
    YK_ASSERT_TRUE(diag.hasErrors());
    YK_ASSERT_TRUE(diag.items().size() >= 3);
}

YK_TEST(typechecker_native_annotation_validation) {
    yk::DiagnosticEngine okDiag("nat_ok.yk");
    compileToHir(R"(
public struct Pt(public val x: Int, public val y: Int)
@Native("host.sum")
internal fun sum(a: Int, b: Int): Int
@Native("host.pt")
internal fun makePt(s: String): Pt
internal fun main(): Int = sum(1, 2)
)",
                 okDiag);
    YK_ASSERT_FALSE(okDiag.hasErrors());

    yk::DiagnosticEngine dNonPub("nat_nonpub.yk");
    compileToHir(R"(
internal struct InternalPt(internal val x: Int, internal val y: Int)
@Native("host.pt")
internal fun makePt(s: String): InternalPt
)",
                 dNonPub);
    YK_ASSERT_TRUE(dNonPub.hasErrors());

    yk::DiagnosticEngine dBody("nat_body.yk");
    compileToHir("@Native(\"x\") internal fun bad(): Int = 1", dBody);
    YK_ASSERT_TRUE(dBody.hasErrors());

    yk::DiagnosticEngine dMethod("nat_method.yk");
    compileToHir("internal struct S(internal val a: Int) { @Native(\"x\") internal fun m() }", dMethod);
    YK_ASSERT_TRUE(dMethod.hasErrors());

    yk::DiagnosticEngine dLocal("nat_local.yk");
    compileToHir("internal fun f() { @Native(\"x\") fun g() }", dLocal);
    YK_ASSERT_TRUE(dLocal.hasErrors());
}

YK_TEST(typechecker_oop_interfaces_equality_and_captures) {
    // 1. class 不能继承另一个 class，struct 不能实现 sealed/fun 接口或赋给接口
    yk::DiagnosticEngine dInh("inh.yk");
    compileToHir("internal class A\ninternal class B : A", dInh);
    YK_ASSERT_TRUE(dInh.hasErrors());

    yk::DiagnosticEngine dStructSeal("st_seal.yk");
    compileToHir("internal sealed interface E\ninternal struct S : E", dStructSeal);
    YK_ASSERT_TRUE(dStructSeal.hasErrors());

    yk::DiagnosticEngine dStructAssign("st_assign.yk");
    compileToHir("internal interface I { internal fun f(): Int }\ninternal struct S : I { internal override fun f(): Int = 1 }\ninternal fun g(s: S): I = s", dStructAssign);
    YK_ASSERT_TRUE(dStructAssign.hasErrors());

    // 2. fun interface 必须恰好 1 个抽象方法且无抽象属性
    yk::DiagnosticEngine dFunI("fun_i.yk");
    compileToHir("internal fun interface A { internal fun f(); internal fun g() }\ninternal fun interface B { internal val x: Int; internal fun f() }", dFunI);
    YK_ASSERT_TRUE(dFunI.hasErrors());
    YK_ASSERT_TRUE(dFunI.items().size() >= 2);

    // 3. data class 校验（至少 1 个主构造参数、全部 val/var、禁止手写 copy/componentN）
    yk::DiagnosticEngine dData("data_cls.yk");
    compileToHir("internal data class E()\ninternal data class BadP(x: Int)\ninternal data class BadC(internal val x: Int) { internal fun copy(): BadC = BadC(x); internal fun component1(): Int = x }", dData);
    YK_ASSERT_TRUE(dData.hasErrors());
    YK_ASSERT_TRUE(dData.items().size() >= 4);

    // 4. ===/== 静态排斥规则（无关具体 class、class 与未实现接口、=== 用于值类型）
    yk::DiagnosticEngine dEq("eq.yk");
    compileToHir(R"(
internal interface I
internal class A
internal class B : I
internal fun main() {
    val x = 1 === 1
    val c1 = A() == B()
    val c2 = A() === B()
    val iRef: I = B()
    val c3 = A() == iRef
}
)",
                 dEq);
    YK_ASSERT_TRUE(dEq.hasErrors());
    YK_ASSERT_TRUE(dEq.items().size() >= 4);

    // 5. companion 值引用校验与禁止隐式 Foo.Companion 成员
    yk::DiagnosticEngine dComp("comp.yk");
    compileToHir("internal class NoComp\ninternal class HasComp { internal companion { internal val k = 1 } }\ninternal fun main() { val x: AnyRef = NoComp; val y = HasComp.Companion }", dComp);
    YK_ASSERT_TRUE(dComp.hasErrors());
    YK_ASSERT_TRUE(dComp.items().size() >= 2);

    // 6. sealed interface when 缺少分支报错
    yk::DiagnosticEngine dSealed("sealed.yk");
    compileToHir("internal sealed interface E\ninternal object A : E\ninternal object B : E\ninternal fun f(e: E): Int = when (e) { A -> 1 }", dSealed);
    YK_ASSERT_TRUE(dSealed.hasErrors());

    // 7. 局部类 / 匿名对象允许捕获并修改外层 var；private set 禁止外部赋值；struct val 禁止调用 setter
    yk::DiagnosticEngine dCapOk("cap_ok.yk");
    compileToHir(R"(
internal interface I { internal fun f(): Int }
internal fun main(): Int {
    var mut = 1
    val o = object : I { internal override fun f(): Int { mut += 1; return mut } }
    class L { internal fun g(): Int { mut += 2; return mut } }
    return o.f() + L().g()
}
)",
                 dCapOk);
    YK_ASSERT_FALSE(dCapOk.hasErrors());

    yk::DiagnosticEngine dCap("cap.yk");
    compileToHir(R"(
internal struct S(internal var n: Int) {
    internal var p: Int = 0
        set(v) { n = v }
}
internal class Box {
    internal var sec: Int = 0
        private set
}
internal fun main() {
    val b = Box()
    b.sec = 2
    val s = S(1)
    s.p = 3
}
)",
                 dCap);
    YK_ASSERT_TRUE(dCap.hasErrors());
    YK_ASSERT_TRUE(dCap.items().size() >= 2);
}

YK_TEST(typechecker_null_safety_sealed_enum_and_lateinit) {
    // 1. ? 后缀误用报错；T?? 折叠为 T?；非空允许 ?. ?: !! 且允许 Unit? / Nothing?
    yk::DiagnosticEngine dNullBad("null_bad.yk");
    compileToHir(R"(
internal fun badNonNullPropagate(x: Int): Int? = x?
internal fun badRetType(x: Int?): Int = x?
internal fun okDouble(x: Int?): Int? {
    val d: Int?? = x
    return d
}
internal fun okNonNullOps(x: Int): Int {
    val a = x?.toString()
    val b = x ?: 1
    val c = x!!
    return b + c
}
internal class C { internal fun ping() {} }
internal fun testUnitNullable(c: C?): Unit? = c?.ping()
)",
                 dNullBad);
    YK_ASSERT_TRUE(dNullBad.hasErrors());
    YK_ASSERT_EQ(dNullBad.items().size(), static_cast<size_t>(2));

    // 2. sealed interface 含开放子接口：静态不相干放行，when 穷尽不放行（必须 else 或 is OpenSub），中间 sealed 子接口覆盖全部后代
    yk::DiagnosticEngine dSealedRel("sealed_rel.yk");
    compileToHir(R"(
internal sealed interface Root
internal sealed interface Mid : Root
internal interface OpenSub : Root
internal interface UnrelatedOpen
internal class LeafA : Mid
internal class LeafB : OpenSub
internal object SingleC : Root

internal fun allowStaticDisjointWithOpenSub(r: Root): Boolean = r is UnrelatedOpen
internal fun allowRedundantCast(a: LeafA): LeafA = a as LeafA
internal fun okIntermediateSealed(r: Root): Int = when (r) {
    is Mid -> 1
    is OpenSub -> 2
    SingleC -> 3
}
internal fun errOpenSubNotCovered(r: Root): Int = when (r) {
    is Mid -> 1
    is LeafB -> 2
    SingleC -> 3
}
)",
                 dSealedRel);
    YK_ASSERT_TRUE(dSealedRel.hasErrors());
    YK_ASSERT_EQ(dSealedRel.items().size(), static_cast<size_t>(1));

    // 3. 无开放子接口的 sealed 静态判空报错
    yk::DiagnosticEngine dClosedDisjoint("closed_disjoint.yk");
    compileToHir(R"(
internal sealed interface Closed
internal object A : Closed
internal interface Other
internal fun bad(c: Closed): Boolean = c is Other
)",
                 dClosedDisjoint);
    YK_ASSERT_TRUE(dClosedDisjoint.hasErrors());

    // 4. enum 变体禁止作为独立类型、禁止存储属性/var/init/mutating/主构/name与ordinal冲突、禁止值类型自引用环
    yk::DiagnosticEngine dEnumBad("enum_bad.yk");
    compileToHir(R"(
enum BadPayload {
    Ok(var value: Int),
    Conflict(val name: Int)
}
enum BadMembers {
    A;
    val stored = 1
    init { }
    mutating fun m() {}
}
enum BadCycle {
    Nil,
    Cons(head: Int, tail: BadCycle?)
}
fun badVarType(x: BadPayload.Ok) {}
fun badCast(r: BadPayload): AnyRef? = r as BadPayload.Ok
)",
                 dEnumBad);
    YK_ASSERT_TRUE(dEnumBad.hasErrors());
    YK_ASSERT_TRUE(dEnumBad.items().size() >= 7);

    // 5. lateinit 合法/非法约束
    yk::DiagnosticEngine dLate("late.yk");
    compileToHir(R"(
lateinit val badVal: String
lateinit var badPrim: Int
lateinit var badNull: String?
lateinit var badInit: String = "x"
struct BadStruct {
    lateinit var s: String
}
class OkClass {
    lateinit var msg: String
}
)",
                 dLate);
    YK_ASSERT_TRUE(dLate.hasErrors());
    YK_ASSERT_TRUE(dLate.items().size() >= 5);

    // 6. var 重赋值与循环内修改应使智能转换失效
    yk::DiagnosticEngine dSmartBad("smart_bad.yk");
    compileToHir(R"(
internal fun testReassignInvalidate(): Int {
    var s: String? = "hi"
    if (s != null) {
        s = null
        return s.length
    }
    return 0
}
internal fun testLoopInvalidate(): Int {
    var s: String? = "hi"
    if (s != null) {
        while (false) {
            s = null
        }
        return s.length
    }
    return 0
}
)",
                 dSmartBad);
    YK_ASSERT_TRUE(dSmartBad.hasErrors());
    YK_ASSERT_TRUE(dSmartBad.items().size() >= 2);
}

YK_TEST(typechecker_lambdas_sam_and_funcrefs) {
    // 1. 合法语法与语义：文档参数名、无参/it/显式参数/解构参数、尾随 lambda、return@label、作用域内 ?、SAM、函数引用、struct 非 mutating this 值副本捕获
    yk::DiagnosticEngine dOk("p4_ok.yk");
    compileToHir(R"(
internal data class Pair(internal val a: Int, internal val b: Int)
internal fun interface Transformer {
    internal fun apply(x: Int): Int
}
internal interface Runner {
    internal fun run(v: Int): Int
}
internal object Mult {
    internal fun doubleIt(x: Int): Int = x * 2
}
internal struct Counter(internal val base: Int) {
    internal fun makeReader(): () -> Int = { base + 1 }
    internal fun inc(delta: Int): Int = base + delta
}
internal fun addTop(a: Int, b: Int): Int = a + b
internal fun addTop(a: String, b: String): Int = a.length + b.length
internal fun applyOp(x: Int, fn: (a: Int) -> Int): Int = fn(x)
internal fun useSam(t: Transformer, v: Int): Int = t.apply(v)
internal val topGlobalClosure: (Int) -> Int = { it + 10 }

internal fun okAll(): Int {
    val f0: () -> Int = { -> 5 }
    val fDoc: (lhs: Int, rhs: Int) -> Int = { a, b -> a + b }
    val fDestr: (Pair) -> Int = { (x, _) -> x }
    val fLbl = myLbl@ { x: Int ->
        if (x < 0) return@myLbl 0
        x
    }
    val fImplicit = applyOp(3) {
        if (it == 0) return@applyOp 1
        it + 2
    }
    val fPropQ: (Int?) -> Int? = { v ->
        val x = v?
        x + 1
    }
    val fPropUnitQ: (Int?) -> Unit? = { v ->
        val x = v?
        Unit
    }
    val sam1: Transformer = { it * 2 }
    val sam2 = Transformer { it + 1 }
    fun localMul(n: Int): Int = n * 3
    val sam3 = Transformer(::localMul)
    val refTop: (Int, Int) -> Int = ::addTop
    val c = Counter(10)
    val boundRef: (Int) -> Int = c::inc
    val unboundRef: (Counter, Int) -> Int = Counter::inc
    val singRef: (Int) -> Int = Mult::doubleIt
    val cbOpt: ((Int) -> Int)? = { it + 5 }
    val optRes = cbOpt?.invoke(2) ?: 0
    return f0() + fDoc(1, 2) + fDestr(Pair(3, 4)) + fLbl(-1) + fImplicit + (fPropQ(1) ?: 0) + sam1.apply(1) + sam2.apply(2) + sam3.apply(3) + refTop(1, 2) + boundRef(1) + unboundRef(c, 2) + singRef(3) + optRes + topGlobalClosure(1)
}
)",
                 dOk);
    YK_ASSERT_FALSE(dOk.hasErrors());

    // 2. 函数类型禁止作为 is / !is / as / as? / when is 目标
    yk::DiagnosticEngine dFnCheck("p4_fn_is_as.yk");
    compileToHir(R"(
internal fun test(x: AnyRef): Boolean {
    val a = x is (Int) -> Int
    val b = x as ((Int) -> Int)?
    val c = when (x) {
        is () -> Unit -> true
        else -> false
    }
    return a || (b != null) || c
}
)",
                 dFnCheck);
    YK_ASSERT_TRUE(dFnCheck.hasErrors());
    YK_ASSERT_TRUE(dFnCheck.items().size() >= 3);

    // 3. 函数变量禁止转 SAM、::Foo / ::Ok 禁止、::mutatingFun 禁止、具名参数调用函数类型禁止、可空函数禁止直接调用、struct mutating 禁止捕获 this（接收者函数类型已支持）
    yk::DiagnosticEngine dErrs("p4_errs.yk");
    compileToHir(R"(
internal fun interface Sam { internal fun call(x: Int): Int }
internal enum Res { Ok(v: Int), Err }
internal class Foo(internal val a: Int)
internal struct MutS(internal var n: Int) {
    internal mutating fun badCap(): () -> Int = { n + 1 }
    internal mutating fun mutInc() { n += 1 }
}
internal fun badSamVar(s: Sam) {}
internal fun main() {
    val fnVar: (Int) -> Int = { it }
    badSamVar(fnVar)
    val samCtorBad = Sam(fnVar)
    val cRef = ::Foo
    val eRef = ::Res
    val mRef = MutS::mutInc
    val optFn: ((x: Int) -> Int)? = { x -> x }
    val dCall = optFn(1)
    val nonOpt: (a: Int) -> Int = { x -> x }
    val named = nonOpt(a = 1)
}
)",
                 dErrs);
    YK_ASSERT_TRUE(dErrs.hasErrors());
    YK_ASSERT_TRUE(dErrs.items().size() >= 7);

    // 4. 非内联 lambda 禁止裸 return、禁止跨外层 non-inline return@outer、禁止无预期可空返回时用 ?
    yk::DiagnosticEngine dFlow("p4_flow.yk");
    compileToHir(R"(
internal fun badRet(): Int {
    val f: () -> Int = { return 1 }
    return f()
}
internal fun badOuterLabel(): Int {
    val f: () -> Int = outer@ {
        val g: () -> Int = { return@outer 2 }
        g()
    }
    return f()
}
internal fun badPropNonNull(x: Int?): Int {
    val f: (Int?) -> Int = { a -> val v = a?; v }
    return f(x)
}
internal fun badNextLineTrailing(): Int {
    val x = applyIt(1)
    { it + 1 }
    return x
}
internal fun applyIt(v: Int, fn: (Int) -> Int): Int = fn(v)
)",
                 dFlow);
    YK_ASSERT_TRUE(dFlow.hasErrors());
    YK_ASSERT_TRUE(dFlow.items().size() >= 4);

    // 5. defer 退出块必须失效 var 智能转换，防止联合体/可空类型混淆
    yk::DiagnosticEngine dDeferSmart("defer_smart.yk");
    compileToHir(R"(
internal enum Res {
    Ok(s: String),
    Err(code: Long)
}
internal fun boom(): String {
    var r: Res = Res.Err(1L)
    if (true) {
        defer { r = Res.Err(2L) }
        r = Res.Ok("hello")
    }
    return r.s
}
)",
                 dDeferSmart);
    YK_ASSERT_TRUE(dDeferSmart.hasErrors());

    // 6. 无显式期望类型的非内联 lambda 支持 ? 传播（含顶层初始化器内），且 Unit / @Align / Function 成员合法
    yk::DiagnosticEngine closureDiagnostics("closures_ok.yk");
    auto hirOk = compileToHir(R"(
@Align(64)
internal struct AlignedCell(internal val n: Int)
@Align(64)
internal var topAligned: AlignedCell = AlignedCell(9)
internal class Holder(@Align(64) internal val x: Int, internal val cell: AlignedCell, internal val u: Unit)

internal val topLamProp = { x: Int? ->
    val v = x?
    v + 1
}

internal fun testAll(): Int {
    val f = { x: Int? ->
        val v = x?
        v + 2
    }
    val g = { a: Int? -> a? }
    val uFn: (Unit) -> Unit = { u -> u }
    uFn(Unit)
    return (f(10) ?: 0) + (g(20) ?: 0) + (topLamProp(30) ?: 0) + topAligned.n
}
)",
                              closureDiagnostics);
    YK_ASSERT_FALSE(closureDiagnostics.hasErrors());
    YK_ASSERT_EQ(hirOk.globals[0].explicitAlign, 64u);

    // 7. 字节码发射器参数数量超过 255 时报明确诊断而非静默截断
    std::string bigArgsSrc = "fun useBig(f: (";
    for (int i = 0; i < 260; ++i) {
        if (i > 0) {
            bigArgsSrc += ", ";
        }
        bigArgsSrc += "Int";
    }
    bigArgsSrc += ") -> Int): Int = f(";
    for (int i = 0; i < 260; ++i) {
        if (i > 0) {
            bigArgsSrc += ", ";
        }
        bigArgsSrc += "1";
    }
    bigArgsSrc += ")\n";
    YkCompileOptions bcOpts{};
    bcOpts.module_name = "big_args";
    bcOpts.file_path = "big_args.yk";
    bcOpts.source_utf8 = bigArgsSrc.data();
    bcOpts.source_len = bigArgsSrc.size();
    bcOpts.mode = YK_COMPILE_BYTECODE;
    bcOpts.arch = YK_ARCH_X64;
    YkCompileResult* bigRes = yk_compile(&bcOpts);
    YK_ASSERT_TRUE(bigRes != nullptr);
    YK_ASSERT_EQ(yk_compile_succeeded(bigRes), 0);
    YK_ASSERT_TRUE(yk_compile_diag_count(bigRes) >= 1);
    yk_compile_result_destroy(bigRes);

    // 8. 非存储位置（class / fun / 无幕后字段计算属性 / const val）误标 @Align 报错
    yk::DiagnosticEngine dBadAlign("bad_align.yk");
    compileToHir(R"(
@Align(64)
internal class BadCls(internal val x: Int)
@Align(16)
internal const val BAD_CONST: Int = 1
@Align(16)
internal fun badFn(@Align(16) a: Int): Int = a
internal struct HasComp {
    @Align(16)
    internal val c: Int get() = 1
}
)",
                 dBadAlign);
    YK_ASSERT_TRUE(dBadAlign.hasErrors());
    YK_ASSERT_EQ(dBadAlign.items().size(), static_cast<size_t>(5));
}

YK_TEST(external_align_and_main_frontend_checks) {
    auto expectFailWith = [](const std::string& src, const std::string& expectedSub) {
        yk::DiagnosticEngine diag("external_neg.yk");
        compileToHir(src, diag);
        YK_ASSERT_TRUE(diag.hasErrors());
        bool found = false;
        for (const auto& d : diag.items()) {
            if (d.message.find(expectedSub) != std::string::npos) {
                found = true;
                break;
            }
        }
        YK_ASSERT_TRUE(found);
    };

    // 1. 合法 @External 声明与调用（含省略 name、指定 name、@Pointer 可空、@MutablePointer 左值、@WideString/@CString、16B struct）
    {
        yk::DiagnosticEngine diag("external_ok.yk");
        auto hir = compileToHir(R"(
namespace test
internal struct S16(internal var a: Long, internal var b: Long)
internal struct Big24(internal var a: Long, internal var b: Long, internal var c: Long)

@External("kernel32.dll")
internal fun GetLastError(): UInt

@External("demo.dll", name = "demo_call")
internal fun demoCall(s: S16, @Pointer opt: Big24?, @MutablePointer outVal: Int, @WideString ws: String?, @CString cs: String?): S16

internal fun main() {
    var v = 1
    val r = demoCall(S16(1L, 2L), null, v, "hi", "ok")
    val e = GetLastError()
    val s = "${r.a} $v $e"
    if (s.length == 0) {
        return
    }
}
)",
                                diag);
        YK_ASSERT_FALSE(diag.hasErrors());
        bool foundGetLastError = false;
        bool foundDemo = false;
        for (const auto& fn : hir.functions) {
            if (fn.name == "GetLastError") {
                foundGetLastError = fn.isExternal && fn.externalDll == "kernel32.dll" && fn.externalSymbol == "GetLastError";
            }
            if (fn.name == "demoCall") {
                foundDemo = fn.isExternal && fn.externalDll == "demo.dll" && fn.externalSymbol == "demo_call" && fn.externalParamModes.size() == 5;
            }
        }
        YK_ASSERT_TRUE(foundGetLastError);
        YK_ASSERT_TRUE(foundDemo);
    }

    // 2. @External 注解语法、位置与互斥约束
    expectFailWith(R"(@External internal fun f())", "@External expects 1 or 2 arguments");
    expectFailWith(R"(@External("") internal fun f())", "non-empty DLL name");
    expectFailWith(R"(@External("a.dll", alias = "x") internal fun f())", "name =");
    expectFailWith(R"(@External("a.dll") internal fun f() {})", "must not have a body");
    expectFailWith(R"(@Native("x") @External("a.dll") internal fun f())", "cannot be both @Native and @External");
    expectFailWith(R"(internal class C { @External("a.dll") internal fun f() })", "@External is only allowed on top-level functions");
    expectFailWith(R"(internal fun outer() { @External("a.dll") fun inner() })", "@External is only allowed on top-level functions");
    expectFailWith(R"(internal fun normal(@Pointer x: Int) {})", "@Pointer is only allowed on @External function parameters");
    expectFailWith(R"(@External("a.dll") internal fun f(@Pointer(1) x: Int))", "@Pointer does not accept arguments");
    expectFailWith(R"(@External("a.dll") internal fun f(@Pointer @MutablePointer x: Int))", "cannot combine multiple external passing attributes");
    // 旧缩写属性名不再保留兼容别名
    expectFailWith(R"(@External("a.dll") internal fun f(@Ptr x: Int))", "unknown annotation '@Ptr'");
    expectFailWith(R"(@External("a.dll") internal fun f(@MutPtr x: Int))", "unknown annotation '@MutPtr'");
    expectFailWith(R"(@External("a.dll") internal fun f(@WStr x: String))", "unknown annotation '@WStr'");
    expectFailWith(R"(@External("a.dll") internal fun f(@CStr x: String))", "unknown annotation '@CStr'");

    // 3. @External 类型禁令：裸 String、返回 String、> 16B 按值 struct、按值 InlineArray、含 GC 引用/enum/可空/class/闭包
    expectFailWith(R"(@External("a.dll") internal fun f(s: String))", "raw 'String'");
    expectFailWith(R"(@External("a.dll") internal fun f(s: String?))", "raw 'String'");
    expectFailWith(R"(@External("a.dll") internal fun f(): String)", "cannot return 'String'");
    expectFailWith(R"(@External("a.dll") internal fun f(a: InlineArray<Int, 4>))", "cannot be passed by value");
    expectFailWith(R"(@External("a.dll") internal fun f(): InlineArray<Int, 4>)", "cannot return 'InlineArray'");
    expectFailWith(R"(internal struct Big24(internal val a: Long, internal val b: Long, internal val c: Long)
@External("a.dll") internal fun f(b: Big24))",
                   "exceeds 16-byte limit");
    expectFailWith(R"(internal struct Big24(internal val a: Long, internal val b: Long, internal val c: Long)
@External("a.dll") internal fun f(): Big24)",
                   "exceeds 16-byte");
    expectFailWith(R"(internal struct HasStr(internal val s: String)
@External("a.dll") internal fun f(@Pointer x: HasStr))",
                   "unsupported @Pointer parameter type");
    expectFailWith(R"(internal struct Empty()
@External("a.dll") internal fun f(e: Empty))",
                   "unsupported parameter type");
    expectFailWith(R"(internal struct Empty()
@External("a.dll") internal fun f(@Pointer e: Empty))",
                   "unsupported @Pointer parameter type");
    expectFailWith(R"(internal struct Empty()
@External("a.dll") internal fun f(): Empty)",
                   "unsupported return type");
    expectFailWith(R"(internal enum Color { Red, Blue }
@External("a.dll") internal fun f(c: Color))",
                   "unsupported parameter type");
    expectFailWith(R"(internal class Obj(internal val x: Int)
@External("a.dll") internal fun f(o: Obj))",
                   "unsupported parameter type");
    expectFailWith(R"(@External("a.dll") internal fun f(x: Int?))", "unsupported parameter type");
    expectFailWith(R"(@External("a.dll") internal fun f(@WideString x: Int))", "must have type 'String' or 'String?'");
    expectFailWith(R"(@External("a.dll") internal fun f(@CString x: Int))", "must have type 'String' or 'String?'");

    // 4. @MutablePointer 约束：禁止可空、禁止默认值、禁止非可写左值、禁止函数引用
    expectFailWith(R"(@External("a.dll") internal fun f(@MutablePointer x: Int?))", "cannot be nullable");
    expectFailWith(R"(@External("a.dll") internal fun f(@MutablePointer x: Int = 1))", "cannot have a default value");
    expectFailWith(R"(@External("a.dll") internal fun f(@MutablePointer x: Int)
internal fun main() { val k = 1; f(k) })",
                   "writable lvalue");
    expectFailWith(R"(@External("a.dll") internal fun f(@MutablePointer x: Int)
internal fun main() { f(123) })",
                   "writable lvalue");
    expectFailWith(R"(@External("a.dll") internal fun f(@MutablePointer x: Int)
internal fun make(): Int = 1
internal fun main() { f(make()) })",
                   "writable lvalue");
    expectFailWith(R"(@External("a.dll") internal fun f(@MutablePointer x: Int)
internal fun main() { val cb: (Int) -> Unit = ::f })",
                   "cannot create function reference to @External function");

    // 5. @Align(N) 参数边界与非法位置（含局部变量与重复 @Align）
    expectFailWith(R"(@Align(0) internal struct S(internal val x: Int))", "positive power of 2");
    expectFailWith(R"(@Align(-16) internal struct S(internal val x: Int))", "positive power of 2");
    expectFailWith(R"(@Align(24) internal struct S(internal val x: Int))", "positive power of 2");
    expectFailWith(R"(@Align(8192) internal struct S(internal val x: Int))", "positive power of 2");
    expectFailWith(R"(@Align(16) @Align(32) internal struct S(internal val x: Int))", "duplicate @Align");
    expectFailWith(R"(internal fun main() { @Align(64) var localX: Int = 1; println(localX) })", "@Align is only allowed");

    // 6. namespace 校验与根命名空间 main 唯一性
    expectFailWith(R"(namespace other
internal fun foo() {})",
                   "must start with module name 'test'");
    expectFailWith(R"(namespace test.sub
internal fun main() {})",
                   "only allowed in the module root namespace");
    expectFailWith(R"(internal fun main() {}
internal fun main(x: Int) {})",
                   "duplicate entry point 'main'");
    expectFailWith(R"(@External("kernel32.dll") internal fun main())", "cannot be @Native or @External");
    expectFailWith(R"(namespace test
namespace test.a
fun foo() {})",
                   "duplicate 'namespace'");
    expectFailWith(R"(fun foo() {}
namespace test)",
                   "must appear at the top of the file");
}

YK_TEST(delegation_and_annotations_frontend_checks) {
    auto expectFailWith = [](const std::string& src, const std::string& expectedSub) {
        yk::DiagnosticEngine diag("delegation_neg.yk");
        compileToHir(src, diag);
        YK_ASSERT_TRUE(diag.hasErrors());
        bool found = false;
        for (const auto& d : diag.items()) {
            if (d.message.find(expectedSub) != std::string::npos) {
                found = true;
                break;
            }
        }
        YK_ASSERT_TRUE(found);
    };

    // 1. 多接口默认方法冲突且未显式 override 必须报错
    expectFailWith(R"(
internal interface A {
    internal fun ping(): Int = 1
}
internal interface B {
    internal fun ping(): Int = 2
}
internal class C : A, B {}
)",
                   "multiple default implementations");

    // 2. struct 成员禁止使用属性委托 by
    expectFailWith(R"(
internal class BoxDel(internal var v: Int) {
    internal operator fun getValue(): Int = this.v
    internal operator fun setValue(nv: Int) { this.v = nv }
}
internal struct S {
    internal var x: Int by BoxDel(1)
}
)",
                   "struct");

    // 3. @DslMarker 禁止隐式访问外层同标记接收者
    expectFailWith(R"(
@DslMarker
internal annotation class MyDsl

@MyDsl
internal class Outer {
    internal fun outerOnly() {}
    internal fun inner(block: Inner.() -> Unit) {
        val i = Inner()
        block(i)
    }
}

@MyDsl
internal class Inner {
    internal fun innerOnly() {}
}

internal fun runOuter(block: Outer.() -> Unit) {
    val o = Outer()
    block(o)
}

internal fun main() {
    runOuter {
        inner {
            outerOnly()
        }
    }
}
)",
                   "@DslMarker");

    // 4. annotation class 非常量实参必须报错
    expectFailWith(R"(
internal annotation class Meta(internal val n: Int)
internal fun calc(): Int = 42
@Meta(calc())
internal class Foo {}
)",
                   "compile-time constant");

    // 5. 循环 typealias 必须报错
    expectFailWith(R"(
internal typealias A = B
internal typealias B = A
internal fun main() { val x: A = 1 }
)",
                   "cyclic typealias");

    // 6. 非白名单 operator fun 必须报错
    expectFailWith(R"(
internal class C {
    internal operator fun bogus(): Int = 1
}
)",
                   "not a supported operator name");

    // 7. 重载与默认参数二义性必须报错
    expectFailWith(R"(
internal fun amb(x: Int, y: Int = 1): Int = x + y
internal fun amb(x: Int, z: String = "a"): Int = x
internal fun main() {
    amb(10)
}
)",
                   "ambiguity");

    // 8. 验证 annotation class 元数据保留到 Typed HIR
    {
        yk::DiagnosticEngine diag("delegation_ann.yk");
        auto hir = compileToHir(R"(
internal annotation class Info(internal val tag: String, internal val code: Int = 7)

@Info("demo")
internal class Target {}

@Info(tag = "fn", code = 9)
internal fun main() {}
)",
                                diag);
        YK_ASSERT_FALSE(diag.hasErrors());
        YK_ASSERT_FALSE(hir.typeAnnotations.empty());
        bool foundFnAnn = false;
        for (const auto& fn : hir.functions) {
            if (fn.name == "main" && !fn.annotations.empty()) {
                foundFnAnn = (fn.annotations[0].name == "Info" && fn.annotations[0].args.size() == 2 && fn.annotations[0].args[0].strVal == "fn" && fn.annotations[0].args[1].intBits == 9ULL);
            }
        }
        YK_ASSERT_TRUE(foundFnAnn);
    }

    // 9. 非 mutating struct 方法内隐式 this 调用 mutating 扩展函数必须报错
    expectFailWith(R"(
internal struct Pt(internal var x: Int) {
    internal fun bad() {
        bump()
    }
}
internal mutating fun Pt.bump() {
    this.x = this.x + 1
}
)",
                   "cannot call 'mutating fun");

    // 10. 接口方法重载与默认参数二义性必须报错
    expectFailWith(R"(
internal interface AmbIface {
    internal fun pick(a: Int, b: Int = 1): Int = a + b
    internal fun pick(a: Int, c: String = "x"): Int = a
}
internal fun test(i: AmbIface): Int = i.pick(5)
)",
                   "ambiguity");

    // 11. 成员扩展 infix fun 受 @DslMarker 跨层隐式接收者拦截
    expectFailWith(R"(
@DslMarker
internal annotation class ScopeDsl

@ScopeDsl
internal class OuterScope {
    internal infix fun String.pair(v: Int): String = "$this=$v"
    internal fun inner(block: InnerScope.() -> Unit) {
        block(InnerScope())
    }
}

@ScopeDsl
internal class InnerScope {}

internal fun runScope(block: OuterScope.() -> Unit) {
    block(OuterScope())
}

internal fun main() {
    runScope {
        inner {
            val s = "k" pair 1
        }
    }
}
)",
                   "@DslMarker");
}

YK_TEST(inline_frontend_checks) {
    auto expectFailWith = [](const std::string& src, const std::string& needle) {
        yk::DiagnosticEngine diag("inline_neg.yk");
        auto hir = compileToHir(src, diag);

        YK_ASSERT_TRUE(diag.hasErrors());
        bool found = false;
        for (const auto& d : diag.items()) {
            if (d.message.find(needle) != std::string::npos) {
                found = true;
                break;
            }
        }
        if (!found) {
            std::string all;
            for (const auto& d : diag.items()) {
                all += d.message + "; ";
            }
            YK_ASSERT_TRUE(false && "expected diagnostic substring not found");
        }
    };

    // 公开内联体经隐式调用依赖的声明同样必须对下游可见
    expectFailWith(R"(
public class Table {
    internal operator fun set(i: Int, value: Int) {}
}
public inline suspend fun update(t: Table, read: suspend () -> Int) { t[0] = read() }
)",
                   "public inline function cannot access non-public");
    expectFailWith(R"(
public class Table {
    internal operator fun get(i: Int): Int = i
}
public inline suspend fun update(t: Table, read: suspend () -> Int): Int = t[read()]
)",
                   "public inline function cannot access non-public");
    expectFailWith(R"(
public class Table {
    internal fun hashCode(): Int = 2
}
public inline suspend fun update(t: Table, read: suspend () -> Int): Int = inlineArrayOf(t).hashCode() + read()
)",
                   "public inline function cannot access non-public");
    expectFailWith(R"(
public class Table {
    internal operator fun component1(): Int = 1
    public operator fun component2(): Int = 2
}
public inline suspend fun update(t: Table, read: suspend () -> Int): Int {
    val (a, b) = t
    return a + b + read()
}
)",
                   "public inline function cannot access non-public");

    // 1. 直接与间接 inline 递归必须报错
    expectFailWith(R"(
internal inline fun rec(n: Int): Int = if (n <= 0) 0 else rec(n - 1)
internal fun main() { rec(2) }
)",
                   "recursive");

    expectFailWith(R"(
internal inline fun a(n: Int): Int = if (n <= 0) 0 else b(n - 1)
internal inline fun b(n: Int): Int = a(n)
internal fun main() { a(2) }
)",
                   "recursive");

    // 隐式下标写入、复合赋值及数组的元素协议同样能构成递归
    expectFailWith(R"(
internal class Table {
    internal inline operator fun set(i: Int, value: Int) { this[i] = value }
}
internal suspend fun update(t: Table, read: suspend () -> Int) { t[0] = read() }
)",
                   "recursive");
    expectFailWith(R"(
internal struct Count(internal val n: Int) {
    internal inline operator fun plus(delta: Int): Count = add(delta)
    internal inline fun add(delta: Int): Count {
        var tmp = this
        tmp += delta
        return tmp
    }
}
)",
                   "recursive");
    expectFailWith(R"(
internal class Key {
    internal inline fun hashCode(): Int = inlineArrayOf(this).hashCode()
}
)",
                   "recursive");

    // 修改返回对象的字段只调用 getter，不能把未执行的 setter 当作递归边
    {
        yk::DiagnosticEngine diag("inline_writeback.yk");
        compileToHir(R"(
internal class Item(internal var n: Int)
internal class Table(internal val item: Item) {
    internal operator fun get(i: Int): Item = item
    internal inline operator fun set(i: Int, value: Item) { this[i].n = value.n }
}
)",
                     diag);
        YK_ASSERT_FALSE(diag.hasErrors());
    }

    // 2. public inline 函数体不能访问未标 @PublishedApi 的 internal 函数
    expectFailWith(R"(
internal fun secret(): Int = 1
public inline fun exposed(): Int = secret()
)",
                   "public inline function cannot access non-public");

    // 3. crossinline Lambda 内禁止非局部 return 与穿透它的后缀 ?
    expectFailWith(R"(
internal inline fun runCross(crossinline f: () -> Unit) { f() }
internal fun host(): Int {
    runCross {
        return 1
    }
    return 0
}
)",
                   "crossinline");

    expectFailWith(R"(
internal inline fun runCross(crossinline f: () -> Unit) { f() }
internal fun host(x: Int?): Int? {
    runCross {
        val v = x?
        println(v)
    }
    return 0
}
)",
                   "crossinline");

    // 4. B4-3：Nothing? 不得落地为变量类型、显式类型标注或泛型实参
    expectFailWith(R"(
internal fun main() {
    val x = null
}
)",
                   "Nothing?");

    expectFailWith(R"(
internal fun bad(x: Nothing?) {}
)",
                   "Nothing?");

    // 5. AnyValue 不能作变量或参数类型，只能作泛型约束
    expectFailWith(R"(
internal fun bad(x: AnyValue) {}
)",
                   "AnyValue");

    // 6. B3-5：同一泛型接口不能以不同实参多次实现
    expectFailWith(R"(
internal interface Comp<T> { internal fun cmp(o: T): Int }
internal class Bad : Comp<Int>, Comp<String> {
    internal override fun cmp(o: Int): Int = 0
    internal override fun cmp(o: String): Int = 0
}
)",
                   "multiple times with different type arguments");

    // 从 AnyRef 判定完整泛型目标无需先有静态实参
    {
        yk::DiagnosticEngine diag("identity.yk");
        compileToHir(R"(
internal class BoxRef<T>(internal val v: T)
internal fun matches(a: AnyRef): Boolean = a is BoxRef<String>
internal fun convert(a: AnyRef): BoxRef<String> = a as BoxRef<String>
)",
                     diag);
        YK_ASSERT_FALSE(diag.hasErrors());
    }

    // 8. Result<T, E> 后缀 ? 错误类型 E 不一致时必须报错
    expectFailWith(R"(
internal enum Result<T, E> {
    Ok(value: T),
    Err(error: E)
}
internal fun getStr(): Result<Int, String> = Err("e")
internal fun bad(): Result<Int, Int> {
    val x = getStr()?
    return Ok(x)
}
)",
                   "Result<U, String>");

    // 9. 共享引用泛型字段左值写入错误引用类型必须编译报错（严禁擦除为 AnyRef 放行）
    expectFailWith(R"(
internal class Other(internal val n: Int)
internal class Holder<T>(internal var v: T)
internal fun main() {
    val h = Holder<String>("ok")
    h.v = Other(1)
}
)",
                   "type mismatch");

    // 10. 未标 noinline 的 inline 函数类型参数不得作为普通函数值返回或泄漏，未标 crossinline 不得跨非内联闭包捕获
    expectFailWith(R"(
internal inline fun leak(f: () -> Unit): () -> Unit = f
)",
                   "illegal usage of inline parameter");

    expectFailWith(R"(
internal inline fun badCap(f: () -> Unit): () -> Unit = { f() }
)",
                   "crossinline");
}

YK_TEST(bugfix_const_val_definite_assign_and_file_scope) {
    auto expectFailWith = [](const std::string& src, const std::string& needle) {
        yk::DiagnosticEngine diag("bf_neg.yk");
        (void)compileToHir(src, diag);
        YK_ASSERT_TRUE(diag.hasErrors());
        bool found = false;
        for (const auto& d : diag.items()) {
            if (d.message.find(needle) != std::string::npos) {
                found = true;
                break;
            }
        }
        YK_ASSERT_TRUE(found);
    };

    auto expectOk = [](const std::string& src) {
        yk::DiagnosticEngine diag("bf_ok.yk");
        (void)compileToHir(src, diag);
        YK_ASSERT_FALSE(diag.hasErrors());
    };

    // 1. const val 只能位于顶层、object 或 companion；在 class / struct / interface / enum 中必须报错
    expectFailWith(R"(
class BadCls {
    const val X: Int = 1
}
)",
                   "only allowed on top-level, 'object', or 'companion'");

    expectFailWith(R"(
struct BadSt {
    const val X: Int = 1
}
)",
                   "only allowed on top-level, 'object', or 'companion'");

    expectFailWith(R"(
enum BadEn {
    A;
    const val X: Int = 1
}
)",
                   "only allowed on top-level, 'object', or 'companion'");

    expectFailWith(R"(
interface BadIf {
    const val X: Int = 1
}
)",
                   "only allowed on top-level, 'object', or 'companion'");

    // 2. object / companion 中 const val 可用于 InlineArray 长度、@Align（含宿主类型内非限定直接引用 companion 常量）以及顶层 const val 表达式
    expectOk(R"(
internal object Limits {
    internal const val LEN: Int = 4
    internal const val ALIGN: Int = 16
}
internal class Holder {
    internal companion {
        internal const val DOUBLE_LEN: Int = Limits.LEN * 2
    }
}
internal struct Packet(@Align(PKT_ALIGN) internal var payload: InlineArray<Byte, PKT_SIZE>) {
    internal companion {
        internal const val PKT_ALIGN: Int = 16
        internal const val PKT_SIZE: Int = 32
    }
}
internal const val TOP_DERIVED: Int = Holder.DOUBLE_LEN + 1
@Align(Limits.ALIGN)
internal struct AlignedBuf(internal var data: InlineArray<Int, TOP_DERIVED>)
internal operator fun String.set(idx: Int, ch: Char) {}
internal const val GREET: String = "hello"
internal fun testConstNonWritableLValue() {
    GREET[0] = 'H'
}
)");

    // object 内 const val 类型不匹配仅报单条类型不匹配错误，不重报非常量表达式错误
    {
        yk::DiagnosticEngine diag("const_dup.yk");
        (void)compileToHir("internal object BadObj {\n    internal const val N: Int = \"oops\"\n}\n", diag);
        YK_ASSERT_TRUE(diag.hasErrors());
        YK_ASSERT_EQ(diag.items().size(), static_cast<size_t>(1));
        YK_ASSERT_TRUE(diag.items()[0].message.find("type mismatch in 'const val'") != std::string::npos);
    }

    // 3. 3.2: class 与 struct 的 val 明确赋值（if/else、穷尽 when、分支缺失、重复赋值、循环赋值、委托次构造禁止再赋 val）
    expectOk(R"(
internal enum Color { R, G }
internal class GoodCls(flag: Boolean, c: Color) {
    internal val a: Int
    internal val b: Int
    init {
        if (flag) {
            a = 1
        } else {
            a = 2
        }
        when (c) {
            Color.R -> b = 10
            Color.G -> b = 20
        }
    }
}
internal struct GoodSt {
    internal val v: Int
    internal constructor(flag: Boolean) {
        if (flag) {
            v = 3
        } else {
            v = 4
        }
    }
}
)");

    // 缺 else 分支导致 val 未必赋值
    expectFailWith(R"(
internal class MissingElse(flag: Boolean) {
    internal val a: Int
    init {
        if (flag) {
            a = 1
        }
    }
}
)",
                   "must be initialized");

    expectFailWith(R"(
internal struct MissingElseSt {
    internal val a: Int
    internal constructor(flag: Boolean) {
        if (flag) {
            a = 1
        }
    }
}
)",
                   "must be initialized");

    // 重复赋 val 报错
    expectFailWith(R"(
internal class DoubleAssign {
    internal val a: Int
    init {
        a = 1
        a = 2
    }
}
)",
                   "cannot be reassigned");

    // 循环内赋 val 报错
    expectFailWith(R"(
internal struct LoopAssign {
    internal val a: Int
    internal constructor(n: Int) {
        var i = 0
        while (i < n) {
            a = i
            i++
        }
    }
}
)",
                   "cannot be reassigned");

    // 委托 : this(...) 的次构造体禁止篡改 val 字段
    expectFailWith(R"(
internal class DelegatingCtor(internal val x: Int) {
    internal constructor() : this(1) {
        x = 2
    }
}
)",
                   "cannot be reassigned");

    // 4. 同模块多文件：不同命名空间同名 const val 互不串值，且次文件字段推断按次文件作用域解析并报次文件路径
    {
        std::string fA = R"(
namespace m.a
public const val K: Int = 10
)";
        std::string fB = R"(
namespace m.b
import m.a.K as KA
public const val K: Int = 20
private fun secretVal(): Int = KA + K
public class BoxB {
    private var inferred = secretVal()
    private var bad: UnknownType = 1
}
)";
        yk::DiagnosticEngine diag("a.yk");
        yk::Lexer lexA(fA, diag);
        yk::Parser parA(lexA.tokenize(), diag);
        auto astA = parA.parseModule();
        yk::Lexer lexB(fB, diag);
        yk::Parser parB(lexB.tokenize(), diag);
        auto astB = parB.parseModule();
        yk::TypeChecker tc("m", "a.yk", diag);
        std::vector<yk::ModuleFileInput> inputs;
        inputs.push_back(yk::ModuleFileInput{"m", "a.yk", false, true, &astA});
        inputs.push_back(yk::ModuleFileInput{"m", "b.yk", false, true, &astB});
        (void)tc.checkFiles(inputs);
        YK_ASSERT_TRUE(diag.hasErrors());
        // 确认仅报 b.yk 上的 UnknownType 错误，且文件名精确为 b.yk，secretVal 推断正常无误报
        YK_ASSERT_EQ(diag.items().size(), static_cast<size_t>(1));
        YK_ASSERT_EQ(diag.items()[0].file, std::string("b.yk"));
        YK_ASSERT_TRUE(diag.items()[0].message.find("UnknownType") != std::string::npos);
    }
}

YK_TEST(zeroed_and_inline_array_checks) {
    auto expectOk = [](const std::string& src) {
        yk::DiagnosticEngine diag("zeroed_ok.yk");
        (void)compileToHir(src, diag);
        YK_ASSERT_FALSE(diag.hasErrors());
    };
    auto expectFailWith = [](const std::string& src, const std::string& expectedSub) {
        yk::DiagnosticEngine diag("zeroed_neg.yk");
        (void)compileToHir(src, diag);
        YK_ASSERT_TRUE(diag.hasErrors());
        bool found = false;
        for (const auto& d : diag.items()) {
            if (d.message.find(expectedSub) != std::string::npos) {
                found = true;
                break;
            }
        }
        YK_ASSERT_TRUE(found);
    };

    // 1. 合法零值初始化（含基本类型、可空引用/值、递归合法 struct、InlineArray<T, N>() 与泛型共享视图）
    expectOk(R"(
internal struct Vec2(internal val x: Double, internal var y: Double)
internal struct Wrapper(internal val v: Vec2, internal var note: String?, internal val opt: Int?) {
    internal companion {
        internal fun makeZero(): Wrapper = zeroed()
    }
}
internal struct WithPriv(private val s: Int) {
    internal companion {
        internal fun make(): WithPriv = zeroed()
    }
}
internal struct GenBox<T>(internal val item: T)
internal fun main() {
    val a: Int = zeroed()
    val b = zeroed<Boolean>()
    val c: String? = zeroed()
    val d = zeroed<Int?>()
    val e: Wrapper = zeroed()
    val f = InlineArray<Vec2, 4>()
    val g = Wrapper.makeZero()
    val h = WithPriv.make()
    val gb1 = zeroed<GenBox<Int>>()
    val gb2 = zeroed<GenBox<String?>>()
    val gb3 = InlineArray<GenBox<String?>, 2>()
}
)");

    // 2. 纯零常量 lambda 折叠与 -0.0 不折叠检查
    {
        yk::DiagnosticEngine diagZero("zfold.yk");
        auto hirZero = compileToHir(R"(
internal fun testFold(): InlineArray<Int, 4> = InlineArray<Int, 4> { 0 }
internal fun testFloatZero(): InlineArray<Double, 4> = InlineArray<Double, 4> { 0.0 }
internal fun testNegFloatZero(): InlineArray<Double, 4> = InlineArray<Double, 4> { -0.0 }
)",
                                    diagZero);
        YK_ASSERT_FALSE(diagZero.hasErrors());
        YK_ASSERT_TRUE(hirZero.functions.size() >= 3u);
        auto getBody = [&](const std::string& fnName) -> const yk::HirExpr* {
            for (const auto& f : hirZero.functions) {
                if (f.name == fnName || (f.name.size() > fnName.size() + 1u && f.name.compare(f.name.size() - fnName.size() - 1u, fnName.size() + 1u, "." + fnName) == 0)) {
                    const yk::HirExpr* e = f.body.get();
                    if (e != nullptr && e->kind == yk::HirExpr::Kind::Block) {
                        if (e->tailExpr != nullptr) {
                            e = e->tailExpr.get();
                        } else if (!e->stmts.empty() && e->stmts[0] != nullptr && e->stmts[0]->expr != nullptr) {
                            e = e->stmts[0]->expr.get();
                        }
                    }
                    if (e != nullptr && e->kind == yk::HirExpr::Kind::Return && e->returnValue != nullptr) {
                        return e->returnValue.get();
                    }
                    return e;
                }
            }
            return nullptr;
        };
        const yk::HirExpr* z1 = getBody("testFold");
        const yk::HirExpr* z2 = getBody("testFloatZero");
        const yk::HirExpr* nz = getBody("testNegFloatZero");
        YK_ASSERT_TRUE(z1 != nullptr && z1->kind == yk::HirExpr::Kind::ZeroInit);
        YK_ASSERT_TRUE(z2 != nullptr && z2->kind == yk::HirExpr::Kind::ZeroInit);
        YK_ASSERT_TRUE(nz != nullptr && nz->kind == yk::HirExpr::Kind::ArrayInitLambda);
    }

    // 3. zeroed<T>() / InlineArray<T, N>() 静态拦截矩阵
    expectFailWith("internal fun main() { val s = zeroed<String>() }", "not zero-initializable");
    expectFailWith("internal class C(internal val x: Int)\ninternal fun main() { val c = zeroed<C>() }", "not zero-initializable");
    expectFailWith("internal enum E { A, B }\ninternal fun main() { val e = zeroed<E>() }", "not zero-initializable");
    expectFailWith("internal struct S(internal val x: Int) { init {} }\ninternal fun main() { val s = zeroed<S>() }", "'init' block");
    expectFailWith("internal struct S(internal val x: Int = 5)\ninternal fun main() { val s = zeroed<S>() }", "default value");
    expectFailWith("internal struct S { internal var x: Int = 5 }\ninternal fun main() { val s = zeroed<S>() }", "default value");
    expectFailWith("internal struct S { internal val x: Int\n internal constructor(v: Int) { x = v } }\ninternal fun main() { val s = zeroed<S>() }", "no accessible primary constructor");
    expectFailWith("internal struct S(guard: String, internal val x: Int)\ninternal fun main() { val s = zeroed<S>() }", "non-field primary constructor parameter");
    expectFailWith("internal struct S(internal val a: Int, private val secret: Int)\ninternal fun main() { val s = zeroed<S>() }", "is not visible at call site");
    expectFailWith("internal struct S(internal val s: String)\ninternal fun main() { val x = InlineArray<S, 4>() }", "not zero-initializable");
    expectFailWith("internal struct GenBox<T>(internal val item: T)\ninternal fun main() { val b = zeroed<GenBox<String>>() }", "not zero-initializable");
    expectFailWith("internal fun <T> mk(): T = zeroed()", "concrete zero-initializable type");
    expectFailWith("internal fun <T> mk(): T = zeroed<T>()\ninternal fun main() { val x = mk<Int>() }", "unconstrained type parameter");
    expectFailWith("internal fun <T> mkArr(): InlineArray<T, 2> = InlineArray<T, 2>()\ninternal fun main() { val x = mkArr<Int>() }", "unconstrained type parameter");
    expectOk("internal fun <T> mkOpt(): T? = zeroed()\ninternal fun <T> mkWrapOpt(): GenBox<T?> = zeroed()\ninternal struct GenBox<T>(internal val x: T)\ninternal fun main() { val a = mkOpt<String>(); val b = mkWrapOpt<Int>() }");
    expectFailWith("internal fun main() { val x = zeroed<Int>(1) }", "0 arguments");
    expectFailWith("internal fun main() { val x = zeroed() }", "infer type argument");
    expectFailWith("internal fun main() { rawArrayClear(1, 0, 1) }", "only accessible inside module 'std'");

    // 4. 同模块跨文件 private struct 主构造器不可绕过
    {
        std::string fA = R"(
namespace m.a
private struct Secret(public val x: Int)
)";
        std::string fB = R"(
namespace m.b
import m.a.*
internal fun main() { val s: m.a.Secret = zeroed() }
)";
        yk::DiagnosticEngine diag("a.yk");
        yk::Lexer lexA(fA, diag);
        yk::Parser parA(lexA.tokenize(), diag);
        auto astA = parA.parseModule();
        yk::Lexer lexB(fB, diag);
        yk::Parser parB(lexB.tokenize(), diag);
        auto astB = parB.parseModule();
        yk::TypeChecker tc("m", "a.yk", diag);
        std::vector<yk::ModuleFileInput> inputs;
        inputs.push_back(yk::ModuleFileInput{"m", "a.yk", false, true, &astA});
        inputs.push_back(yk::ModuleFileInput{"m", "b.yk", false, true, &astB});
        (void)tc.checkFiles(inputs);
        YK_ASSERT_TRUE(diag.hasErrors());
    }
}

YK_TEST(array_frontend_checks) {
    auto expectOk = [&](const std::string& src) {
        YkCompileOptions opts{};
        opts.module_name = "m";
        opts.file_path = "t.yk";
        opts.source_utf8 = src.data();
        opts.source_len = src.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        YkCompileResult* res = yk_compile(&opts);
        YK_ASSERT_TRUE(res != nullptr);
        if (yk_compile_succeeded(res) != 1) {
            for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
                const YkDiagnostic* d = yk_compile_diag_at(res, i);
                if (d != nullptr && d->message != nullptr) {
                    std::fprintf(stderr, "unexpected diag: %s\n", d->message);
                }
            }
        }
        YK_ASSERT_EQ(yk_compile_succeeded(res), 1);
        yk_compile_result_destroy(res);
    };
    auto expectFailWith = [&](const std::string& src, const std::string& substr) {
        YkCompileOptions opts{};
        opts.module_name = "m";
        opts.file_path = "t.yk";
        opts.source_utf8 = src.data();
        opts.source_len = src.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        YkCompileResult* res = yk_compile(&opts);
        YK_ASSERT_TRUE(res != nullptr);
        YK_ASSERT_EQ(yk_compile_succeeded(res), 0);
        bool found = false;
        size_t n = yk_compile_diag_count(res);
        for (size_t i = 0; i < n; ++i) {
            const YkDiagnostic* d = yk_compile_diag_at(res, i);
            if (d != nullptr && d->message != nullptr && std::string(d->message).find(substr) != std::string::npos) {
                found = true;
                break;
            }
        }
        yk_compile_result_destroy(res);
        YK_ASSERT_TRUE(found);
    };

    // 1. Array<T>(size) 零初始化边界约束与 struct 可见性规则
    expectOk(R"(
internal struct GoodS(internal val x: Int, internal var tag: String?)
internal enum Tok { Empty, Val(n: Int) }
internal fun main() {
    val a = Array<Int>(4)
    val b = Array<Int?>(3)
    val c = Array<String?>(2)
    val d = Array<Tok?>(2)
    val e = Array<GoodS>(3)
    val f: Array<Int> = Array(2)
}
)");
    expectFailWith("internal fun main() { val a = Array<String>(3) }", "zero-initializable");
    expectFailWith("internal class Foo(internal val x: Int)\ninternal fun main() { val a = Array<Foo>(2) }", "zero-initializable");
    expectFailWith("internal struct BadDef(internal val x: Int = 1)\ninternal fun main() { val a = Array<BadDef>(2) }", "default value");
    expectFailWith("internal struct BadPriv(internal val x: Int, private val s: Int)\ninternal fun main() { val a = Array<BadPriv>(2) }", "is not visible");
    expectFailWith("internal fun <T> mk(n: Int): Array<T> = Array<T>(n)", "unconstrained type parameter");
    expectFailWith("internal fun <T> mk(n: Int): Array<T> = Array<T>(n)\ninternal fun main() { val x = mk<Int>(2) }", "unconstrained type parameter");
    expectFailWith("internal fun <T> mkBare(n: Int): Array<T> = Array(n)\ninternal fun main() { val x = mkBare<Int>(2) }", "unconstrained type parameter");
    expectFailWith("internal fun <T> mkLocal(n: Int): Array<T> { val a: Array<T> = Array(n); return a }\ninternal fun main() { val x = mkLocal<Int>(2) }", "unconstrained type parameter");
    expectOk("internal fun <T> mkOpt(n: Int): Array<T?> = Array<T?>(n)\ninternal fun main() { val x = mkOpt<String>(2) }");

    // 2. lambda 构造、emptyArray、arrayOf、只读 List 协变/不变性与 erased is/as 检查
    expectOk(R"(
internal fun main() {
    val a = Array(4) { i -> i * 2 }
    val e1 = emptyArray<String>()
    val e2: Array<Int> = emptyArray()
    val f = arrayOf("x", "y")
    val l: List<String> = f
    val chk1 = (l is Array<String>)
    val iList: List<Int> = arrayOf(1, 2)
    val chk2 = (iList is Array<Int>)
}
)");
    expectOk("internal fun main() { val a: AnyRef = arrayOf(\"x\"); val matched = a is Array<String> }");
    expectFailWith("internal fun main() { val r = ::Array }", "function reference");
    expectFailWith("internal fun main() { val r = ::arrayOf }", "function reference");
    expectFailWith("internal fun main() { val r = ::emptyArray }", "function reference");
    expectFailWith("internal fun main() { val r = rawAllocArray<Int>(2) }", "only accessible inside module 'std'");
    expectFailWith("internal fun main() { val a = arrayOf(1); val r = rawAsRawArray(a) }", "only accessible inside module 'std'");
    expectFailWith("internal fun main() { val e = emptyArray() }", "infer element type");
    expectFailWith("internal fun main() { val a = Array<Int>(-1, \"bad\") }", "Array initializer");
}

YK_TEST(slice_frontend_checks) {
    // 校验 runtime C 侧硬编码的 Comparable<AnyRef> 接口哈希与编译器 TypeTable 一致
    YK_ASSERT_EQ(yk::TypeTable::computeTypeHash("interface:std.Comparable$AnyRef"), 0x3FDEBAA1CABDD136ULL);

    auto expectOk = [&](const std::string& src) {
        YkCompileOptions opts{};
        opts.module_name = "slice_valid";
        opts.file_path = "t3p.yk";
        opts.source_utf8 = src.data();
        opts.source_len = src.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        YkCompileResult* res = yk_compile(&opts);
        YK_ASSERT_TRUE(res != nullptr);
        if (yk_compile_succeeded(res) != 1) {
            for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
                const YkDiagnostic* d = yk_compile_diag_at(res, i);
                if (d != nullptr && d->message != nullptr) {
                    std::fprintf(stderr, "unexpected diag: %s\n", d->message);
                }
            }
        }
        YK_ASSERT_EQ(yk_compile_succeeded(res), 1);
        yk_compile_result_destroy(res);
    };
    auto expectFailWith = [&](const std::string& src, const std::string& substr) {
        YkCompileOptions opts{};
        opts.module_name = "slice_invalid";
        opts.file_path = "t3n.yk";
        opts.source_utf8 = src.data();
        opts.source_len = src.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        YkCompileResult* res = yk_compile(&opts);
        YK_ASSERT_TRUE(res != nullptr);
        YK_ASSERT_EQ(yk_compile_succeeded(res), 0);
        bool matched = false;
        for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
            const YkDiagnostic* d = yk_compile_diag_at(res, i);
            if (d != nullptr && d->message != nullptr && std::string(d->message).find(substr) != std::string::npos) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            std::fprintf(stderr, "missing diag substring '%s' for:\n%s\n", substr.c_str(), src.c_str());
            for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
                const YkDiagnostic* d = yk_compile_diag_at(res, i);
                if (d != nullptr && d->message != nullptr) {
                    std::fprintf(stderr, "  got diag: %s\n", d->message);
                }
            }
        }
        YK_ASSERT_TRUE(matched);
        yk_compile_result_destroy(res);
    };

    // 正向：零拷贝 @Pointer / @MutablePointer 缓冲、Slice 零值、String 比较与 Float/Double 位转换
    expectOk(R"(
@External("yk_ext_test.dll") internal fun f1(@Pointer a: Array<Int>?): Int
@External("yk_ext_test.dll") internal fun f2(@Pointer s: Slice<UByte>?): Int
@External("yk_ext_test.dll") internal fun f3(@MutablePointer a: Array<Int>?): Int
@External("yk_ext_test.dll") internal fun f4(@MutablePointer ms: MutableSlice<Long>?): Int
internal fun main() {
    val al = ArrayList<Int>(4)
    val s1 = al.asSlice()
    val s2 = al.asMutableSlice()
    val s3: Slice<Int> = emptyArray<Int>().asSlice()
    val zArr: Array<Int>? = zeroed<Array<Int>?>()
    val ok = "a" < "b" && "c".compareTo("d") < 0
    val bits = Float.fromBits(0).toRawBits()
    val dbits = Double.fromBits(0L).toRawBits()
}
)");

    // 负向 1：非零值合法元素的 ArrayList 禁止取零拷贝切片
    expectFailWith("internal fun main() { val al = ArrayList<String>(2); val s = al.asSlice() }", "ArrayList.asSlice() requires zero-initializable element type");
    expectFailWith("internal fun main() { val al = ArrayList<String>(2); val s = al.asMutableSlice() }", "ArrayList.asMutableSlice() requires zero-initializable element type");
    expectFailWith("internal struct WithDef(internal val x: Int = 1)\ninternal fun main() { val al = ArrayList<WithDef>(2); val s = al.slice() }", "ArrayList.slice() requires zero-initializable element type");
    expectFailWith("internal struct WithInit(internal val x: Int) { init {} }\ninternal fun main() { val al = ArrayList<WithInit>(2); val s = al.mutableSlice() }", "ArrayList.mutableSlice() requires zero-initializable element type");
    expectFailWith("internal fun main() { val al = ArrayList<String>(2); val f = al::asSlice }", "ArrayList.asSlice() requires zero-initializable element type");
    expectFailWith("internal fun main() { val al = ArrayList<String>(2); val f: (Int, Int) -> Slice<String> = al::asSlice }", "ArrayList.asSlice() requires zero-initializable element type");
    expectFailWith("internal fun main() { val al = ArrayList<String>(2); val f: (Int, Int) -> MutableSlice<String> = al::asMutableSlice }", "ArrayList.asMutableSlice() requires zero-initializable element type");
    expectFailWith("internal fun main() { val f: (ArrayList<String>, Int, Int) -> Slice<String> = ArrayList<String>::slice }", "ArrayList.slice() requires zero-initializable element type");
    expectFailWith("internal fun main() { val f: (ArrayList<String>, Int, Int) -> MutableSlice<String> = ArrayList<String>::mutableSlice }", "ArrayList.mutableSlice() requires zero-initializable element type");

    // 负向 2：Slice 只读写入拦截 + 不可通过 zeroed 绕过非空 Array 与 init 约束
    expectFailWith("internal fun main() { val s = arrayOf(1, 2).asSlice(); s[0] = 3 }", "operator fun set");
    expectFailWith("internal fun main() { val s = zeroed<Slice<Int>>() }", "cannot be zero-initialized");
    expectFailWith("internal fun main() { val s = zeroed<MutableSlice<Int>>() }", "cannot be zero-initialized");
    expectFailWith("internal fun main() { val s = zeroed<Slice<String>>() }", "cannot be zero-initialized");
    expectFailWith("internal fun main() { val s = zeroed<MutableSlice<String>>() }", "cannot be zero-initialized");

    // 负向 3：@External @Pointer / @MutablePointer 与切片/数组元素限制及函数引用拦截
    expectFailWith("@External(\"foo.dll\") internal fun bad(@Pointer s: MutableSlice<Int>): Int", "cannot use 'MutableSlice'");
    expectFailWith("@External(\"foo.dll\") internal fun bad(@MutablePointer s: Slice<Int>): Int", "cannot use read-only 'Slice'");
    expectFailWith("@External(\"foo.dll\") internal fun bad(@Pointer a: Array<String>): Int", "unsupported @Pointer array element type");
    expectFailWith("@External(\"foo.dll\") internal fun bad(@Pointer s: Slice<String>): Int", "unsupported @Pointer slice element type");
    expectFailWith("internal class Box(internal val x: Int)\n@External(\"foo.dll\") internal fun bad(@MutablePointer a: Array<Box>): Int", "unsupported @MutablePointer array element type");
    expectFailWith("internal class Box(internal val x: Int)\n@External(\"foo.dll\") internal fun bad(@MutablePointer s: MutableSlice<Box>): Int", "unsupported @MutablePointer slice element type");
    expectFailWith("@External(\"foo.dll\") internal fun mutS(@MutablePointer s: MutableSlice<Int>): Int\ninternal fun main() { val r = ::mutS }", "cannot create function reference to @External function");
    expectFailWith("@External(\"foo.dll\") internal fun mutA(@MutablePointer a: Array<Int>?): Int\ninternal fun main() { val r = ::mutA }", "cannot create function reference to @External function");

    // 负向 4：旧互操作缩写属性彻底移除 + Comparable 约束拦截
    expectFailWith("@External(\"foo.dll\") internal fun old1(@Ptr x: Int): Int", "unknown annotation");
    expectFailWith("@External(\"foo.dll\") internal fun old2(@MutPtr x: Int): Int", "unknown annotation");
    expectFailWith("@External(\"foo.dll\") internal fun old3(@WStr s: String?): Int", "unknown annotation");
    expectFailWith("@External(\"foo.dll\") internal fun old4(@CStr s: String?): Int", "unknown annotation");
    expectFailWith("internal class NotComp(internal val x: Int)\ninternal fun <T : Comparable<T>> checkC(x: T) {}\ninternal fun main() { checkC(NotComp(1)) }", "does not satisfy constraint");
    expectFailWith("internal fun main() { val ok = (arrayOf(1) < arrayOf(2)) }", "operator fun compareTo");
}

YK_TEST(interface_override_contract_diagnostics) {
    auto reject = [](const std::string& src, const std::string& message) {
        yk::DiagnosticEngine diag("test.yk");
        compileToHir(src, diag);
        if (!std::ranges::any_of(diag.items(), [&](const auto& item) { return item.isError && item.message.find(message) != std::string::npos; }))
            throw yk::test::TestFailure("expected '" + message + "' for " + src + (diag.items().empty() ? "" : " but got " + diag.items().front().message));
    };
    const std::string mismatch = "return type of overriding method";
    for (const std::string prefix : {"", "suspend "}) {
        const auto parent = "interface A { " + prefix + "fun read(): Int }\n";
        reject(parent + "interface C : A { override " + prefix + "fun read(): String }", mismatch);
        reject(parent + "interface B { " + prefix + "fun read(): Int? }\ninterface C : B, A", "incompatible inherited return types");
        reject(parent + "class C : A { override " + prefix + "fun read() = \"bad\" }", mismatch);
        const auto withDefault = "interface A { " + prefix + "fun read(x: Int = 11): Int }\n";
        reject(withDefault + "class C : A { override " + prefix + "fun read(x: Int = 22): Int = x }", "cannot declare a default argument");
        reject(withDefault + "interface C : A { override " + prefix + "fun read(x: Int = 11): Int }", "cannot declare a default argument");
    }
    reject("internal interface A<T> { internal fun f(): T }\ninternal interface B : A<Int> { internal override fun f(): String }", mismatch);
    reject("internal interface A<T> { internal fun f(): T }\ninternal interface B<X, Y> : A<X> { internal override fun f(): Y }", mismatch);
    reject("internal interface A<T> { internal fun f(x: T): T }\ninternal interface B<X> : A<X> { internal override fun f(x: X) = \"bad\" }", mismatch);
    reject("internal interface A { internal fun f(): AnyRef }\ninternal interface B : A { internal override fun f(): String }", mismatch);
    reject("internal interface A<T> { internal fun f(): T }\ninternal class B<X, Y>(internal val y: Y) : A<X> { internal override fun f() = y }", mismatch);
    reject("internal interface A { internal fun f(): () -> Int }\ninternal interface B : A { internal override fun f(): suspend () -> Int }", mismatch);
    reject("internal interface A { internal fun f(x: Int): Int }\ninternal interface B : A { internal override fun f(x: Int = 1): Int }", "cannot declare a default argument");
    const std::string two = "internal interface A { internal fun f(x: Int = 1): Int }\ninternal interface B { internal fun f(y: Int = 1): Int }\n";
    reject(two + "internal interface C : A, B", "multiple inherited default arguments");
    reject(two + "internal class C : B, A { internal override fun f(z: Int): Int = z }", "multiple inherited default arguments");
    reject("internal interface A { internal fun f(x: Int = 1): Int }\ninternal interface B { internal fun f(x: Int): Int = x }\ninternal class C : A, B\ninternal class D : B\ninternal fun call(): Int = D().f()", "no overload");
    reject("internal interface A { internal fun f(x: Int, y: Int = 1): Int }\ninternal interface B { internal fun f(x: Int = 2, y: Int): Int }\ninternal interface C : A, B\ninternal fun call(a: A): Int = a.f()", "no overload");
}

YK_TEST(interface_vararg_dispatch_and_references) {
    const std::string src = R"(
internal typealias Item = Int
internal interface Count { internal operator fun invoke(vararg xs: Item): Int }
internal interface Left : Count
internal interface Right : Count { internal override fun invoke(vararg xs: Int): Int }
internal interface Both : Left, Right
internal class Counter : Both { internal override fun invoke(vararg xs: Int): Int = xs.size }
internal class Delegate(source: Count) : Count by source
internal interface Combine {
    internal fun combine(seed: Int = 1, vararg xs: Int, finish: (Int) -> Int): Int = finish(seed + xs.size)
    internal fun count(): Int = combine(1, 2, 3) { it }
}
internal class Inherited : Combine
internal fun run(c: Both, v: Combine): Int {
    val closed: (List<Int>) -> Int = c::invoke
    val unbound: (Count, List<Int>) -> Int = Count::invoke
    val items = arrayOf(1, 2)
    val a = c() + c(1, *items) + Counter()(3, 4) + Delegate(c)(5)
    val b = v.combine(1, *items) { it } + Inherited().combine(2, 3) { it }
    return a + b + closed(items) + unbound(c, items)
}

internal interface BucketStep<T> { internal suspend operator fun invoke(vararg xs: T): Int }
internal fun interface BucketJob<T> : BucketStep<T>
internal class Adapter<T>(job: BucketJob<T>) : BucketJob<T> by job
internal class Worker {
    internal suspend fun <T> count(vararg xs: T): Int = xs.size
}
internal suspend fun <T> total(vararg xs: T): Int = xs.size
internal suspend fun consume(xs: List<String>): Int = xs.size
internal suspend fun work(worker: Worker): Int {
    val job: BucketJob<String> = ::consume
    val other: BucketJob<String> = { xs -> consume(xs) }
    val closed: suspend (List<String>) -> Int = job::invoke
    val unbound: suspend (BucketStep<String>, List<String>) -> Int = BucketStep<String>::invoke
    val generic: suspend (List<String>) -> Int = ::total
    val member: suspend (List<String>) -> Int = worker::count
    val items = listOf("a", "b")
    val a = job("s", *items) + other() + Adapter<String>(job)("x", "y")
    return a + closed(items) + unbound(job, items) + generic(items) + member(items)
}
)";
    yk::DiagnosticEngine diag("Vararg.yk");
    auto mod = checkWithStd("test", "Vararg.yk", {{"test", "Vararg.yk", false, true, src}}, diag);
    if (!diag.hasErrors())
        yk::verifyHir(mod, diag, yk::HirChanges{}, true);
    if (diag.hasErrors())
        throw yk::test::TestFailure(diag.items().front().message);
    size_t checked = 0;
    for (const auto& [id, keys] : mod.genericDeclLogicalKeys) {
        const auto& name = mod.types.get(id).genericBaseName;
        if (name != "BucketStep" && name != "BucketJob")
            continue;
        YK_ASSERT_FALSE(keys.hasUnprovenEvidence);
        YK_ASSERT_EQ(keys.ifaceSlotParamKeys.size(), 1u);
        YK_ASSERT_EQ(keys.ifaceSlotParamKeys.front().size(), 1u);
        YK_ASSERT_EQ(keys.ifaceSlotParamKeys.front().front(), std::string("std.List<#param:0>"));
        ++checked;
    }
    YK_ASSERT_TRUE(checked >= 2u);
}

YK_TEST(interface_vararg_contract_diagnostics) {
    auto reject = [](const std::string& src, const std::string& message) {
        yk::DiagnosticEngine diag("Vararg.yk");
        checkWithStd("test", "Vararg.yk", {{"test", "Vararg.yk", false, true, src}}, diag);
        if (!diag.hasErrors() || !std::ranges::any_of(diag.items(), [&](const auto& item) { return item.message.find(message) != std::string::npos; }))
            throw yk::test::TestFailure("expected '" + message + "' for " + src + (diag.items().empty() ? "" : " but got " + diag.items().front().message));
    };
    reject("internal interface A { internal fun f(vararg xs: Int): Int }\ninternal class B : A { internal override fun f(xs: List<Int>): Int = xs.size }", "must preserve the vararg");
    reject("internal interface A { internal suspend fun f(xs: List<Int>): Int }\ninternal class B : A { internal override suspend fun f(vararg xs: Int): Int = xs.size }", "must preserve the vararg");
    reject("internal interface A<T> { internal fun f(vararg xs: T): Int }\ninternal interface B : A<String> { internal override fun f(xs: List<String>): Int }", "must preserve the vararg");
    reject("internal interface A { internal fun f(vararg xs: Int): Int }\ninternal interface B : A { internal override fun f(vararg xs: String): Int }", "vararg position and element type");
    const std::string bases = "internal interface A { internal fun f(vararg xs: Int): Int }\ninternal interface B { internal fun f(xs: List<Int>): Int = xs.size }\n";
    reject(bases + "internal interface C : A, B", "incompatible inherited vararg");
    reject(bases + "internal class C : A, B", "incompatible inherited vararg");
    reject("internal interface A { internal fun f(vararg a: Int, vararg b: Int) }", "at most one 'vararg'");
    reject("internal interface A { internal suspend fun f(vararg xs: Int = 1) }", "'vararg' parameter cannot have a default value");
    reject("internal interface A { internal fun f(vararg xs: Int, y: Int) }", "immediately precede a trailing function");
    reject("internal interface A { internal infix fun f(vararg xs: Int) }", "'infix' function cannot have a 'vararg'");
}

YK_TEST(std_ffi_frontend_checks) {
    auto compileSrcWithStd = [](const std::string& src) -> YkCompileResult* {
        YkCompileOptions opts{};
        opts.module_name = "m";
        opts.file_path = "t.yk";
        opts.source_utf8 = src.data();
        opts.source_len = src.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        YkCompileResult* res = yk_compile(&opts);
        YK_ASSERT_TRUE(res != nullptr);
        return res;
    };
    auto expectPass = [&](const std::string& src) {
        YkCompileResult* res = compileSrcWithStd(src);
        if (yk_compile_succeeded(res) != 1) {
            for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
                const YkDiagnostic* d = yk_compile_diag_at(res, i);
                if (d != nullptr && d->message != nullptr) {
                    std::fprintf(stderr, "unexpected ffi diag: %s\n", d->message);
                }
            }
        }
        YK_ASSERT_EQ(yk_compile_succeeded(res), 1);
        yk_compile_result_destroy(res);
    };
    auto expectFail = [&](const std::string& src) {
        YkCompileResult* res = compileSrcWithStd(src);
        YK_ASSERT_EQ(yk_compile_succeeded(res), 0);
        yk_compile_result_destroy(res);
    };
    auto expectFailWith = [&](const std::string& src, const std::string& expectedSub) {
        YkCompileResult* res = compileSrcWithStd(src);
        YK_ASSERT_EQ(yk_compile_succeeded(res), 0);
        bool matched = false;
        std::string allMsgs;
        for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
            const YkDiagnostic* d = yk_compile_diag_at(res, i);
            if (d != nullptr && d->message != nullptr) {
                allMsgs += d->message;
                allMsgs += "\n";
                if (std::string(d->message).find(expectedSub) != std::string::npos) {
                    matched = true;
                }
            }
        }
        if (!matched) {
            std::fprintf(stderr, "missing '%s' in diagnostics:\n%s", expectedSub.c_str(), allMsgs.c_str());
        }
        YK_ASSERT_TRUE(matched);
        yk_compile_result_destroy(res);
    };

    // 1. std.ffi 命名空间默认不可见；显式导入方可使用，且不污染根 std
    expectFail("internal fun main() { val x = memScope { 1 } }");
    expectFail("internal fun main(): String? = readCString(0)");
    expectFail("internal fun main(): String? = readWideString(0)");
    expectFail("internal fun main(): Array<UByte> = readBytes(0, 0)");
    expectFail("internal fun main() { writeBytes(0, emptyArray<UByte>()) }");
    expectPass(R"(
internal fun memScope(): Int = 7
internal class MemScope(internal val v: Int = 9)
internal fun readCString(): Int = 11
internal fun main(): Int = memScope() + MemScope().v + readCString()
)");

    // 2. 正向完整能力矩阵与合法绑定/未绑定方法引用
    expectPass(R"(
import std.ffi.*

@Align(64)
internal struct AlignedVal(internal val a: Long, internal val b: Double)

internal struct PureNested(internal val count: Int, internal val vec: InlineArray<Int, 3>, internal val sub: AlignedVal)

internal fun <R> withPinnedConcrete(arr: Array<Int>, fn: (NInt) -> R): R {
    return memScope {
        val p = pin(arr)
        fn(p)
    }
}

internal fun testExplicitAndRefs(): NInt {
    val arr = arrayOf(1, 2, 3)
    val ms = arr.asMutableSlice()
    val s: Slice<Int> = arr.asSlice()
    val nested = PureNested(2, inlineArrayOf(1, 2, 3), AlignedVal(7L, 1.5))
    val bArr = arrayOf<UByte>(1u, 2u, 3u)
    return memScope {
        val p0 = wideString(null)
        val p1 = wideString("hello")
        val p2 = cString(null)
        val p3 = cString("world")
        val p4 = pin<Int>(null)
        val p5 = pin(arr)
        val p6 = pin(s)
        val p7 = pin(ms)
        val p8 = pinValue(nested)
        val p9 = pinValue(42)
        val p10 = pinValue('A')
        val f1: (Array<Int>?) -> NInt = this::pin
        val f2: (Array<Int>) -> NInt = this::pin
        val f3: (Slice<Int>) -> NInt = this::pin
        val f4: (MutableSlice<Int>) -> NInt = this::pin
        val f5: (MemScope, Array<Int>?) -> NInt = MemScope::pin
        val f6: (PureNested) -> NInt = this::pinValue
        val f7: (MemScope, Int) -> NInt = MemScope::pinValue
        val r0 = readCString(p3)
        val r1 = readCString(p3, 3)
        val r2 = readWideString(p1)
        val r3 = readWideString(p1, 2)
        val rb0 = readBytes(p5, 4)
        readBytes(p5, bArr.asMutableSlice())
        readBytes(p5, bArr)
        writeBytes(p5, bArr.asSlice())
        writeBytes(p5, bArr.asMutableSlice())
        writeBytes(p5, bArr)
        val unused = withPinnedConcrete<NInt>(arr) { ptr -> ptr }
        val r0Len = r0?.length ?: 0
        val r2Len = r2?.length ?: 0
        p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7 + p8 + p9 + p10 + f1(arr) + f2(arr) + f3(s) + f4(ms) + f5(this, arr) + f6(nested) + f7(this, 9) + rb0.size.toNInt() + r0Len.toNInt() + r1.length.toNInt() + r2Len.toNInt() + r3.length.toNInt() + unused
    }
}
internal fun main() { val x = testExplicitAndRefs() }
)");

    // 3. MemScope 非公开构造器与 internal 清理方法不可在用户代码直接构造/调用
    expectFailWith("import std.ffi.*\ninternal fun main() { val s = MemScope() }", "internal constructor");
    expectFail("internal fun main() { val s = std.ffi.MemScope() }");
    expectFailWith("import std.ffi.*\ninternal fun main() { val f = ::MemScope }", "internal constructor");
    expectFailWith("import std.ffi.*\ninternal fun main() { val f: () -> MemScope = ::MemScope }", "internal constructor");
    expectFailWith("import std.ffi.*\ninternal fun main() { memScope { _close() } }", "cannot access internal method");
    expectFailWith("import std.ffi.*\ninternal fun main() { memScope { this._close() } }", "cannot access internal method");
    expectFailWith("import std.ffi.*\ninternal fun main() { val f: (MemScope) -> Unit = MemScope::_close }", "cannot access internal method");
    expectFailWith("import std.ffi.*\ninternal fun main() { memScope { _requireOpen() } }", "cannot access internal method");
    expectFailWith("import std.ffi.*\ninternal fun main() { val a = arrayOf(1); memScope { _keep(a) } }", "cannot access internal method");
    expectFail("import std.ffi.*\ninternal fun main() { _ffiCheckExternal() }");

    // 4. pin / pinValue 拒绝非外部兼容值类型（含可空、String、class、含引用 struct、enum、Char、Closure、Unit）
    expectFailWith("import std.ffi.*\ninternal fun main() { val a = arrayOf(\"hi\"); memScope { pin(a) } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal fun main() { memScope { pin<String>(null) } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal fun main() { val a = arrayOf(\"hi\").asSlice(); memScope { pin(a) } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal fun main() { val a = arrayOf(\"hi\").asMutableSlice(); memScope { pin(a) } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal class Box(internal val x: Int)\ninternal fun main() { val a = arrayOf(Box(1)); memScope { pin(a) } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal class Box(internal val x: Int)\ninternal fun main() { memScope { pinValue(Box(1)) } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal struct WithRef(internal val s: String)\ninternal fun main() { val a = arrayOf(WithRef(\"x\")); memScope { pin(a) } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal struct WithRef(internal val s: String)\ninternal fun main() { memScope { pinValue(WithRef(\"x\")) } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal enum Color { Red, Blue }\ninternal fun main() { memScope { pinValue(Color.Red) } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal enum Color { Red, Blue }\ninternal fun main() { val a = arrayOf(Color.Red); memScope { pin(a) } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal fun main() { memScope { pinValue(\"abc\") } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal fun main() { val opt: Int? = 1; memScope { pinValue(opt) } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal struct Empty {}\ninternal fun main() { memScope { pinValue(Empty()) } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal fun main() { val fn: () -> Int = { 1 }; memScope { pinValue(fn) } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal fun main() { memScope { pinValue(Unit) } }", "external-compatible value type");
    expectFail("import std.ffi.*\ninternal fun main() { memScope { pin(null) } }");

    // 5. 封堵未受约束泛型模板绕过（即使从未实例化也直接编译失败）
    expectFailWith("import std.ffi.*\ninternal fun <T> gPinArr(s: MemScope, a: Array<T>): NInt = s.pin(a)\ninternal fun main() {}", "unconstrained type parameter");
    expectFailWith("import std.ffi.*\ninternal fun <T> gPinSlice(s: MemScope, sl: Slice<T>): NInt = s.pin(sl)\ninternal fun main() {}", "unconstrained type parameter");
    expectFailWith("import std.ffi.*\ninternal fun <T> gPinVal(s: MemScope, v: T): NInt = s.pinValue(v)\ninternal fun main() {}", "unconstrained type parameter");
    expectFailWith("import std.ffi.*\ninternal fun <T> gPinImpl(a: Array<T>): NInt = memScope { pin(a) }\ninternal fun main() {}", "unconstrained type parameter");
    expectFailWith("import std.ffi.*\ninternal fun <T> gPinExp(s: MemScope): NInt = s.pin<T>(null)\ninternal fun main() {}", "unconstrained type parameter");
    expectFailWith("import std.ffi.*\ninternal fun pin(): Int = 0\ninternal fun getScope(): MemScope = panic(\"x\")\ninternal fun <T> gPinExprRecv(a: Array<T>): NInt = getScope().pin(a)\ninternal fun main() {}",
                   "unconstrained type parameter");
    expectFailWith("import std.ffi.*\ninternal class Holder<T>(internal val v: T) { internal fun bad(s: MemScope): NInt = s.pinValue(v) }\ninternal fun main() {}", "unconstrained type parameter");

    // 6. 封堵绑定/未绑定方法引用绕过（含无期望类型、不兼容目标类型、泛型模板方法引用）
    expectFailWith("import std.ffi.*\ninternal fun main() { memScope { val f = this::pin } }", "external-compatible function type");
    expectFailWith("import std.ffi.*\ninternal fun main() { memScope { val f = this::pinValue } }", "external-compatible function type");
    expectFailWith("import std.ffi.*\ninternal fun main() { val f = MemScope::pin }", "external-compatible function type");
    expectFailWith("import std.ffi.*\ninternal fun main() { val f = MemScope::pinValue }", "external-compatible function type");
    expectFailWith("import std.ffi.*\ninternal fun main() { memScope { val f: (Array<String>?) -> NInt = this::pin } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal fun main() { memScope { val f: (Array<String>) -> NInt = this::pin } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal fun main() { memScope { val f: (Slice<String>) -> NInt = this::pin } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal class Box(internal val x: Int)\ninternal fun main() { memScope { val f: (MutableSlice<Box>) -> NInt = this::pin } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal fun main() { memScope { val f: (String) -> NInt = this::pinValue } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal fun main() { memScope { val f: (AnyValue) -> NInt = this::pinValue } }", "AnyValue");
    expectFailWith("import std.ffi.*\ninternal fun main() { memScope { val f: (AnyRef) -> NInt = this::pinValue } }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal fun main() { val f: (MemScope, String) -> NInt = MemScope::pinValue }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal fun main() { val f: (MemScope, Array<String>?) -> NInt = MemScope::pin }", "external-compatible value type");
    expectFailWith("import std.ffi.*\ninternal fun <T> gRef1(s: MemScope): (Array<T>?) -> NInt = s::pin\ninternal fun main() {}", "unconstrained type parameter");
    expectFailWith("import std.ffi.*\ninternal fun <T> gRef2(s: MemScope) { val f = s::pinValue }\ninternal fun main() {}", "without an explicit external-compatible function type");
}
