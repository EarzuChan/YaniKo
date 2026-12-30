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

namespace {

std::string compileSourceToC11(const std::string& src, const std::string& modName = "sample", const std::string& filePath = "sample.yk") {
    yk::DiagnosticEngine diag(filePath);
    yk::Lexer lexer(src, diag);
    auto tokens = lexer.tokenize();
    yk::Parser parser(std::move(tokens), diag);
    auto ast = parser.parseModule();
    yk::TypeChecker checker(modName, filePath, diag);
    auto hir = checker.check(ast);
    YK_ASSERT_FALSE(diag.hasErrors());
    yk::Lowering lowering;
    auto lir = lowering.lower(hir);
    return yk::emitC11(lir).cSource;
}

void assertNoReservedLeadingUnderscoreIdentifiers(const std::string& cSrc) {
    size_t i = 0;
    const size_t n = cSrc.size();
    bool atLineStart = true;
    while (i < n) {
        char ch = cSrc[i];
        if (ch == '\n') {
            atLineStart = true;
            ++i;
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\r') {
            ++i;
            continue;
        }
        if (atLineStart && ch == '#') {
            while (i < n && cSrc[i] != '\n') {
                if (cSrc[i] == '\\' && i + 1 < n && cSrc[i + 1] == '\n') {
                    i += 2;
                } else {
                    ++i;
                }
            }
            atLineStart = true;
            continue;
        }
        atLineStart = false;
        if (ch == '/' && i + 1 < n && cSrc[i + 1] == '/') {
            while (i < n && cSrc[i] != '\n') {
                ++i;
            }
            continue;
        }
        if (ch == '/' && i + 1 < n && cSrc[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(cSrc[i] == '*' && cSrc[i + 1] == '/')) {
                ++i;
            }
            i = (i + 2 <= n) ? (i + 2) : n;
            continue;
        }
        if (ch == '"' || ch == '\'') {
            char quote = ch;
            ++i;
            while (i < n) {
                if (cSrc[i] == '\\' && i + 1 < n) {
                    i += 2;
                } else if (cSrc[i] == quote) {
                    ++i;
                    break;
                } else {
                    ++i;
                }
            }
            continue;
        }
        if (std::isalpha(static_cast<unsigned char>(ch)) || ch == '_') {
            size_t start = i;
            ++i;
            while (i < n && (std::isalnum(static_cast<unsigned char>(cSrc[i])) || cSrc[i] == '_')) {
                ++i;
            }
            std::string ident = cSrc.substr(start, i - start);
            if (!ident.empty() && ident[0] == '_') {
                bool allowedC11Keyword = (ident == "_Alignas" || ident == "_Alignof");
                YK_ASSERT_TRUE(allowedC11Keyword);
            }
            continue;
        }
        ++i;
    }
}

} // namespace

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
internal var count = 3
internal fun main(): Int {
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
    YK_ASSERT_CONTAINS(c11.cSource, "#include \"yaniko/aot.h\"");
    YK_ASSERT_CONTAINS(c11.cSource, "#line ");
    YK_ASSERT_CONTAINS(c11.cSource, "YkFrame ykc_frame");
    YK_ASSERT_CONTAINS(c11.cSource, "yk_frame_push");
    YK_ASSERT_CONTAINS(c11.cSource, "yk_space_module_globals");
    YK_ASSERT_CONTAINS(c11.cSource, "const YkModuleDesc yk_module_sample");
}

YK_TEST(c11_emitter_contains_shadow_stack_roots_for_strings) {
    const std::string src = R"(
internal struct BoxStr(internal val label: String, internal val n: Int)
internal fun greet(name: String): String {
    val bs = BoxStr("hi " + name, 1)
    return bs.label
}
internal fun main(): Int = greet("yk").length
)";
    std::string cSource = compileSourceToC11(src, "str", "str.yk");

    YK_ASSERT_CONTAINS(cSource, "void* ykc_roots[");
    YK_ASSERT_CONTAINS(cSource, "YkString*");
}

