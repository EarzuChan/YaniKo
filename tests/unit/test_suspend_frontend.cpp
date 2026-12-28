#include "backend/mangler.hpp"
#include "frontend/hir_verify.hpp"
#include "module_support.hpp"

namespace {

yk::HirModule compileSingleWithStd(const std::string& src, yk::DiagnosticEngine& diag) {
    return checkWithStd("app", "app.yk", {{"app", "app.yk", false, true, src}}, diag);
}

void assertCompileFails(const std::string& src, const std::string& expectedSubstr, const char* caseLabel) {
    yk::DiagnosticEngine diag("neg.yk");
    (void)compileSingleWithStd(src, diag);
    if (!diag.hasErrors()) {
        throw yk::test::TestFailure(std::string("expected compile failure for [") + caseLabel + "], but succeeded");
    }
    if (!expectedSubstr.empty()) {
        bool found = false;
        for (const auto& item : diag.items()) {
            if (item.message.find(expectedSubstr) != std::string::npos) {
                found = true;
                break;
            }
        }
        if (!found) {
            std::string got;
            for (const auto& item : diag.items()) {
                got += item.message + "; ";
            }
            throw yk::test::TestFailure(std::string("case [") + caseLabel + "] expected diagnostic containing '" + expectedSubstr + "', got: " + got);
        }
    }
}

void assertCompileOkAndVerified(const std::string& src, const char* caseLabel) {
    yk::DiagnosticEngine diag("pos.yk");
    yk::HirModule mod = compileSingleWithStd(src, diag);
    if (diag.hasErrors()) {
        std::string got;
        for (const auto& item : diag.items()) {
            got += item.message + "; ";
        }
        throw yk::test::TestFailure(std::string("case [") + caseLabel + "] unexpected frontend error: " + got);
    }
    yk::verifyHir(mod, diag, yk::HirChanges{}, true);
    if (diag.hasErrors()) {
        std::string got;
        for (const auto& item : diag.items()) {
            got += item.message + "; ";
        }
        throw yk::test::TestFailure(std::string("case [") + caseLabel + "] unexpected HIR verify error: " + got);
    }
}

} // namespace

YK_TEST(local_class_enclosing_this_growth_safety) {
    // 先检查调用者，解析隐式接收者后再进入本地类的另一方法与接收器 Lambda
    std::string src = R"(
fun runNested(): Int {
    class Outer(val n: Int) {
        fun first(): Int = later(this.run { n })
        fun later(x: Int): Int {
            class Inner { fun value(): Int = x + n }
            return Inner().value()
        }
    }
    return Outer(21).first()
}
)";
    assertCompileOkAndVerified(src, "enclosing_this_growth_safety");
}

YK_TEST(suspend_parser_and_declaration_contracts) {
    // 正向：顶层 / 扩展 / 成员 / override / 局部 fun / 匿名 object 方法 / inline mutating / operator invoke / 函数类型语法
    assertCompileOkAndVerified(R"(
interface AsyncRunner {
    suspend fun step(v: Int): Int
}

fun interface SuspendSam {
    suspend fun invoke(x: Int): Int
}

class Worker : AsyncRunner {
    public override suspend fun step(v: Int): Int {
        __yk_proto_yield()
        return v + 1
    }

    suspend operator fun invoke(x: Int): Int = step(x)
}

struct Counter(var value: Int) {
    inline mutating suspend fun bump(d: Int): Int {
        __yk_proto_yield()
        value = value + d
        return value
    }
}

suspend fun Int.asyncDouble(): Int {
    val tok = __yk_proto_wait_token(7uL)
    return this * 2 + tok.toInt()
}

suspend fun testLocalAndAnon(
    fn1: suspend (Int) -> Int,
    fn2: suspend Worker.(Int) -> Int?,
    fn3: (suspend () -> Int)?
): Int {
    suspend fun localStep(x: Int): Int {
        __yk_proto_yield()
        return x + 10
    }
    val obj = object : AsyncRunner {
        public override suspend fun step(v: Int): Int = localStep(v)
    }
    val w = Worker()
    var c = Counter(5)
    val a = fn1(1)
    val b = w.fn2(2) ?: 0
    val d = if (fn3 != null) fn3() else 0
    val e = obj.step(a + b + d)
    val f = w(e)
    val g = c.bump(f)
    return g.asyncDouble()
}
)",
                               "suspend_decl_positive");

    // 反向：非函数类型与错误括号
    assertCompileFails("fun bad(x: suspend Int) {}", "only modify a function type", "suspend_non_func_type");
    assertCompileFails("fun bad(x: suspend (() -> Int)) {}", "cannot wrap a parenthesized function type", "suspend_wrap_paren_fn");

    // 反向：禁止声明在 ctor / init / 属性 / @Native / @External / @Test / main / 非 inline mutating / 非 invoke operator / typealias
    assertCompileFails("class C { suspend constructor() {} }", "not allowed on constructors", "suspend_ctor");
    assertCompileFails("class C { suspend init {} }", "invalid modifier on 'init' block", "suspend_init");
    assertCompileFails("suspend val x: Int = 1", "invalid modifier on variable declaration", "suspend_global_val");
    assertCompileFails("class C { suspend var x: Int = 1 }", "only allowed on functions", "suspend_member_var");
    assertCompileFails("fun f() { suspend val x = 1 }", "only allowed on functions", "suspend_local_val");
    assertCompileFails("suspend typealias Fn = () -> Unit", "invalid modifier on 'typealias'", "suspend_typealias");
    assertCompileFails("@Native(\"foo\")\nsuspend fun foo()", "cannot be marked 'suspend'", "suspend_native");
    assertCompileFails("@External(\"kernel32.dll\")\nsuspend fun foo()", "cannot be marked 'suspend'", "suspend_external");
    assertCompileOkAndVerified("annotation class Test\n@Test\nsuspend fun t() {}", "user_annotation_identity");
    assertCompileFails("suspend fun main() {}", "cannot be marked 'suspend'", "suspend_main");
    assertCompileFails("struct S(var x: Int) { mutating suspend fun f() {} }", "non-inline 'mutating' function", "suspend_mutating_non_inline");
    assertCompileFails("class C { suspend operator fun plus(o: C): C = this }", "'suspend' operator function is only allowed for 'invoke'", "suspend_operator_plus");
}

