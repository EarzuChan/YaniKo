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

std::string lowerToDumpWithStd(const std::string& src) {
    std::string err;
    std::string dump = yk::compileWithStdToLirDump(src, &err);
    YK_ASSERT_TRUE(err.empty());
    return dump;
}

} // namespace

YK_TEST(lowering_short_circuit_and_if_expr) {
    const std::string dump = lowerToDump(R"(
internal fun check(a: Boolean, b: Boolean): Int {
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
internal var acc = 0
internal fun main(): Int {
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
internal fun work(n: Int): Int {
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

YK_TEST(lowering_nullable_cast_enum_and_lateinit) {
    const std::string dump = lowerToDump(R"(
internal enum Res {
    None,
    Ok(v: Int)
}
internal class Box {
    internal lateinit var s: String
    internal fun getLen(): Int = s.length
}
internal fun checkOps(a: AnyRef, n: Int?, r: Res): Int {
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

YK_TEST(lowering_closures_and_boxing) {
    const std::string dump = lowerToDump(R"(
internal fun interface Mapper {
    internal fun apply(x: Int): Int
}
internal fun makeAcc(start: Int): () -> Int {
    var acc = start
    return {
        acc += 1
        acc
    }
}
internal fun runSam(m: Mapper, v: Int): Int = m.apply(v)
internal fun main(): Int {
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

YK_TEST(lowering_function_equality_nullable_cast_and_unit) {
    const std::string dump = lowerToDump(R"(
internal interface Animal
internal class Cat : Animal
internal struct Box(internal val fn: (Int) -> Int, internal val u: Unit)
internal fun test(a: Animal, f: (Int) -> Int, optF: ((Int) -> Int)?): String {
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
internal class Res(public val id: Int) : AutoCloseable {
    public override fun close() {}
}

internal enum Ev {
    None,
    Key(k: Int),
    Mouse(x: Int)
}

internal fun main(): Int {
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

    std::string deepIfSrc = "internal fun main(): Int {\n    var x = 0\n";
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

YK_TEST(heap_offset_and_zero_folding_lowering) {
    const std::string src = R"(
internal struct Cell(internal var x: Int, internal var y: Long)
internal class GridHolder {
    internal var mat: InlineArray<InlineArray<Cell, 16>, 64> = zeroed()
    internal var flat: InlineArray<Int, 4096> = zeroed()
}
internal fun rw(h: GridHolder, r: Int, c: Int): Int {
    h.mat[r][c].x = 42
    h.mat[r][c].x += 8
    h.flat[r]++
    return h.mat[r][c].x + h.flat[r]
}
)";
    const std::string dump = lowerToDump(src);
    YK_ASSERT_CONTAINS(dump, "heap.off_field");
    YK_ASSERT_CONTAINS(dump, "heap.off_index");
    YK_ASSERT_CONTAINS(dump, "heap.off_get");
    YK_ASSERT_CONTAINS(dump, "heap.off_set");
    YK_ASSERT_CONTAINS(dump, "heap.off_zero");
    // 验证 rw 函数中不存在整块 InlineArray 中间拷贝或 class.field.get 读取大字段
    size_t rwPos = dump.find("fn ");
    while (rwPos != std::string::npos) {
        size_t nextFn = dump.find("\nfn ", rwPos + 3);
        std::string slice = dump.substr(rwPos, nextFn == std::string::npos ? std::string::npos : nextFn - rwPos);
        if (slice.find("mod.rw(") != std::string::npos) {
            YK_ASSERT_TRUE(slice.find("class.field.get") == std::string::npos);
            YK_ASSERT_TRUE(slice.find("class.field.set") == std::string::npos);
            YK_ASSERT_TRUE(slice.find("array.get") == std::string::npos);
            YK_ASSERT_TRUE(slice.find("array.set") == std::string::npos);
            break;
        }
        rwPos = nextFn;
    }

    const std::string foldDump = lowerToDump(R"(
internal fun fastZero(): InlineArray<Int, 64> = InlineArray<Int, 64> { 0 }
internal fun negZero(): InlineArray<Double, 4> = InlineArray<Double, 4> { -0.0 }
)");
    size_t fPos = foldDump.find("fastZero");
    YK_ASSERT_TRUE(fPos != std::string::npos);
    size_t nPos = foldDump.find("negZero");
    YK_ASSERT_TRUE(nPos != std::string::npos);
    std::string fastBody = foldDump.substr(fPos, nPos - fPos);
    std::string negBody = foldDump.substr(nPos);
    YK_ASSERT_CONTAINS(fastBody, "zero.init");
    YK_ASSERT_TRUE(fastBody.find("arrinit_cond") == std::string::npos);
    YK_ASSERT_CONTAINS(negBody, "arrinit_cond");
}

YK_TEST(array_and_loop_lowering) {
    // 1. Array<Int>(n) { 0 } 零值 Lambda 折叠为直接 RawArrayNew，无循环块
    {
        const std::string dump = lowerToDumpWithStd(R"(
internal fun makeZeroed(n: Int): Array<Int> = Array<Int>(n) { 0 }
internal fun makeNonZero(n: Int): Array<Int> = Array<Int>(n) { it + 1 }
)");
        size_t zPos = dump.find("makeZeroed");
        size_t nzPos = dump.find("makeNonZero");
        YK_ASSERT_TRUE(zPos != std::string::npos && nzPos != std::string::npos);
        std::string zBody = dump.substr(zPos, nzPos - zPos);
        std::string nzBody = dump.substr(nzPos);
        YK_ASSERT_CONTAINS(zBody, "raw_array.new");
        YK_ASSERT_TRUE(zBody.find("while_cond") == std::string::npos);
        YK_ASSERT_TRUE(zBody.find("raw_array.set") == std::string::npos);
        YK_ASSERT_CONTAINS(nzBody, "raw_array.new");
        YK_ASSERT_CONTAINS(nzBody, "raw_array.set");
    }

    // 2. listOf / arrayOf 直接打包成紧凑 Array<T>，无 ArrayList 分配
    {
        const std::string dump = lowerToDumpWithStd(R"(
internal fun packInts(): List<Int> = listOf(10, 20, 30)
internal fun packArr(): Array<Int> = arrayOf(1, 2)
)");
        YK_ASSERT_TRUE(dump.find("ArrayList") == std::string::npos);
        YK_ASSERT_CONTAINS(dump, "raw_array.new");
        YK_ASSERT_CONTAINS(dump, "raw_array.set");
    }

    // 3. Array<T> 与 ArrayList<T> 的 for 循环下标降级（不分配 ListIndexIterator，不走 VCall iterator）
    {
        const std::string dump = lowerToDumpWithStd(R"(
internal struct Inner(internal var x: Int)
internal struct Outer(internal var inner: Inner, internal var y: Int)

internal fun sumArr(a: Array<Int>): Int {
    var s = 0
    for (x in a) {
        s += x
    }
    return s
}

internal fun sumList(l: ArrayList<Int>): Int {
    var s = 0
    for (x in l) {
        s += x
    }
    return s
}

internal fun editHeapArr(a: Array<Outer>, i: Int) {
    a[i].inner.x = 77
}
)");
        size_t aPos = dump.find("sumArr(");
        size_t lPos = dump.find("sumList(");
        size_t ePos = dump.find("editHeapArr(");
        YK_ASSERT_TRUE(aPos != std::string::npos && lPos != std::string::npos && ePos != std::string::npos);
        auto sliceFn = [&](size_t start) {
            size_t end = dump.find("\nfn #", start);
            return (end == std::string::npos) ? dump.substr(start) : dump.substr(start, end - start);
        };
        std::string aBody = sliceFn(aPos);
        std::string lBody = sliceFn(lPos);
        std::string eBody = sliceFn(ePos);

        YK_ASSERT_CONTAINS(aBody, "for_barr_cond");
        YK_ASSERT_CONTAINS(aBody, "raw_array.len");
        YK_ASSERT_CONTAINS(aBody, "raw_array.get");
        YK_ASSERT_TRUE(aBody.find("vcall") == std::string::npos);

        YK_ASSERT_CONTAINS(lBody, "for_list_cond");
        YK_ASSERT_TRUE(lBody.find("ListIndexIterator") == std::string::npos);
        YK_ASSERT_TRUE(lBody.find("vcall") == std::string::npos);

        YK_ASSERT_CONTAINS(eBody, "heap.off_raw_elem");
        YK_ASSERT_CONTAINS(eBody, "heap.off_field");
        YK_ASSERT_CONTAINS(eBody, "heap.off_set");
    }
}

YK_TEST(slice_and_bits_lowering) {
    const std::string dump = lowerToDumpWithStd(R"(
internal fun packVar(vararg xs: Int): Int = xs.size

internal fun sumSlice(s: Slice<Int>, ms: MutableSlice<Int>): Int {
    var acc = 0
    for (v in s) {
        acc += v
    }
    for (v in ms) {
        acc += v
    }
    val k = packVar(*s, *ms)
    return acc + k
}

internal fun bitRoundTrip(f: Float, d: Double): Long {
    val fb = f.toRawBits()
    val ff = Float.fromBits(fb)
    val db = d.toRawBits()
    val dd = Double.fromBits(db)
    return db + dd.toRawBits() + ff.toRawBits().toLong()
}
)");

    size_t sumPos = dump.find("sumSlice(");
    size_t bitPos = dump.find("bitRoundTrip(");
    YK_ASSERT_TRUE(sumPos != std::string::npos && bitPos != std::string::npos);
    auto sliceFn = [&](size_t start) {
        size_t end = dump.find("\nfn #", start);
        return (end == std::string::npos) ? dump.substr(start) : dump.substr(start, end - start);
    };
    std::string sumBody = sliceFn(sumPos);
    YK_ASSERT_CONTAINS(sumBody, "for_slice_cond");
    YK_ASSERT_CONTAINS(sumBody, "raw_array.get");
    YK_ASSERT_TRUE(sumBody.find("SliceIterator") == std::string::npos);
    YK_ASSERT_TRUE(sumBody.find("vcall") == std::string::npos);

    std::string bitBody = sliceFn(bitPos);
    YK_ASSERT_CONTAINS(bitBody, "float.to_bits");
    YK_ASSERT_CONTAINS(bitBody, "float.from_bits");
}