YK_TEST(c11_emitter_no_reserved_leading_underscore_identifiers) {
    const std::string src = R"(
internal struct Empty()
@Align(16)
internal data struct Tagged(internal var text: String, internal val num: Long)
@Native("host.ext")
internal fun extCall(x: Int): Int
internal var gText = "init"
public fun pubCheck(x: Int): Int = x + 1
internal fun main(): Int {
    val e = Empty()
    val t = Tagged("abc", 42L)
    for (ch in t.text) {
        if (ch == 'z') {
            panic("bad char")
        }
    }
    println("${e.toString()} ${t.hashCode()} ${gText}")
    return extCall(pubCheck(0))
}
)";
    YkCompileOptions opts{};
    opts.module_name = "ident_check";
    opts.file_path = "ident_check.yk";
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_C11;
    opts.arch = YK_ARCH_X64;
    YkCompileResult* cres = yk_compile(&opts);
    YK_ASSERT_TRUE(cres != nullptr);
    YK_ASSERT_EQ(yk_compile_succeeded(cres), 1);
    size_t csz = 0;
    const uint8_t* cptr = yk_compile_output_bytes(cres, &csz);
    std::string cSource(reinterpret_cast<const char*>(cptr), csz);
    yk_compile_result_destroy(cres);
    YK_ASSERT_CONTAINS(cSource, "yk_panic_str");
    YK_ASSERT_TRUE(cSource.find("YK_MODULE_SLOT") == std::string::npos);
    YK_ASSERT_CONTAINS(cSource, "uint32_t yk_inst");
    YK_ASSERT_CONTAINS(cSource, "ykc_type_descs");
    YK_ASSERT_CONTAINS(cSource, "YK_MODULE_MAGIC");
    YK_ASSERT_CONTAINS(cSource, "YK_AOT_IMAGE_DESC(YK_RUNTIME_ABI_VERSION)");
    YK_ASSERT_CONTAINS(cSource, "ykc_exports");
    YK_ASSERT_CONTAINS(cSource, "ykc_host_funcs");
    assertNoReservedLeadingUnderscoreIdentifiers(cSource);
}

YK_TEST(c11_emitter_splits_large_stack_frame_with_margin_guard) {
    const std::string src = R"(
internal fun sumLarge(n: Int): Long {
    val buf = InlineArray<Long, 5000> { i -> i.toLong() }
    if (n <= 0) {
        return buf[10]
    }
    return sumLarge(n - 1) + 1L
}
internal fun main(): Int = sumLarge(2).toInt()
)";
    std::string cSource = compileSourceToC11(src, "large_frame", "large_frame.yk");
    YK_ASSERT_CONTAINS(cSource, "YKRT_NOINLINE");
    YK_ASSERT_CONTAINS(cSource, "ykc_impl_");
    YK_ASSERT_CONTAINS(cSource, "yk_check_stack_margin");
    assertNoReservedLeadingUnderscoreIdentifiers(cSource);
}

YK_TEST(c11_compile_api_succeeds) {
    const std::string src = "internal fun main(): Int = 7";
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

YK_TEST(c11_emitter_oop_classes_interfaces_and_singletons) {
    const std::string src = R"(
internal interface I {
    internal val v: Int
    internal fun get(): Int
}
internal class Foo(internal override val v: Int) : I {
    internal companion {
        internal val seed = 7
    }
    internal override fun get(): Int = v + seed
}
internal fun callI(x: I): Int = x.get() + x.v
internal fun main(): Int = callI(Foo(10))
)";
    std::string cSource = compileSourceToC11(src, "oop_check", "oop_check.yk");
    YK_ASSERT_CONTAINS(cSource, "YkTypeDesc ykc_td_");
    YK_ASSERT_CONTAINS(cSource, "yk_vcall");
    YK_ASSERT_CONTAINS(cSource, "yk_space_singleton_get");
    YK_ASSERT_CONTAINS(cSource, "YkSingletonDesc");
    assertNoReservedLeadingUnderscoreIdentifiers(cSource);
}