YK_TEST(suspend_calling_contract_and_propagation) {
    // 正向：inline 高阶透传 + AutoCloseable.use 非局部 return + 函数引用 + SAM + 泛型 + ?.invoke
    assertCompileOkAndVerified(R"(
class Res : AutoCloseable {
    public override fun close() {}
}

fun interface AsyncAction {
    suspend fun invoke(x: Int): Int
}

inline fun <T> inlineRun(block: () -> T): T = block()

suspend fun leaf(x: Int): Int {
    __yk_proto_yield()
    return x + 1
}

suspend fun <T> genericSuspend(x: T): T {
    __yk_proto_yield()
    return x
}

class Holder {
    suspend fun m(x: Int): Int = leaf(x)
    suspend fun <T> gm(x: T): T = genericSuspend(x)
}

suspend fun caller(optFn: (suspend () -> Int)?): Int {
    val a = inlineRun {
        val v = leaf(10)
        genericSuspend(v)
    }
    val sam: AsyncAction = AsyncAction { x -> leaf(x) }
    val samRef: AsyncAction = AsyncAction(::leaf)
    val fRef: suspend (Int) -> Int = ::leaf
    val h = Holder()
    val mRef: suspend (Int) -> Int = h::m
    val gmRef: suspend (Int) -> Int = h::gm
    val tRef: suspend (Holder, Int) -> Int = Holder::m
    val b = sam.invoke(a) + samRef.invoke(1) + fRef(2) + mRef(3) + gmRef(4) + tRef(h, 5)
    val c = optFn?.invoke() ?: 0
    val res = Res()
    res.use { _ ->
        val d = leaf(b + c)
        if (d > 0) {
            return d
        }
    }
    return 0
}
)",
                               "suspend_call_propagation_positive");

    // 反向：非 suspend 上下文中调用（含 main / init / ctor / 全局初始化 / getter / 普通 fun）
    assertCompileFails("suspend fun s() {}\nfun f() { s() }", "only allowed from a suspend function", "call_from_normal_fun");
    assertCompileFails("suspend fun s() {}\nfun main() { s() }", "only allowed from a suspend function", "call_from_main");
    assertCompileFails("suspend fun s(): Int = 1\nval g: Int = s()", "only allowed from a suspend function", "call_from_global_init");
    assertCompileFails("suspend fun s() {}\nclass C { init { s() } }", "only allowed from a suspend function", "call_from_init");
    assertCompileFails("suspend fun s(): Int = 1\nclass C(val x: Int = s())\nfun make() = C()", "only allowed from a suspend function", "call_from_ctor_default");
    assertCompileFails("suspend fun s(): Int = 1\nclass C { val p: Int get() = s() }", "only allowed from a suspend function", "call_from_getter");
    assertCompileFails("fun f() { __yk_proto_yield() }", "only allowed from a suspend function", "builtin_yield_non_suspend");
    assertCompileFails("fun f() { val x = __yk_proto_wait_token(1uL) }", "only allowed from a suspend function", "builtin_wait_non_suspend");

    // 反向：defer 与 defer + inline lambda 禁止挂起调用
    assertCompileFails("suspend fun s() {}\nsuspend fun f() { defer { s() } }", "not allowed inside 'defer'", "call_in_defer");
    assertCompileFails("inline fun runIt(b: () -> Unit) { b() }\nsuspend fun s() {}\nsuspend fun f() { defer { runIt { s() } } }", "not allowed inside 'defer'", "call_in_defer_inline");

    // 反向：noinline / crossinline 不能透传 suspend 上下文
    assertCompileFails("inline fun runNo(noinline b: () -> Unit) { b() }\nsuspend fun s() {}\nsuspend fun f() { runNo { s() } }", "only allowed from a suspend function", "noinline_blocks_suspend");
    assertCompileFails("inline fun runCross(crossinline b: () -> Unit) { b() }\nsuspend fun s() {}\nsuspend fun f() { runCross { s() } }", "only allowed from a suspend function", "crossinline_blocks_suspend");

    // 反向：suspend 与非 suspend 严格隔离（无隐式转换 / FFI 回调拒绝 / 重载冲突 / override 匹配 / 函数引用匹配）
    assertCompileFails("suspend fun f(cb: () -> Unit) {}\nsuspend fun g() { val s: suspend () -> Unit = {}; f(s) }", "argument type mismatch", "no_implicit_conv_susp_to_non");
    assertCompileFails("fun f(cb: suspend () -> Unit) {}\nfun g() { val s: () -> Unit = {}; f(s) }", "argument type mismatch", "no_implicit_conv_non_to_susp");
    assertCompileFails("import std.ffi.*\nfun f() { val s: suspend () -> Unit = {}; val _ = nativeCallback(s) }", "does not support 'suspend' function types", "ffi_native_callback_rejects_suspend");
    assertCompileFails("import std.ffi.*\nfun f() { val s: suspend () -> Unit = {}; val _ = tryNativeCallback(s) }", "does not support 'suspend' function types", "ffi_try_native_callback_rejects_suspend");
    assertCompileFails("suspend fun dup() {}\nfun dup() {}", "conflicting overloads", "q1_overload_collision");
    assertCompileFails("suspend fun <T> dup(x: T): T = x\nfun <U> dup(x: U): U = x", "conflicting overloads", "generic_overload_collision");
    assertCompileFails("interface I { suspend fun m() }\nclass C : I { public override fun m() {} }", "cannot override suspend", "override_non_suspend_for_suspend");
    assertCompileFails("interface I { fun m() }\nclass C : I { public override suspend fun m() {} }", "cannot override non-suspend", "override_suspend_for_non_suspend");
    assertCompileFails("fun plain() {}\nsuspend fun f() { val g: suspend () -> Unit = ::plain }", "no matching overload for function reference", "funcref_non_to_suspend");
    assertCompileFails("suspend fun susp() {}\nfun f() { val g: () -> Unit = ::susp }", "no matching overload for function reference", "funcref_suspend_to_non");
}

