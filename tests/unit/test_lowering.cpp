#include "common/diagnostic.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "frontend/typechecker.hpp"
#include "lowering/lowering.hpp"
#include "test_framework.hpp"
#include "yaniko/compiler.h"

#include <windows.h>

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

YK_TEST(lowering_deep_nested_use_and_if_within_1mb_stack) {
    // 回归：模拟 Windows 默认 1 MB 栈线程调用编译器，验证深层嵌套 .use 与深层嵌套 if 不会栈溢出
    struct CompileJob {
        const char* src = nullptr;
        size_t len = 0;
        bool okBytecode = false;
        bool okC11 = false;
    };

    auto runOn1MbStack = [](const std::string& src) -> std::pair<bool, bool> {
        CompileJob job{src.data(), src.size(), false, false};
        auto proc = [](LPVOID param) -> DWORD {
            auto* j = static_cast<CompileJob*>(param);
            auto compileOne = [&](YkCompileMode mode) -> bool {
                YkCompileOptions opts{};
                opts.module_name = "deep_stack_test";
                opts.file_path = "deep_stack_test.yk";
                opts.source_utf8 = j->src;
                opts.source_len = j->len;
                opts.mode = mode;
                opts.arch = YK_ARCH_X64;
                YkCompileResult* res = yk_compile(&opts);
                bool ok = (res != nullptr && yk_compile_succeeded(res) != 0);
                yk_compile_result_destroy(res);
                return ok;
            };
            j->okBytecode = compileOne(YK_COMPILE_BYTECODE);
            j->okC11 = compileOne(YK_COMPILE_C11);
            return 0;
        };
        constexpr SIZE_T kDefaultWinStack = 1u * 1024u * 1024u;
        HANDLE th = CreateThread(nullptr, kDefaultWinStack, proc, &job, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        YK_ASSERT_TRUE(th != nullptr);
        WaitForSingleObject(th, INFINITE);
        CloseHandle(th);
        return {job.okBytecode, job.okC11};
    };

    const std::string nestedUseSrc = R"(
class Res(public val id: Int) : AutoCloseable {
    public override fun close() {}
}

enum Ev {
    None,
    Key(k: Int),
    Mouse(x: Int)
}

fun main(): Int {
    var acc = 0
    Res(1).use { r1 ->
        Res(2).use { r2 ->
            Res(3).use { r3 ->
                Res(4).use { r4 ->
                    var i = 0
                    while (i < 2) {
                        var j = 0
                        while (j < 2) {
                            val ev: Ev = Ev.Key(1)
                            when (ev) {
                                is Ev.None -> { acc += 1 }
                                is Ev.Key -> {
                                    when (ev.k) {
                                        1 -> {
                                            if (r1.id > 0) {
                                                if (r2.id > 0) {
                                                    if (r3.id > 0 && r4.id > 0) {
                                                        acc += r1.id + r2.id + r3.id + r4.id
                                                    }
                                                }
                                            }
                                        }
                                        else -> {}
                                    }
                                }
                                is Ev.Mouse -> { acc += ev.x }
                            }
                            j++
                        }
                        i++
                    }
                    0
                }
            }
        }
    }
    return acc
}
)";
    auto [useBcOk, useC11Ok] = runOn1MbStack(nestedUseSrc);
    YK_ASSERT_TRUE(useBcOk);
    YK_ASSERT_TRUE(useC11Ok);

    std::string deepIfSrc = "fun main(): Int {\n    var x = 0\n";
    for (int i = 0; i < 25; ++i) {
        deepIfSrc += "    if (true) {\n";
    }
    deepIfSrc += "    x = x + 1\n";
    for (int i = 0; i < 25; ++i) {
        deepIfSrc += "    }\n";
    }
    deepIfSrc += "    return x\n}\n";
    auto [ifBcOk, ifC11Ok] = runOn1MbStack(deepIfSrc);
    YK_ASSERT_TRUE(ifBcOk);
    YK_ASSERT_TRUE(ifC11Ok);
}