YK_TEST(c11_emitter_typed_roots_and_descriptors) {
    const std::string src = R"(
internal class Box(internal val n: Int)
internal enum Node {
    Empty,
    Leaf(box: Box?, code: Int)
}
internal struct Holder(internal val arr: InlineArray<Node, 2>, internal val opt: Int?)
internal fun test(b: AnyRef): Int {
    val c = b as Box
    val optNode: Node? = Node.Leaf(c, 7)
    val h = Holder(inlineArrayOf(Node.Empty, Node.Leaf(c, 9)), 42)
    return (h.opt ?: 0) + (when (optNode) { is Node.Leaf -> optNode.box?.n ?: 0; else -> 0 })
}
internal fun main(): Int = test(Box(3))
)";
    std::string cSource = compileSourceToC11(src, "p3_check", "p3_check.yk");
    YK_ASSERT_CONTAINS(cSource, "YkTypedRoot");
    YK_ASSERT_CONTAINS(cSource, "YkGcSubField");
    YK_ASSERT_CONTAINS(cSource, "YkEnumVariantGcDesc");
    YK_ASSERT_CONTAINS(cSource, "ykc_td_ref_slot");
    YK_ASSERT_CONTAINS(cSource, "yk_check_cast");
    assertNoReservedLeadingUnderscoreIdentifiers(cSource);
}

YK_TEST(aot_closure_emission_and_no_ykrt_data_symbols) {
    const std::string src = R"(
internal fun interface Handler {
    internal fun handle(x: Int): Int
}
internal fun addOne(x: Int): Int = x + 1
internal val globalFn: (Int) -> Int = { it * 3 }
internal fun makeBoxedCounter(init: Int): () -> Int {
    var count = init
    return {
        count += 1
        count
    }
}
internal fun useAll(h: Handler, v: Int): Int {
    val fn = makeBoxedCounter(v)
    val r: (Int) -> Int = ::addOne
    return fn() + r(h.handle(v)) + globalFn(2)
}
internal fun main(): Int = useAll(Handler { it + 5 }, 3)
)";
    std::string cSource = compileSourceToC11(src, "p4_check", "p4_check.yk");
    YK_ASSERT_CONTAINS(cSource, "YkClosure*");
    YK_ASSERT_CONTAINS(cSource, "yk_aot_closure_new(ykc_sp, yk_inst");
    YK_ASSERT_CONTAINS(cSource, "yk_closure_invoke");
    YK_ASSERT_CONTAINS(cSource, "ykc_clo_");
    YK_ASSERT_TRUE(cSource.find("g_yk_closure_type_desc") == std::string::npos);
    assertNoReservedLeadingUnderscoreIdentifiers(cSource);
}

YK_TEST(aot_unit_values_align_and_nullable_cast) {
    const std::string src = R"(
internal interface Base
internal class Derived : Base
@Align(64)
internal var globalAligned: Long = 7L
@Align(64)
internal struct AlignBox(internal val a: Int)
internal fun takeUnit(u: Unit): Unit = u
internal data struct WithUnit(internal val u: Unit, internal val fn: (Unit) -> Int)
internal fun testAll(x: Base, d: Derived): String {
    val castRes = x as Derived?
    val w = WithUnit(Unit, { it -> 12 })
    takeUnit(Unit)
    val b = AlignBox(3)
    return "${d == castRes}|${w.fn(w.u)}|$globalAligned|${b.a}"
}
internal fun main(): Int {
    val s = testAll(Derived(), Derived())
    return s.length
}
)";
    std::string cSource = compileSourceToC11(src, "closures", "closures.yk");
    YK_ASSERT_CONTAINS(cSource, "_Alignas(64)");
    YK_ASSERT_CONTAINS(cSource, "\"Derived?\"");
    YK_ASSERT_CONTAINS(cSource, "if (ykc_args == NULL) { yk_panic(ykc_sp, \"missing arguments\"); }");
    YK_ASSERT_CONTAINS(cSource, "uint8_t");
    assertNoReservedLeadingUnderscoreIdentifiers(cSource);
}