YK_TEST(suspend_plugin_declaration_and_nested_signatures) {
    const std::string source = R"(
fun plain(f: () -> Int): Int = f()
suspend fun inspect(first: () -> Int, next: suspend (Int) -> Int, f: (suspend () -> Int)?, g: () -> suspend () -> Int): Int = next(first())
)";
    auto inspect = [](const YkPluginApi* api, YkPluginContext pass, void*) -> int {
        unsigned checked = 0;
        for (size_t i = 0; i < api->count(pass, 0); ++i) {
            auto fn = api->child(pass, 0, i);
            YkNodeInfo info{};
            if (!api->inspect(pass, fn, &info))
                return 0;
            if (info.kind != YK_NODE_FUNCTION || info.is_dependency)
                continue;
            bool suspends = std::string_view(info.name) == "inspect";
            if (!!(info.bits & YK_CORO_FUNCTION_SUSPEND) != suspends || std::string_view(info.type_name) != "Int")
                return api->error(pass, fn, "inconsistent declaration");
            const char* expected[] = {"()->Int", "suspend (Int)->Int", "(suspend ()->Int)?", "()->suspend ()->Int"};
            size_t param = 0;
            for (size_t j = 0; j < info.child_count; ++j) {
                YkNodeInfo item{};
                if (!api->inspect(pass, api->child(pass, fn, j), &item))
                    return 0;
                if (item.kind == YK_NODE_PARAMETER && (param >= std::size(expected) || std::string_view(item.type_name) != expected[param++]))
                    return api->error(pass, fn, "inconsistent function parameter");
            }
            if (param != (suspends ? 4u : 1u))
                return 0;
            ++checked;
        }
        return checked == 2;
    };
    YkPluginPass pass{YK_PLUGIN_ABI_VERSION, "contract", "inspect", inspect, nullptr};
    YkSourceFile file{"Inspect.yk", source.data(), source.size()};
    YkCompileModuleOptions options{"inspect", &file, 1, nullptr, 0, YK_COMPILE_BYTECODE, YK_ARCH_X64};
    std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> result(yk_compile_with_plugins(&options, &pass, 1), yk_compile_result_destroy);
    YK_ASSERT_TRUE(result);
    if (!yk_compile_succeeded(result.get()))
        throw test::TestFailure(yk_compile_diag_at(result.get(), 0)->message);
}

YK_TEST(suspend_hir_rejects_inconsistent_bindings) {
    yk::DiagnosticEngine diag("app.yk");
    auto mod = compileSingleWithStd(R"(
interface Job { suspend fun apply(): Int }
class Worker : Job { public override suspend fun apply(): Int = 3 }
suspend fun test(job: Job): Int {
    suspend fun local(): Int = job.apply()
    val ref: suspend () -> Int = ::local
    return ref()
}
)",
                                    diag);
    YK_ASSERT_TRUE(!diag.hasErrors() && yk::verifyHir(mod, diag));
    bool checkedLocal = false;
    for (auto& contract : mod.localContracts) {
        if (!contract.isSuspend)
            continue;
        contract.isSuspend = false;
        yk::DiagnosticEngine bad("local.yk");
        YK_ASSERT_FALSE(yk::verifyHir(mod, bad));
        contract.isSuspend = true;
        checkedLocal = true;
    }
    YK_ASSERT_TRUE(checkedLocal);
    bool checkedSlot = false;
    for (auto& [hash, slots] : mod.interfaceSlots) {
        for (auto& contract : slots) {
            if (!contract.isSuspend)
                continue;
            contract.isSuspend = false;
            yk::DiagnosticEngine bad("slot.yk");
            YK_ASSERT_FALSE(yk::verifyHir(mod, bad));
            contract.isSuspend = true;
            checkedSlot = true;
        }
    }
    YK_ASSERT_TRUE(checkedSlot);
    mod.usesSuspend = false;
    yk::DiagnosticEngine badFormat("format.yk");
    YK_ASSERT_FALSE(yk::verifyHir(mod, badFormat));
}

YK_TEST(suspend_boundaries_and_inline_proof) {
    assertCompileOkAndVerified(R"(
fun yield(): Int = 1
fun async(x: Int): Int = x
fun await(x: Int): Int = x
fun plain(): Int = await(async(yield()))
fun plainOptional(f: (() -> Int)?): Int = if (f != null) f() else 0
typealias Pending = suspend () -> Int
fun wrap(f: () -> Int): Pending = { f() }
suspend fun consume(f: Pending): Int = f()
inline fun direct(block: () -> Int): Int = block()
inline fun forwarded(block: () -> Int): Int = direct(block)
suspend fun run(): Int = forwarded { consume(wrap(::plain)) }
)",
                               "explicit_wrapper_and_identifiers");
    assertCompileFails("suspend fun leaf() {}\nsuspend fun bad() { val f = { leaf() } }", "only allowed from a suspend", "bare_lambda");
    assertCompileFails("suspend fun leaf() {}\nobject O { init { leaf() } }", "only allowed from a suspend", "singleton_init");
    assertCompileFails("suspend fun leaf() {}\nsuspend fun bad() { fun nested() { leaf() } }", "only allowed from a suspend", "local_boundary");
    assertCompileFails("fun bad(f: suspend Int.() -> Int): Int = 1.f()", "only allowed from a suspend", "receiver_boundary");
    assertCompileFails("fun bad(f: (suspend () -> Int)?): Int = f?.invoke() ?: 1", "only allowed from a suspend", "safe_call_boundary");
    assertCompileFails("interface I { suspend fun run() }\nfun bad(i: I) { i.run() }", "only allowed from a suspend", "interface_boundary");
    assertCompileFails("interface I { suspend fun run() }\ninterface J { fun run() }\ninterface Bad : I, J", "incompatible inherited suspend", "multiple_inheritance");
    assertCompileFails("inline fun late(b: () -> Unit) { defer { b() } }\nsuspend fun bad() { late { __yk_proto_yield() } }", "inside 'defer'", "deferred_invocation");
    assertCompileFails(R"(inline fun late(b: () -> Unit) { defer { b() } }
inline fun relay(b: () -> Unit) { late(b) }
inline suspend fun empty() {}
suspend fun bad() { relay { empty() } })",
                       "inside 'defer'", "transitive_inline_leaf_erased");
    assertCompileFails("fun bad(f: (suspend () -> Int)?): Int = f()", "nullable function", "unchecked_nullable");
    assertCompileFails("inline fun escape(b: () -> Unit): () -> Unit = { b() }\nsuspend fun bad() { escape { __yk_proto_yield() } }", "cannot capture inline", "escape");
    assertCompileFails("@Native(\"f\")\nfun f(x: suspend () -> Int)", "suspend function types", "native_suspend_parameter");
    assertCompileFails("@Native(\"f\")\nfun f(): (() -> (suspend () -> Int)?)", "suspend function types", "native_nested_suspend_result");
    assertCompileFails("class Bad { suspend fun hashCode(): Int = 0 }", "object protocol", "base_contract");
    assertCompileFails("suspend suspend fun bad() {}", "duplicate 'suspend'", "duplicate_modifier");
}

YK_TEST(suspend_reference_overload_selection) {
    assertCompileOkAndVerified(R"(
fun choose(f: () -> Int): Int = 1
fun choose(f: suspend () -> Int): String = "suspend"
fun plain(): Int = 0
suspend fun paused(): Int = 1

class Actions {
    fun read(): Int = 0
    suspend fun load(): Int = 1
}

fun verify(actions: Actions): Int {
    fun local(): Int = 0
    suspend fun asyncLocal(): Int = 1
    val a: Int = choose(::plain)
    val b: String = choose(::paused)
    val c: Int = choose(::local)
    val d: String = choose(::asyncLocal)
    val e: Int = choose(actions::read)
    val f: String = choose(actions::load)
    return a + b.length + c + d.length + e + f.length
}
)",
                               "reference_overload_selection");
    assertCompileFails(R"(
fun choose(f: () -> Int): Int = 1
fun choose(f: suspend () -> Int): Int = 2
fun test(): Int = choose { 0 }
)",
                       "ambiguity", "lambda_still_ambiguous");
}

YK_TEST(suspend_read_only_capture_smart_cast) {
    assertCompileOkAndVerified(R"(
suspend fun read(init: String?): Int {
    var value: String? = init
    val reader = { value?.length ?: 0 }
    val shadow = {
        var value: String? = init
        value = null
    }
    if (value != null) {
        val size = value.length
        __yk_proto_yield()
        shadow()
        return size + value.length + reader()
    }
    return 0
}
)",
                               "read_only_capture");
    assertCompileFails(R"(
fun changed(init: String?): Int {
    var value: String? = init
    val reader = { value?.length ?: 0 }
    if (value != null) {
        value = null
        return value.length
    }
    return reader()
}
)",
                       "String?", "assignment_invalidates_read_only_capture");
    assertCompileFails(R"(
fun shared(init: String?): Int {
    var value: String? = init
    val clear = { value = null }
    val reader = { value?.length ?: 0 }
    if (value != null) {
        clear()
        return value.length
    }
    return reader()
}
)",
                       "String?", "writer_and_reader_share_capture");
}

YK_TEST(suspend_smart_cast_and_hir_inliner_verify) {
    // 正向：不可变 val（即使被闭包捕获）与未被捕获的可变 var 在跨挂起点后保持智能转换
    assertCompileOkAndVerified(R"(
suspend fun step(): Int {
    __yk_proto_yield()
    return 1
}

suspend fun keepSmartCasts(v: String?): Int {
    val capVal: String? = v
    val reader = { capVal?.length ?: 0 }
    var localVar: String? = v
    if (capVal == null || localVar == null) {
        return reader()
    }
    val x = step()
    return capVal.length + localVar.length + x + reader()
}
)",
                               "q3_smart_cast_retained");

    // 反向：被闭包捕获的可变 var 跨越挂起点不保持智能转换
    assertCompileFails(R"(
suspend fun step() { __yk_proto_yield() }
suspend fun badCapturedVar(init: String?): Int {
    var capVar: String? = init
    val mutator = { capVar = null }
    if (capVar != null) {
        step()
        return capVar.length
    }
    mutator()
    return 0
}
)",
                       "String?", "q3_captured_var_not_smart_cast");

    // 内联保留唯一左值，写回与普通调用共用后续降级
    yk::DiagnosticEngine diag("inliner.yk");
    yk::HirModule mod = compileSingleWithStd(R"(
struct Box(var n: Int) {
    public inline mutating fun add(x: Int) {
        n = n + x
    }
}

suspend fun runBox(): Int {
    val b = arrayOf(Box(10))
    b[0].add(5)
    __yk_proto_yield()
    return b[0].n
}
)",
                                             diag);
    YK_ASSERT_FALSE(diag.hasErrors());
    yk::verifyHir(mod, diag, yk::HirChanges{}, true);
    YK_ASSERT_FALSE(diag.hasErrors());

    bool sawSuspendFn = false;
    bool sawReceiver = false;
    bool sawSuspendCall = false;
    yk::walkHir(mod, [&]<class N>(const N& node) {
        if constexpr (std::is_same_v<N, yk::HirFunction>) {
            if (node.name == "runBox") {
                sawSuspendFn = node.isSuspend;
            }
        } else if constexpr (std::is_same_v<N, yk::HirExpr>) {
            if (node.kind == yk::HirExpr::Kind::InlineBlock && node.isMutatingCall) {
                sawReceiver = true;
                YK_ASSERT_TRUE(node.inlineReceiverLocal != yk::INVALID_LIR_ID);
                YK_ASSERT_EQ(node.mutatingLValue.steps.size(), 1u);
                YK_ASSERT_TRUE(node.mutatingLValue.steps[0].indexExpr != nullptr);
            }
            if (mod.suspends(node, mod.types)) {
                sawSuspendCall = true;
            }
        }
        return true;
    });
    YK_ASSERT_TRUE(sawSuspendFn);
    YK_ASSERT_TRUE(sawReceiver);
    YK_ASSERT_TRUE(sawSuspendCall);

    // 合成非法 HIR：非 suspend HirFunction 中调用挂起函数，verifyHir(expanded=true) 应拒绝
    {
        yk::DiagnosticEngine vdiag("verify_bad_fn.yk");
        yk::HirModule badMod;
        badMod.usesSuspend = true;
        yk::HirFunction callee;
        callee.id = 0u;
        callee.name = "susp";
        callee.isSuspend = true;
        callee.returnType = badMod.types.unitType();
        badMod.functions.push_back(std::move(callee));

        yk::HirFunction caller;
        caller.id = 1u;
        caller.name = "normal";
        caller.isSuspend = false;
        caller.returnType = badMod.types.unitType();
        auto call = std::make_unique<yk::HirExpr>();
        call->kind = yk::HirExpr::Kind::Call;
        call->symbolId = 0u;
        call->type = badMod.types.unitType();
        caller.body = std::move(call);
        badMod.functions.push_back(std::move(caller));

        YK_ASSERT_FALSE(yk::verifyHir(badMod, vdiag, yk::HirChanges{}, true));
    }

    // 合成非法 HIR：Defer 中调用挂起函数，verifyHir 应拒绝
    {
        yk::DiagnosticEngine vdiag("verify_bad_defer.yk");
        yk::HirModule badMod;
        badMod.usesSuspend = true;
        yk::HirFunction callee;
        callee.id = 0u;
        callee.name = "susp";
        callee.isSuspend = true;
        callee.returnType = badMod.types.unitType();
        badMod.functions.push_back(std::move(callee));

        yk::HirFunction caller;
        caller.id = 1u;
        caller.name = "suspCaller";
        caller.isSuspend = true;
        caller.returnType = badMod.types.unitType();
        auto defBlk = std::make_unique<yk::HirExpr>();
        defBlk->kind = yk::HirExpr::Kind::Block;
        defBlk->type = badMod.types.unitType();
        auto call = std::make_unique<yk::HirExpr>();
        call->kind = yk::HirExpr::Kind::Call;
        call->symbolId = 0u;
        call->type = badMod.types.unitType();
        auto callStmt = std::make_unique<yk::HirStmt>();
        callStmt->kind = yk::HirStmt::Kind::Expr;
        callStmt->expr = std::move(call);
        defBlk->stmts.push_back(std::move(callStmt));

        auto defStmt = std::make_unique<yk::HirStmt>();
        defStmt->kind = yk::HirStmt::Kind::Defer;
        defStmt->body = std::move(defBlk);
        auto outerBlk = std::make_unique<yk::HirExpr>();
        outerBlk->kind = yk::HirExpr::Kind::Block;
        outerBlk->type = badMod.types.unitType();
        outerBlk->stmts.push_back(std::move(defStmt));
        caller.body = std::move(outerBlk);
        badMod.functions.push_back(std::move(caller));

        YK_ASSERT_FALSE(yk::verifyHir(badMod, vdiag, yk::HirChanges{}, true));
    }
}

YK_TEST(suspend_types_mangler_and_yklib_v1_isolation) {
    // 1. TypeTable / Mangler / SymTypeTable 基础不变量
    yk::TypeTable tt;
    yk::TypeId i32 = tt.intType();
    yk::TypeId plainFn = tt.internFunction({i32}, i32, false, false);
    yk::TypeId suspFn = tt.internFunction({i32}, i32, false, true);
    YK_ASSERT_TRUE(plainFn != suspFn);
    YK_ASSERT_FALSE(tt.isSubtype(plainFn, suspFn));
    YK_ASSERT_FALSE(tt.isSubtype(suspFn, plainFn));
    YK_ASSERT_EQ(tt.nameOf(suspFn), std::string("suspend (Int) -> Int"));
    YK_ASSERT_EQ(tt.hostTypeSigOf(plainFn), std::string("Fn(Int)->Int"));
    YK_ASSERT_EQ(tt.hostTypeSigOf(suspFn), std::string("SuspendFn(Int)->Int"));
    YK_ASSERT_EQ(tt.nameOf(tt.internNullable(suspFn)), std::string("(suspend (Int) -> Int)?"));

    const auto maybeInt = tt.internNullable(i32);
    const auto optionalFn = tt.internNullable(plainFn);
    const auto optionalResult = tt.internFunction({i32}, maybeInt);
    YK_ASSERT_EQ(tt.nameOf(optionalFn), std::string("((Int) -> Int)?"));
    YK_ASSERT_EQ(tt.nameOf(optionalResult), std::string("(Int) -> Int?"));
    const auto consumeOptionalFn = tt.internFunction({optionalFn}, i32);
    const auto consumeOptionalResult = tt.internFunction({optionalResult}, i32);
    YK_ASSERT_TRUE(tt.get(consumeOptionalFn).typeHash != tt.get(consumeOptionalResult).typeHash);
    YK_ASSERT_TRUE(tt.get(consumeOptionalFn).mangleName != tt.get(consumeOptionalResult).mangleName);
    YK_ASSERT_TRUE(tt.contextSigOf(consumeOptionalFn) != tt.contextSigOf(consumeOptionalResult));
    const auto nullableResult = tt.internFunction({i32}, maybeInt, false, true);
    YK_ASSERT_TRUE(tt.get(tt.internNullable(suspFn)).mangleName != tt.get(nullableResult).mangleName);
    const auto nested = tt.internFunction({}, suspFn);
    const auto nestedResult = tt.internFunction({}, nullableResult);
    YK_ASSERT_TRUE(tt.get(tt.internNullable(nested)).mangleName != tt.get(nestedResult).mangleName);

    const auto returnsFn = tt.internFunction({i32}, tt.internNullable(plainFn), false, true);
    const auto returnsFnOfNullable = tt.internFunction({i32}, tt.internFunction({i32}, maybeInt), false, true);
    YK_ASSERT_TRUE(tt.get(returnsFn).mangleName != tt.get(returnsFnOfNullable).mangleName);
    YK_ASSERT_TRUE(tt.get(returnsFn).typeHash != tt.get(returnsFnOfNullable).typeHash);
    YK_ASSERT_TRUE(tt.nameOf(returnsFn) != tt.nameOf(returnsFnOfNullable));

    std::string mPlain = yk::mangleFuncSymbol("m", "m", "f", {plainFn}, tt, false);
    std::string mSusp = yk::mangleFuncSymbol("m", "m", "f", {suspFn}, tt, false);
    YK_ASSERT_TRUE(mPlain != mSusp);
    YK_ASSERT_TRUE(mSusp.find("FS1_") != std::string::npos);

    yk::SymTypeTable st;
    yk::SymTypeId si32 = st.internConcreteLeaf(i32);
    yk::SymTypeId sPlain = st.internFunction(false, {si32}, si32, false);
    yk::SymTypeId sSusp = st.internFunction(false, {si32}, si32, true);
    YK_ASSERT_TRUE(sPlain != sSusp);
    YK_ASSERT_EQ(st.format(sSusp, true, tt, {}), tt.logicalTypeKey(suspFn, true));
    YK_ASSERT_TRUE(st.format(sPlain, true, tt, {}) != st.format(sSusp, true, tt, {}));

    // v1 不能保存挂起契约，禁止连同实验切片混装
    TempDirGuard tmp("coroutine_yklib");
    fs::path dir = tmp.dir / "lib";
    writeLfFile(dir / "yaniko.module.yaml", "name: susplib\nversion: 1.0.0\ntargets: [x64]\n");
    writeLfFile(dir / "src/Lib.yk", "namespace susplib\npublic fun ready(): Int = 1\npublic suspend fun step(x: Int): Int = x + 1\n");
    const auto consumer = tmp.dir / "consumer";
    writeLfFile(consumer / "yaniko.module.yaml", "name: consumer\nversion: 1.0.0\ntargets: [x64]\ndependencies:\n    susplib: ../lib\n");
    writeLfFile(consumer / "src/Main.yk", "import susplib.ready\npublic fun read(): Int = ready()\n");
    const auto exe = fs::path(YK_DEFAULT_BIN_DIR) / "yani.exe";
    for (const auto& project : {dir, consumer}) {
        const auto out = tmp.dir / (project.filename().wstring() + L".yklib");
        auto result = runCmdCapture(L"\"" + exe.wstring() + L"\" pack \"" + project.wstring() + L"\" --out \"" + out.wstring() + L"\"");
        YK_ASSERT_TRUE(result.exitCode != 0);
        YK_ASSERT_CONTAINS(result.err + result.out, "experimental suspend contracts");
        YK_ASSERT_FALSE(fs::exists(out));
    }
}

YK_TEST(suspend_nested_values_stay_off_ordinary_host_exports) {
    yk::DiagnosticEngine diag("host.yk");
    auto mod = compileSingleWithStd(R"(
public struct Packet(public val action: suspend () -> Int)
public class Service {
    public fun factory(): suspend () -> Int = { 7 }
    public fun ready(): Int = 1
}
public fun make(): Packet = Packet { 1 }
public fun nested(f: () -> suspend () -> Int): Int = 7
public fun ready(): Int = 1
)",
                                    diag);
    if (diag.hasErrors())
        throw yk::test::TestFailure(diag.items().front().message);
    bool ready = false, member = false;
    for (const auto& f : mod.hostExportFuncs) {
        YK_ASSERT_TRUE(f.shortName != "make" && f.shortName != "nested");
        ready |= f.shortName == "ready";
    }
    for (const auto& type : mod.hostTypeContracts) {
        YK_ASSERT_TRUE(!type.qualifiedName.ends_with("Packet"));
        for (const auto& m : type.methods) {
            YK_ASSERT_TRUE(m.name != "factory");
            member |= m.name == "ready";
        }
    }
    YK_ASSERT_TRUE(ready && member);
    assertCompileFails(R"(@Native("test.nested")
fun bad(f: () -> suspend () -> Int))",
                       "cannot cross the native boundary", "native_nested_suspend");
}

YK_TEST(suspend_shared_generic_recheck_preserves_function_boundaries) {
    const std::string lib = "namespace lib\npublic fun <T> echo(x: T): T = x\n";
    YkSourceFile source{"Lib.yk", lib.data(), lib.size()};
    YkCompileModuleOptions provider{"lib", &source, 1u, nullptr, 0u, YK_COMPILE_BYTECODE, YK_ARCH_X64};
    auto compile = [](const YkCompileModuleOptions& options) {
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> result(yk_compile_module(&options), yk_compile_result_destroy);
        YK_ASSERT_TRUE(result != nullptr);
        if (!yk_compile_succeeded(result.get()))
            throw yk::test::TestFailure(yk_compile_diag_at(result.get(), 0u)->message);
        return result;
    };
    auto dep = compile(provider);
    YkDepModule module{"lib", 1, &source, 1u};
    // 普通和挂起函数都可嵌套。各个问号的归属必须在依赖去重和重验中一致
    const std::vector<std::string> types = {"() -> Int?",
                                            "(() -> Int)?",
                                            "suspend () -> Int?",
                                            "(suspend () -> Int)?",
                                            "() -> (suspend () -> Int)?",
                                            "() -> suspend () -> Int?",
                                            "(() -> suspend () -> Int)?",
                                            "(suspend () -> Int) -> (suspend () -> Int)?",
                                            "suspend (Int) -> (() -> Int)?",
                                            "suspend (Int) -> () -> Int?",
                                            "suspend String.(Int) -> Int?",
                                            "(suspend String.(Int) -> Int)?"};
    std::string app = "import lib.echo\n";
    for (size_t i = 0; i < types.size(); ++i) {
        const auto index = std::to_string(i);
        const auto alias = "Fn" + index;
        app += "typealias " + alias + " = " + types[i] + "\n";
        app += "fun run" + index + "(x: " + alias + "): " + alias + " = echo<" + alias + ">(x)\n";
    }
    YkSourceFile consumer{"App.yk", app.data(), app.size()};
    auto result = compile({"app", &consumer, 1u, &module, 1u, YK_COMPILE_BYTECODE, YK_ARCH_X64});
    const auto& probes = compileResultPlan(*result).sharedGenericCallDeps;
    YK_ASSERT_EQ(probes.size(), types.size());
    const std::vector<SharedVerifyDepInput> deps{{"lib", true, {{"Lib.yk", lib}}, dep.get()}};
    std::string reason;
    if (!verifySharedGenericDeps("app", {{"App.yk", app}}, deps, probes, reason))
        throw yk::test::TestFailure(reason);
}

YK_TEST(suspend_generic_property_call_uses_view_type) {
    const std::string holder = "class Holder<T>(var value: T)\n";
    assertCompileOkAndVerified(holder + R"(
fun plain(h: Holder<() -> Int>): Int = h.value()
suspend fun run(h: Holder<suspend () -> Int>): Int {
    h.value = {
        __yk_proto_yield()
        4
    }
    return h.value()
}
suspend fun optional(h: Holder<(suspend () -> Int)?>): Int = h.value?.invoke() ?: 0
)",
                               "callable_property");
    assertCompileFails(holder + "fun bad(h: Holder<suspend () -> Int>): Int = h.value()", "only allowed from a suspend", "suspend_generic_property");
    assertCompileFails(holder + "suspend fun bad(h: Holder<(suspend () -> Int)?>): Int = h.value()", "nullable function property", "nullable_generic_property");
}
