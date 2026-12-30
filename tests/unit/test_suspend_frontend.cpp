#include "backend/mangler.hpp"
#include "frontend/hir_verify.hpp"
#include "module_support.hpp"

namespace {

yk::HirModule compileSingleWithStd(const std::string& src, yk::DiagnosticEngine& diag) {
    return checkWithStd("app", "app.yk", {{"app", "app.yk", false, true, src}}, diag);
}

void assertCompileFails(const std::string& src, const std::string& expectedSubstr, const std::string& caseLabel) {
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
internal fun runNested(): Int {
    class Outer(internal val n: Int) {
        internal fun first(): Int = later(this.run { n })
        internal fun later(x: Int): Int {
            class Inner { internal fun value(): Int = x + n }
            return Inner().value()
        }
    }
    return Outer(21).first()
}
)";
    assertCompileOkAndVerified(src, "enclosing_this_growth_safety");
}

YK_TEST(language_sealed_generic_declarations) {
    const std::string free = R"(
sealed interface Event
class Fixed : Event
class Message<T>(val value: T) : Event
)";
    const std::string classify = "fun classify(e: Event): Int = when (e) { is Fixed -> 0; is Message<Int> -> 1 }\n";
    const std::string other = "fun other(): Event = Message<String>(\"hi\")\n";
    for (const auto& src : {free + classify, free + other + classify, free + classify + other})
        assertCompileFails(src, "non-exhaustive", "unbound_parameter");
    assertCompileFails("sealed interface Tag\nobject Known : Tag\nfun f(t: Tag): Int = when (t) { Known -> 1 }\nfun g(): Tag { class Local : Tag\nreturn Local() }", "non-exhaustive", "local_child");
    assertCompileOkAndVerified("sealed interface Tag<T>\nclass Known : Tag<Int>\nclass Ref<T : AnyRef> : Tag<T>\nfun f(t: Tag<Int>): Int = when (t) { is Known -> 1 }", "bound_excludes_child");
    assertCompileFails(free + "fun only(e: Event): Int = when (e) { is Fixed -> 0 }", "non-exhaustive", "uninstantiated_child");
    assertCompileFails("import std.coroutines.*\nfun inspect(j: Job): Int = when (j) { is Deferred<Int> -> 1 }", "non-exhaustive", "job");
    assertCompileOkAndVerified(R"(
sealed interface Event<T>
sealed interface Data<T> : Event<T>
class Message<T>(val value: T) : Data<T>
class Text : Event<String>
fun classify(e: Event<Int>): Int = when (e) { is Message<Int> -> 1 }
fun whole(e: Event<Int>): Int = when (e) { is Data<Int> -> 1 }
)",
                               "exact_argument");

    const std::string header = "sealed interface Event<T>\nclass Message<T>(val payload: T) : ";
    const std::string init = R"(
class Output(e: Event<Int>) {
    val value: Int
    init {
        when (e) {
            is Message<Int> -> { value = e.payload }
        }
    }
}
)";
    assertCompileOkAndVerified(header + "Event<T>" + init, "sealed_initialized");
    assertCompileFails(header + "Event<Int>" + init, "must be initialized", "free_parameter_uninitialized");
    assertCompileOkAndVerified("fun f(): Int {\n    sealed interface LocalTag\n    class Only : LocalTag\n    val t: LocalTag = Only()\n    return when (t) { is Only -> 1 }\n}", "local_sealed_exhaustive");
    assertCompileFails("fun f(): Int {\n    sealed interface LocalTag\n    class A : LocalTag\n    class B : LocalTag\n    val t: LocalTag = A()\n    return when (t) { is A -> 1 }\n}", "non-exhaustive", "local_sealed_non_exhaustive");
}

YK_TEST(language_property_permissions) {
    const std::string box = R"(
class Box(private var code: Int) {
    var count: Int = 0
        private set
    fun read(): Int = code
    fun update() { count = code }
}
)";
    const std::string inherited = R"(
interface Hidden {
    private val secret: Int get() = 7
    var n: Int
        get() = 0
        private set(value) {}
}
class Holder : Hidden
)";
    assertCompileFails(inherited + "fun f(): Int = Holder().secret", "private property", "inherited_getter");
    assertCompileFails(inherited + "fun f(h: Holder) { h.n = 1 }", "setter is private", "inherited_setter");
    assertCompileOkAndVerified(inherited + "fun f(): Int = Holder().n", "inherited_read");
    assertCompileOkAndVerified(R"(
interface Visible {
    @PublishedApi internal val code: Int get() = 5
}
class Impl : Visible
inline fun read(x: Visible): Int = x.code
inline fun readImpl(x: Impl): Int = x.code
)",
                               "published_interface_property");
    for (const auto& expr : {"code", "this.code"})
        assertCompileFails(box + "fun Box.peek(): Int = " + expr, "private property", "extension_read");
    assertCompileOkAndVerified("class Box<T>(val value: T) { val Int.item: T get() = value\n fun read(): T = 1.item }\nfun f(): String = Box<String>(\"x\").read()", "generic_member_extension");
    assertCompileFails(box + "fun f(box: Box) { box.run { code = 1 } }", "private property", "receiver_write");
    assertCompileFails(box + "fun Box.inc() { count += 1 }", "setter is private", "receiver_setter");
    assertCompileFails("class C { internal var n: Int = 0\n public set }", "setter visibility", "wider_setter");
    assertCompileFails("struct Point(var x: Int)\nclass View { var p: Point = Point(1)\n private set }\nfun f(v: View) { v.p.x = 2 }", "setter is private", "struct_writeback");
    assertCompileOkAndVerified("class Point(var x: Int)\nclass View { var p: Point = Point(1)\n private set }\nfun f(v: View) { v.p.x = 2 }", "reference_write");
    assertCompileFails("class C(internal val n: Int)\ninline fun f(c: C): Int = c.n", "public inline", "inline_field");
    assertCompileOkAndVerified("class C<T>(private val n: T) { fun read(other: C<Int>): Int = other.n }\nfun f(c: C<String>): Int = c.read(C(2))", "same_declaration");
    assertCompileOkAndVerified("interface I<T> { private val secret: Int get() = 7\n fun readOther(other: I<Int>): Int = other.secret }\nclass C<T> : I<T>\nfun f(c: C<String>): Int = c.readOther(C<Int>())",
                               "same_generic_interface_declaration");
    assertCompileFails("fun f(): Nothing = zeroed<Nothing>()", "cannot be zero-initialized", "zeroed_nothing_diag");
}

YK_TEST(language_public_by_default) {
    const std::string lib = R"(
namespace lib
sealed interface Event<T>
class Box(val n: Int, internal var hidden: Int) {
    var size: Int = 0
        internal set
    fun read(): Int = hidden
}
fun make(): Box = Box(1, 2)
)";
    auto check = [&](const std::string& source, const std::string& error) {
        yk::DiagnosticEngine diag("App.yk");
        checkWithStd("app", "App.yk", {{"lib", "Lib.yk", true, true, lib}, {"app", "App.yk", false, true, "import lib.*\n" + source}}, diag);
        if (error.empty() && diag.hasErrors())
            throw yk::test::TestFailure(diag.items().front().message);
        if (!error.empty())
            YK_ASSERT_TRUE(std::ranges::any_of(diag.items(), [&](const auto& item) { return item.message.find(error) != std::string::npos; }));
    };
    check("fun main(): Int = make().n + make().read() + make().size", "");
    check("fun f(x: Box) { x.hidden = 3 }", "internal property");
    check("fun f(x: Box) { x.size = 3 }", "setter is internal");
    check("class Unused<T> : Event<T>", "another module");
}

YK_TEST(language_override_visibility) {
    // 1. 方法、属性与 setter 分别检查：禁止收窄，允许放宽
    assertCompileFails("interface I { fun f(): Int }\nclass C : I { internal override fun f(): Int = 1 }", "narrower visibility", "method_pub_to_int");
    assertCompileFails("interface I { fun f(): Int }\nclass C : I { private override fun f(): Int = 1 }", "narrower visibility", "method_pub_to_priv");
    assertCompileFails("internal interface I { internal fun f(): Int }\ninternal class C : I { private override fun f(): Int = 1 }", "narrower visibility", "method_int_to_priv");
    assertCompileOkAndVerified("internal interface I { internal fun f(): Int }\ninternal class C : I { public override fun f(): Int = 1 }", "method_widen");

    assertCompileFails("interface I { val x: Int }\nclass C(internal override val x: Int) : I", "narrower visibility", "prop_ctor_pub_to_int");
    assertCompileFails("interface I { val x: Int }\nclass C : I { private override val x: Int = 1 }", "narrower visibility", "prop_pub_to_priv");
    assertCompileFails("interface I { var x: Int }\nclass C : I { override var x: Int = 0\n private set }", "narrower visibility", "setter_pub_to_priv");
    assertCompileFails("interface I { var x: Int }\nclass C : I { override var x: Int = 0\n internal set }", "narrower visibility", "setter_pub_to_int");
    assertCompileFails("interface I { var x: Int\n internal set }\nclass C : I { override var x: Int = 0\n private set }", "narrower visibility", "setter_int_to_priv");
    assertCompileOkAndVerified("interface I { var x: Int\n private set }\nclass C : I { override var x: Int = 0 }", "setter_widen_priv_to_pub");
    assertCompileOkAndVerified("interface I { var x: Int\n internal set }\nclass C : I { override var x: Int = 0\n internal set }", "setter_same_internal");

    // 2. val 重写为 var 时，新增 setter 可自行限制可见性
    assertCompileOkAndVerified("interface I { val x: Int }\nclass C : I { override var x: Int = 1\n private set }", "val_to_var_priv_set_class");
    assertCompileOkAndVerified("interface I { val x: Int }\ninterface Sub : I { override var x: Int\n private set }\nclass C : Sub { override var x: Int = 1\n private set }", "val_to_var_priv_set_iface");

    // 3. 子接口重写与传递放宽后的下限保持
    assertCompileFails("interface Base { fun f(): Int }\ninterface Sub : Base { internal override fun f(): Int }", "narrower visibility", "subiface_method_narrow");
    assertCompileFails("interface Base { val x: Int }\ninterface Sub : Base { internal override val x: Int }", "narrower visibility", "subiface_prop_narrow");
    assertCompileFails("interface Base { var x: Int }\ninterface Sub : Base { override var x: Int\n private set }", "narrower visibility", "subiface_setter_narrow");
    assertCompileFails("internal interface Base { internal fun f(): Int }\ninterface Mid : Base { public override fun f(): Int }\ninternal interface Sub : Mid { internal override fun f(): Int }", "narrower visibility",
                       "subiface_narrow_after_widen");
    assertCompileOkAndVerified("internal interface Base { internal var x: Int\n private set }\ninterface Sub : Base { public override var x: Int\n internal set }\nclass C : Sub { override var x: Int = 0 }", "subiface_widen_chain");

    // 4. 多接口继承须满足所有父声明权限要求（含默认实现与 by 委托）
    const std::string multiMethod = "interface Left { internal fun f(): Int }\ninterface Right { public fun f(): Int }\n";
    assertCompileFails(multiMethod + "class C : Left, Right { internal override fun f(): Int = 1 }", "narrower visibility", "multi_method_lr");
    assertCompileFails(multiMethod + "class C : Right, Left { internal override fun f(): Int = 1 }", "narrower visibility", "multi_method_rl");
    assertCompileOkAndVerified(multiMethod + "class C : Left, Right { public override fun f(): Int = 1 }", "multi_method_ok");

    const std::string multiSetter = "interface Left { var x: Int\n private set }\ninterface Right { var x: Int\n internal set }\n";
    assertCompileFails(multiSetter + "class C : Left, Right { override var x: Int = 0\n private set }", "narrower visibility", "multi_setter_narrow");
    assertCompileOkAndVerified(multiSetter + "class C : Left, Right { override var x: Int = 0\n internal set }", "multi_setter_ok");

    assertCompileFails("interface Left { internal fun f(): Int = 1 }\ninterface Right { public fun f(): Int }\nclass C : Left, Right", "narrower visibility", "multi_default_narrow");
    assertCompileFails("interface Left { internal val x: Int get() = 1 }\ninterface Right { public val x: Int }\nclass C : Left, Right", "narrower visibility", "multi_default_prop_narrow");
    assertCompileFails("interface Left { internal fun f(): Int }\ninterface Right { public fun f(): Int }\nclass Impl : Left { internal override fun f(): Int = 1 }\nclass C(l: Left) : Left by l, Right", "narrower visibility",
                       "multi_delegate_narrow");
    assertCompileOkAndVerified("interface Left { internal val x: Int }\ninterface Right { public val x: Int get() = 1 }\nclass C : Left, Right\nfun read(c: C): Int = c.x", "multi_default_wider_ok");

    // 5. 泛型接口与泛型类（含未实例化模板）
    assertCompileFails("interface Box<T> { fun get(): T }\ninterface Sub<U> : Box<U> { internal override fun get(): U }", "narrower visibility", "generic_subiface_uninstantiated");
    assertCompileFails("interface Box<T> { var v: T }\nclass Impl<U>(v0: U) : Box<U> { override var v: U = v0\n private set }", "narrower visibility", "generic_class_setter_uninstantiated");
    assertCompileFails("interface Box<T> { var v: T }\nclass Impl : Box<Int> { override var v: Int = 1\n internal set }", "narrower visibility", "generic_inst_setter_narrow");
    assertCompileOkAndVerified("interface Box<T> { val v: T }\nclass Impl<U>(v0: U) : Box<U> { override var v: U = v0\n private set }\nfun f(): Int = Impl<Int>(3).v", "generic_val_to_var_priv_set");

    // 6. 跨模块场景
    const std::string lib = R"(
namespace lib
interface Api {
    fun ping(): Int
    var count: Int
    val tag: String
}
)";
    auto checkCross = [&](const std::string& source, const std::string& error) {
        yk::DiagnosticEngine diag("App.yk");
        checkWithStd("app", "App.yk", {{"lib", "Lib.yk", true, true, lib}, {"app", "App.yk", false, true, "import lib.*\n" + source}}, diag);
        if (error.empty() && diag.hasErrors())
            throw yk::test::TestFailure(diag.items().front().message);
        if (!error.empty())
            YK_ASSERT_TRUE(std::ranges::any_of(diag.items(), [&](const auto& item) { return item.message.find(error) != std::string::npos; }));
    };
    checkCross("class C : Api { internal override fun ping(): Int = 1\n override var count: Int = 0\n override val tag: String = \"a\" }", "narrower visibility");
    checkCross("class C : Api { override fun ping(): Int = 1\n override var count: Int = 0\n private set\n override val tag: String = \"a\" }", "narrower visibility");
    checkCross("interface Sub : Api { internal override val tag: String }", "narrower visibility");
    checkCross("class C : Api { override fun ping(): Int = 1\n override var count: Int = 0\n override var tag: String = \"a\"\n private set }\nfun main(): Int = C().ping()", "");

    // 7. 接口 private / internal 方法访问资格（显式调用、泛型上界、隐式接收者、方法引用、运算符、子类内部）
    const std::string privIface = R"(
interface SecretIface {
    private fun secret(): Int = 7
    private operator fun plus(n: Int): Int = n + 1
    fun pub(): Int = secret()
}
class SecretImpl : SecretIface
)";
    assertCompileOkAndVerified(privIface + "fun ok(x: SecretIface): Int = x.pub()", "iface_private_internal_call_ok");
    assertCompileFails(privIface + "fun bad(x: SecretIface): Int = x.secret()", "cannot access private method", "iface_private_explicit_call");
    assertCompileFails(privIface + "fun <T : SecretIface> bad(x: T): Int = x.secret()\nfun call(): Int = bad(SecretImpl())", "cannot access private method", "iface_private_bound_call");
    assertCompileFails(privIface + "fun SecretIface.bad(): Int = secret()", "cannot access private method", "iface_private_implicit_ext_call");
    assertCompileFails(privIface + "fun bad(x: SecretIface): () -> Int = x::secret", "cannot access private method", "iface_private_bound_ref");
    assertCompileFails(privIface + "fun bad(): (SecretIface) -> Int = SecretIface::secret", "cannot access private method", "iface_private_unbound_ref");
    assertCompileFails(privIface + "fun bad(x: SecretIface): Int = x + 1", "operator", "iface_private_operator");
    assertCompileFails("interface SecretIface { private fun secret(): Int = 7 }\nclass Leak : SecretIface { fun f(): Int = secret() }", "cannot access private", "iface_private_in_impl_class");
    assertCompileFails("interface SecretIface { private fun secret(): Int = 7 }\nclass C : SecretIface\nfun bad(c: C): Int = c.secret()", "cannot access private", "iface_private_via_impl_class");

    // 8. 子接口禁止用 val 重写父接口 var（含泛型）
    assertCompileFails("interface Base { var x: Int }\ninterface Sub : Base { override val x: Int }", "cannot be overridden by 'val'", "subiface_var_to_val");
    assertCompileFails("interface Base<T> { var x: T }\ninterface Sub<U> : Base<U> { override val x: U }", "cannot be overridden by 'val'", "generic_subiface_var_to_val");
    assertCompileFails("interface Base { val x: Int }\ninterface Sub : Base { override val x: String }", "does not match interface", "subiface_prop_type_mismatch");

    // 9. 多接口 by 委托顺序无关（A, B 与 B, A 结果完全一致）
    const std::string abDecls = "interface A { internal fun f(): Int\n internal var p: Int }\ninterface B { public fun f(): Int\n public var p: Int }\n";
    assertCompileOkAndVerified(abDecls + "interface SubAB : A, B\nclass Impl : SubAB { override fun f(): Int = 1\n override var p: Int = 2 }\nclass Wrap(s: SubAB) : SubAB by s\nfun run(): Int = Wrap(Impl()).f() + Wrap(Impl()).p",
                               "delegate_merged_order_ab");
    assertCompileOkAndVerified(abDecls + "interface SubBA : B, A\nclass Impl : SubBA { override fun f(): Int = 1\n override var p: Int = 2 }\nclass Wrap(s: SubBA) : SubBA by s\nfun run(): Int = Wrap(Impl()).f() + Wrap(Impl()).p",
                               "delegate_merged_order_ba");
    assertCompileFails(abDecls + "class ImplA : A { internal override fun f(): Int = 1\n internal override var p: Int = 2 }\nclass Wrap(a: A) : A by a, B", "narrower visibility", "delegate_narrow_order_ab");
    assertCompileFails(abDecls + "class ImplA : A { internal override fun f(): Int = 1\n internal override var p: Int = 2 }\nclass Wrap(a: A) : B, A by a", "narrower visibility", "delegate_narrow_order_ba");

    // 10. 多接口合并 public val 与 internal var：保留独立读写权限（模块内可读写，跨模块只读）
    const std::string splitProp = R"(
interface ReadPub { public val x: Int }
interface WriteInt { internal var x: Int }
interface MergedAB : ReadPub, WriteInt
interface MergedBA : WriteInt, ReadPub
class Store(override var x: Int) : MergedAB, MergedBA
)";
    assertCompileOkAndVerified(splitProp + "fun rw(a: MergedAB, b: MergedBA): Int { a.x = 10; b.x = 20; return a.x + b.x }", "merged_pub_val_int_var_same_module");

    const std::string splitLib = R"(
namespace lib
interface ReadPub { public val x: Int }
interface WriteInt { internal var x: Int }
interface MergedAB : ReadPub, WriteInt
interface MergedBA : WriteInt, ReadPub
interface SecretApi { internal fun hidden(): Int = 9 }
class Store(override var x: Int) : MergedAB, MergedBA, SecretApi
fun makeAB(): MergedAB = Store(3)
fun makeBA(): MergedBA = Store(4)
fun makeSecret(): SecretApi = Store(5)
)";
    auto checkSplitCross = [&](const std::string& source, const std::string& error) {
        yk::DiagnosticEngine diag("App.yk");
        checkWithStd("app", "App.yk", {{"lib", "Lib.yk", true, true, splitLib}, {"app", "App.yk", false, true, "import lib.*\n" + source}}, diag);
        if (error.empty() && diag.hasErrors())
            throw yk::test::TestFailure(diag.items().front().message);
        if (!error.empty())
            YK_ASSERT_TRUE(std::ranges::any_of(diag.items(), [&](const auto& item) { return item.message.find(error) != std::string::npos; }));
    };
    checkSplitCross("fun main(): Int = makeAB().x + makeBA().x", "");
    checkSplitCross("fun bad(m: MergedAB) { m.x = 1 }", "setter is internal");
    checkSplitCross("fun bad(m: MergedBA) { m.x = 1 }", "setter is internal");
    checkSplitCross("fun bad(s: SecretApi): Int = s.hidden()", "cannot access internal method");

    // 11. 跨模块同级 internal 合并顺序无关 & by 委托保留原始模块归属
    const std::string remoteLib = R"(
namespace lib
interface Remote {
    internal fun f(): Int = 7
    internal val x: Int get() = 7
}
class Impl : Remote
fun getRemote(): Remote = Impl()
)";
    auto checkRemote = [&](const std::string& source, const std::string& error) {
        yk::DiagnosticEngine diag("App.yk");
        checkWithStd("app", "App.yk", {{"lib", "Lib.yk", true, true, remoteLib}, {"app", "App.yk", false, true, "import lib.*\n" + source}}, diag);
        if (error.empty() && diag.hasErrors())
            throw yk::test::TestFailure(diag.items().front().message);
        if (!error.empty())
            YK_ASSERT_TRUE(std::ranges::any_of(diag.items(), [&](const auto& item) { return item.message.find(error) != std::string::npos; }));
    };
    checkRemote("interface Local { internal fun f(): Int }\ninterface Both : Remote, Local\nclass Test : Both { override fun f(): Int = 7 }\nfun main(): Int { val t: Both = Test(); return t.f() }", "");
    checkRemote("interface Local { internal fun f(): Int }\ninterface Both : Local, Remote\nclass Test : Both { override fun f(): Int = 7 }\nfun main(): Int { val t: Both = Test(); return t.f() }", "");
    checkRemote("interface Local { internal val x: Int }\ninterface Both : Remote, Local\nclass Test : Both { override val x: Int = 7 }\nfun main(): Int { val t: Both = Test(); return t.x }", "");
    checkRemote("interface Local { internal val x: Int }\ninterface Both : Local, Remote\nclass Test : Both { override val x: Int = 7 }\nfun main(): Int { val t: Both = Test(); return t.x }", "");
    checkRemote("class Wrap(r: Remote) : Remote by r\nfun main(): Int = Wrap(getRemote()).f()", "cannot access internal method");
    checkRemote("class Wrap(r: Remote) : Remote by r\nfun main(): Int = Wrap(getRemote()).x", "cannot access internal property");
    checkRemote("interface Local { internal fun f(): Int }\nclass Wrap(r: Remote) : Remote by r, Local", "cannot satisfy 'internal' declaration");
    checkRemote("class Sub : Remote { internal override fun f(): Int = 9 }", "cannot satisfy 'internal' declaration");
}

YK_TEST(suspend_structured_api_contracts) {
    const std::string imports = "import std.coroutines.*\n";
    assertCompileOkAndVerified(imports + R"(
internal fun <T> submit(scope: CoroutineScope, value: T): Deferred<T> = scope.async { value }
internal suspend fun main(): Int = coroutineScope {
    val value = submit(this, 42)
    val label = submit(this, "answer")
    val job: Job = value
    job.join()
    if (label.await() == "answer") value.await() else 0
}
)",
                               "structured_factories");
    assertCompileFails(imports + "internal fun f() { coroutineScope { yield() } }", "only allowed from a suspend", "sync_scope");
    assertCompileFails(imports + "internal fun f(job: Job) { job.join() }", "only allowed from a suspend", "sync_join");
    assertCompileFails(imports + "internal fun f(job: Deferred<Int>): Int = job.await()", "only allowed from a suspend", "sync_await");
    assertCompileFails(imports + "internal suspend fun f(): Int = coroutineScope { async { \"string\" }.await() }", "type mismatch", "wrong_await_type");
    assertCompileFails(imports + "internal fun f(x: AnyRef): CoroutineScope = CoroutineScope(x)", "internal constructor", "internal_scope");
    assertCompileFails(imports + "internal class Wrapper(job: Job) : Job by job", "sealed interface 'Job'", "foreign_job");
    assertCompileFails(imports + "internal interface OtherJob : Job", "sealed interface 'Job'", "foreign_job_interface");
    for (auto type : {"Int", "String"}) {
        assertCompileFails(imports + "fun f(x: AnyRef): Job = Deferred<" + type + ">(x)", "internal constructor", std::string("internal_deferred_") + type);
    }
    assertCompileFails(imports + "internal typealias D = Deferred<Int>\ninternal fun ref(): (AnyRef) -> D = ::D", "internal constructor", "deferred_ctor_alias");
    assertCompileFails(imports + "public inline fun f(x: AnyRef) { _cancel(x) }", "unresolved function '_cancel'", "inline_cannot_access_std_internal");
    assertCompileFails(imports + "public fun <T> f(t: T, x: AnyRef) { _cancel(x) }\ninternal fun main() { f(1, \"x\") }", "unresolved function '_cancel'", "template_cannot_access_std_internal");
}

YK_TEST(suspend_parser_and_declaration_contracts) {
    // 正向：顶层 / 扩展 / 成员 / override / 局部 fun / 匿名 object 方法 / inline mutating / operator invoke / 函数类型语法
    assertCompileOkAndVerified(R"(
@Native("actions.pause")
internal suspend fun pause()

@Native("actions.read")
internal suspend fun readToken(id: ULong): Long

internal interface AsyncRunner {
    internal suspend fun step(v: Int): Int
}

internal fun interface SuspendSam {
    internal suspend fun invoke(x: Int): Int
}

internal class Worker : AsyncRunner {
    public override suspend fun step(v: Int): Int {
        pause()
        return v + 1
    }

    internal suspend operator fun invoke(x: Int): Int = step(x)
}

internal struct Counter(internal var value: Int) {
    internal inline mutating suspend fun bump(d: Int): Int {
        pause()
        value = value + d
        return value
    }
}

internal suspend fun Int.asyncDouble(): Int {
    val tok = readToken(7uL)
    return this * 2 + tok.toInt()
}

internal suspend fun testLocalAndAnon(
    fn1: suspend (Int) -> Int,
    fn2: suspend Worker.(Int) -> Int?,
    fn3: (suspend () -> Int)?
): Int {
    suspend fun localStep(x: Int): Int {
        pause()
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

    // 反向：同步边界、不能独立挂起的可变接收者和不允许的声明组合
    assertCompileFails("class C { suspend constructor() {} }", "not allowed on constructors", "suspend_ctor");
    assertCompileFails("class C { suspend init {} }", "invalid modifier on 'init' block", "suspend_init");
    assertCompileFails("suspend val x: Int = 1", "invalid modifier on variable declaration", "suspend_global_val");
    assertCompileFails("class C { suspend var x: Int = 1 }", "only allowed on functions", "suspend_member_var");
    assertCompileFails("fun f() { suspend val x = 1 }", "only allowed on functions", "suspend_local_val");
    assertCompileFails("suspend typealias Fn = () -> Unit", "invalid modifier on 'typealias'", "suspend_typealias");
    assertCompileFails("@Native(\"foo\")\ninternal inline suspend fun foo()", "cannot be 'inline'", "suspend_native_inline");
    assertCompileFails("@External(\"kernel32.dll\")\ninternal suspend fun foo()", "cannot be marked 'suspend'", "suspend_external");
    assertCompileFails("@External(\"test.dll\")\ninternal fun bad(vararg xs: Int): Int\ninternal suspend fun call(): Int = bad(1, 2)", "@External functions cannot have a 'vararg' parameter", "suspend_caller_external_vararg");
    assertCompileFails("@External(\"test.dll\")\ninternal fun bad(@Pointer vararg xs: Int)", "@External functions cannot have a 'vararg' parameter", "external_pointer_vararg");
    assertCompileOkAndVerified("internal annotation class Test\n@Test\ninternal suspend fun t() {}", "user_annotation_identity");
    assertCompileOkAndVerified("internal suspend fun main() {}", "suspend_main_unit");
    assertCompileOkAndVerified("internal suspend fun value(): Int = 42\ninternal suspend fun main(): Int = value()", "suspend_main_int");
    assertCompileFails("internal suspend fun main(x: Int) {}", "must not take any parameters", "suspend_main_args");
    assertCompileFails("internal suspend fun <T> main() {}", "cannot declare type parameters", "suspend_main_generic");
    assertCompileFails("internal suspend fun main() = true", "must return 'Unit' or 'Int'", "suspend_main_return");
    assertCompileFails("internal fun main() {}\ninternal suspend fun main() {}", "duplicate entry point", "suspend_main_duplicate");
    assertCompileFails("namespace app.sub\ninternal suspend fun main() {}", "only allowed in the module root namespace", "suspend_main_namespace");
    assertCompileFails("@Native(\"app.main\") internal suspend fun main()", "cannot be @Native or @External", "suspend_main_native");
    assertCompileFails("internal suspend fun main() {}\ninternal fun f() { main() }", "suspend", "suspend_main_sync_caller");
    assertCompileFails("internal struct S(internal var x: Int) { internal mutating suspend fun f() {} }", "non-inline 'mutating' function", "suspend_mutating_non_inline");
    assertCompileFails("internal class C { internal suspend operator fun plus(o: C): C = this }", "'suspend' operator function is only allowed for 'invoke'", "suspend_operator_plus");
}

YK_TEST(suspend_calling_contract_and_propagation) {
    // 正向：inline 高阶透传 + AutoCloseable.use 非局部 return + 函数引用 + SAM + 泛型 + ?.invoke
    assertCompileOkAndVerified(R"(
internal class Res : AutoCloseable {
    public override fun close() {}
}

internal fun interface AsyncAction {
    internal suspend fun invoke(x: Int): Int
}

internal inline fun <T> inlineRun(block: () -> T): T = block()

internal suspend fun pause() {}

internal suspend fun leaf(x: Int): Int {
    pause()
    return x + 1
}

internal suspend fun <T> genericSuspend(x: T): T {
    pause()
    return x
}

internal class Holder {
    internal suspend fun m(x: Int): Int = leaf(x)
    internal suspend fun <T> gm(x: T): T = genericSuspend(x)
}

internal suspend fun caller(optFn: (suspend () -> Int)?): Int {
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
    assertCompileFails("internal suspend fun s() {}\ninternal fun f() { s() }", "only allowed from a suspend function", "call_from_normal_fun");
    assertCompileFails("internal suspend fun s() {}\ninternal fun main() { s() }", "only allowed from a suspend function", "call_from_main");
    assertCompileFails("internal suspend fun s(): Int = 1\ninternal val g: Int = s()", "only allowed from a suspend function", "call_from_global_init");
    assertCompileFails("internal suspend fun s() {}\ninternal class C { init { s() } }", "only allowed from a suspend function", "call_from_init");
    assertCompileFails("internal suspend fun s(): Int = 1\ninternal class C(internal val x: Int = s())\ninternal fun make() = C()", "only allowed from a suspend function", "call_from_ctor_default");
    assertCompileFails("internal suspend fun s(): Int = 1\ninternal class C { internal val p: Int get() = s() }", "only allowed from a suspend function", "call_from_getter");
    assertCompileFails("@Native(\"actions.pause\")\ninternal suspend fun pause()\ninternal fun f() { pause() }", "only allowed from a suspend function", "native_suspend_from_sync");
    assertCompileFails("@Native(\"actions.pause\")\ninternal suspend fun pause()\ninternal fun f() { val x: () -> Unit = ::pause }", "no matching overload", "native_suspend_as_sync_reference");

    // 反向：defer 与 defer + inline lambda 禁止挂起调用
    assertCompileFails("internal suspend fun s() {}\ninternal suspend fun f() { defer { s() } }", "not allowed inside 'defer'", "call_in_defer");
    assertCompileFails("internal inline fun runIt(b: () -> Unit) { b() }\ninternal suspend fun s() {}\ninternal suspend fun f() { defer { runIt { s() } } }", "not allowed inside 'defer'", "call_in_defer_inline");

    // 反向：noinline / crossinline 不能透传 suspend 上下文
    assertCompileFails("internal inline fun runNo(noinline b: () -> Unit) { b() }\ninternal suspend fun s() {}\ninternal suspend fun f() { runNo { s() } }", "only allowed from a suspend function", "noinline_blocks_suspend");
    assertCompileFails("internal inline fun runCross(crossinline b: () -> Unit) { b() }\ninternal suspend fun s() {}\ninternal suspend fun f() { runCross { s() } }", "only allowed from a suspend function", "crossinline_blocks_suspend");

    // 反向：suspend 与非 suspend 严格隔离（无隐式转换 / FFI 回调拒绝 / 重载冲突 / override 匹配 / 函数引用匹配）
    assertCompileFails("internal suspend fun f(cb: () -> Unit) {}\ninternal suspend fun g() { val s: suspend () -> Unit = {}; f(s) }", "argument type mismatch", "no_implicit_conv_susp_to_non");
    assertCompileFails("internal fun f(cb: suspend () -> Unit) {}\ninternal fun g() { val s: () -> Unit = {}; f(s) }", "argument type mismatch", "no_implicit_conv_non_to_susp");
    assertCompileFails("import std.ffi.*\ninternal fun f() { val s: suspend () -> Unit = {}; val _ = nativeCallback(s) }", "does not support 'suspend' function types", "ffi_native_callback_rejects_suspend");
    assertCompileFails("import std.ffi.*\ninternal fun f() { val s: suspend () -> Unit = {}; val _ = tryNativeCallback(s) }", "does not support 'suspend' function types", "ffi_try_native_callback_rejects_suspend");
    assertCompileFails("internal suspend fun dup() {}\ninternal fun dup() {}", "conflicting overloads", "q1_overload_collision");
    assertCompileFails("internal suspend fun <T> dup(x: T): T = x\ninternal fun <U> dup(x: U): U = x", "conflicting overloads", "generic_overload_collision");
    assertCompileFails("internal interface I { internal suspend fun m() }\ninternal class C : I { public override fun m() {} }", "cannot override suspend", "override_non_suspend_for_suspend");
    assertCompileFails("internal interface I { internal fun m() }\ninternal class C : I { public override suspend fun m() {} }", "cannot override non-suspend", "override_suspend_for_non_suspend");
    assertCompileFails("internal fun plain() {}\ninternal suspend fun f() { val g: suspend () -> Unit = ::plain }", "no matching overload for function reference", "funcref_non_to_suspend");
    assertCompileFails("internal suspend fun susp() {}\ninternal fun f() { val g: () -> Unit = ::susp }", "no matching overload for function reference", "funcref_suspend_to_non");
}

YK_TEST(suspend_plugin_declaration_and_nested_signatures) {
    const std::string source = R"(
internal fun plain(f: () -> Int): Int = f()
internal suspend fun inspect(first: () -> Int, next: suspend (Int) -> Int, f: (suspend () -> Int)?, g: () -> suspend () -> Int): Int = next(first())
internal suspend fun <T> receiver(f: suspend String.(T) -> T): suspend String.(T) -> T = f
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
            const std::string_view name(info.name);
            const bool receiver = name == "receiver";
            const bool suspends = name != "plain";
            const std::string_view result = receiver ? "suspend String.(T)->T" : "Int";
            if (!!(info.bits & YK_CORO_FUNCTION_SUSPEND) != suspends || std::string_view(info.type_name) != result)
                return api->error(pass, fn, "inconsistent declaration");
            const char* expected[] = {"()->Int", "suspend (Int)->Int", "(suspend ()->Int)?", "()->suspend ()->Int"};
            size_t param = 0;
            bool body = false;
            for (size_t j = 0; j < info.child_count; ++j) {
                YkNodeInfo item{};
                if (!api->inspect(pass, api->child(pass, fn, j), &item))
                    return 0;
                if (item.kind == YK_NODE_PARAMETER) {
                    if (param >= std::size(expected) || std::string_view(item.type_name) != (receiver ? result : expected[param]))
                        return api->error(pass, fn, "inconsistent function parameter");
                    ++param;
                }
                if (receiver && item.kind == YK_NODE_EXPRESSION) {
                    if (std::string_view(item.type_name) != result || item.resolution != YK_TYPE_DEPENDENT)
                        return api->error(pass, fn, "inconsistent receiver function expression");
                    body = true;
                }
            }
            if (param != (name == "inspect" ? 4u : 1u) || (receiver && !body))
                return 0;
            ++checked;
        }
        return checked == 3;
    };
    YkPluginPass pass{YK_PLUGIN_ABI_VERSION, "contract", "inspect", inspect, nullptr};
    YkSourceFile file{"Inspect.yk", source.data(), source.size()};
    YkCompileModuleOptions options{"inspect", &file, 1, nullptr, 0, YK_COMPILE_BYTECODE, YK_ARCH_X64};
    std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> result(yk_compile_with_plugins(&options, &pass, 1), yk_compile_result_destroy);
    YK_ASSERT_TRUE(result);
    if (!yk_compile_succeeded(result.get()))
        throw test::TestFailure(yk_compile_diag_at(result.get(), 0)->message);
}

YK_TEST(suspend_plugin_vararg_parameter_projection) {
    const std::string source = R"(
internal suspend fun echo(vararg xs: Int): List<Int> = xs
internal suspend fun relay(xs: List<Int>): List<Int> = xs
internal suspend fun route(first: List<Int>, vararg xs: Int): List<Int> = relay(first)
internal suspend fun <T> collect(vararg xs: T): List<T> = xs
)";
    auto rewrite = [](const YkPluginApi* api, YkPluginContext pass, void*) -> int {
        YkHandle echo = 0, relay = 0, route = 0;
        unsigned checked = 0;
        for (size_t i = 0; i < api->count(pass, 0); ++i) {
            auto fn = api->child(pass, 0, i);
            YkNodeInfo info{};
            if (!api->inspect(pass, fn, &info))
                return 0;
            if (info.kind != YK_NODE_FUNCTION || info.is_dependency)
                continue;
            const std::string_view name(info.name);
            if (name == "echo")
                echo = fn;
            else if (name == "relay")
                relay = fn;
            else if (name == "route")
                route = fn;
            const bool generic = name == "collect";
            for (size_t j = 0; j < info.child_count; ++j) {
                YkNodeInfo item{};
                if (!api->inspect(pass, api->child(pass, fn, j), &item))
                    return 0;
                if (item.kind != YK_NODE_PARAMETER || std::string_view(item.name) != "xs")
                    continue;
                if (std::string_view(item.type_name) != (generic ? "List<T>" : "List<Int>") || item.resolution != (generic ? YK_TYPE_DEPENDENT : YK_TYPE_KNOWN))
                    return api->error(pass, fn, "inconsistent packed parameter type");
                ++checked;
            }
        }
        if (!echo || !relay || !route || checked != 4)
            return 0;
        // 函数体读取列表，构造的调用直接传入列表，参数重定向也须保留同一个类型
        auto packed = api->make(pass, echo, YK_BUILD_PARAMETER, 0, 0, nullptr, 0);
        auto values = api->make(pass, relay, YK_BUILD_PARAMETER, 0, 0, nullptr, 0);
        auto call = api->make(pass, relay, YK_BUILD_CALL, 0, echo, &values, 1);
        return packed && call && api->install(pass, echo, YK_BODY_REPLACE, packed, 0) && api->install(pass, relay, YK_BODY_REPLACE, call, 0) && api->redirect_argument(pass, route, 0, 1);
    };
    YkPluginPass pass{YK_PLUGIN_ABI_VERSION, "contract", "vararg", rewrite, nullptr};
    YkSourceFile file{"Packed.yk", source.data(), source.size()};
    YkCompileModuleOptions options{"packed", &file, 1, nullptr, 0, YK_COMPILE_BYTECODE, YK_ARCH_X64};
    std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> result(yk_compile_with_plugins(&options, &pass, 1), yk_compile_result_destroy);
    YK_ASSERT_TRUE(result);
    if (!yk_compile_succeeded(result.get()))
        throw test::TestFailure(yk_compile_diag_at(result.get(), 0)->message);
}

YK_TEST(suspend_hir_rejects_native_callback_contract_changes) {
    yk::HirModule mod;
    mod.usesSuspend = true;
    auto i = mod.types.intType();
    auto normal = mod.types.internFunction({i}, i);
    auto suspend = mod.types.internFunction({i}, i, false, true);
    auto receiver = mod.types.internFunction({i}, i, true);
    auto& fn = mod.functions.emplace_back();
    fn.name = "wrap";
    fn.returnType = mod.types.anyRefType();
    fn.isExprBody = true;
    fn.params.emplace_back();
    fn.body = std::make_unique<yk::HirExpr>();
    fn.body->kind = yk::HirExpr::Kind::CallbackAlloc;
    fn.body->type = fn.returnType;
    fn.body->operand = std::make_unique<yk::HirExpr>();
    fn.body->operand->kind = yk::HirExpr::Kind::ParamRef;
    fn.body->operand->symbolId = 0;
    auto verify = [&](yk::TypeId actual, yk::TypeId declared) {
        fn.params[0].type = actual;
        fn.body->operand->type = actual;
        fn.body->castTargetType = declared;
        yk::DiagnosticEngine diag("callback.yk");
        return yk::verifyHir(mod, diag);
    };
    YK_ASSERT_TRUE(verify(normal, normal));
    YK_ASSERT_FALSE(verify(suspend, suspend));
    YK_ASSERT_FALSE(verify(suspend, normal));
    YK_ASSERT_FALSE(verify(receiver, receiver));
}

YK_TEST(suspend_hir_rejects_inconsistent_bindings) {
    yk::DiagnosticEngine diag("app.yk");
    // 只包含本例实际调用的接口槽，排除未实例化的依赖声明
    const std::string source = R"(
internal interface Job { internal suspend fun apply(): Int }
internal class Worker : Job { public override suspend fun apply(): Int = 3 }
internal suspend fun test(job: Job): Int {
    suspend fun local(): Int = job.apply()
    val ref: suspend () -> Int = ::local
    return ref()
}
)";
    auto mod = checkWithStd("app", "app.yk", {{"app", "app.yk", false, true, source}}, diag, {});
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
internal fun yield(): Int = 1
internal fun async(x: Int): Int = x
internal fun await(x: Int): Int = x
internal fun plain(): Int = await(async(yield()))
internal fun plainOptional(f: (() -> Int)?): Int = if (f != null) f() else 0
internal typealias Pending = suspend () -> Int
internal fun wrap(f: () -> Int): Pending = { f() }
internal suspend fun consume(f: Pending): Int = f()
internal inline fun direct(block: () -> Int): Int = block()
internal inline fun forwarded(block: () -> Int): Int = direct(block)
internal suspend fun run(): Int = forwarded { consume(wrap(::plain)) }
)",
                               "explicit_wrapper_and_identifiers");
    assertCompileFails("internal suspend fun leaf() {}\ninternal suspend fun bad() { val f = { leaf() } }", "only allowed from a suspend", "bare_lambda");
    assertCompileFails("internal suspend fun leaf() {}\ninternal object O { init { leaf() } }", "only allowed from a suspend", "singleton_init");
    assertCompileFails("internal suspend fun leaf() {}\ninternal suspend fun bad() { fun nested() { leaf() } }", "only allowed from a suspend", "local_boundary");
    assertCompileFails("internal fun bad(f: suspend Int.() -> Int): Int = 1.f()", "only allowed from a suspend", "receiver_boundary");
    assertCompileFails("internal fun bad(f: (suspend () -> Int)?): Int = f?.invoke() ?: 1", "only allowed from a suspend", "safe_call_boundary");
    assertCompileFails("internal interface I { internal suspend fun run() }\ninternal fun bad(i: I) { i.run() }", "only allowed from a suspend", "interface_boundary");
    assertCompileFails("internal interface I { internal suspend fun run() }\ninternal interface J { internal fun run() }\ninternal interface Bad : I, J", "incompatible inherited suspend", "multiple_inheritance");
    assertCompileFails("internal inline fun late(b: () -> Unit) { defer { b() } }\ninternal suspend fun pause() {}\ninternal suspend fun bad() { late { pause() } }", "inside 'defer'", "deferred_invocation");
    assertCompileFails("internal inline fun late(b: () -> Unit) { defer { b() } }\ninternal inline suspend fun pause() {}\ninternal val bad: suspend () -> Unit = { late { pause() } }", "inside 'defer'",
                       "global_suspend_lambda_with_deferred_invocation");
    assertCompileFails(R"(internal inline fun late(b: () -> Unit) { defer { b() } }
internal inline fun relay(b: () -> Unit) { late(b) }
internal inline suspend fun empty() {}
internal suspend fun bad() { relay { empty() } })",
                       "inside 'defer'", "transitive_inline_leaf_erased");
    assertCompileFails("internal fun bad(f: (suspend () -> Int)?): Int = f()", "nullable function", "unchecked_nullable");
    assertCompileFails("internal inline fun escape(b: () -> Unit): () -> Unit = { b() }\ninternal suspend fun pause() {}\ninternal suspend fun bad() { escape { pause() } }", "cannot capture inline", "escape");
    assertCompileFails("internal class Bad { internal suspend fun hashCode(): Int = 0 }", "object protocol", "base_contract");
    assertCompileFails("suspend suspend fun bad() {}", "duplicate 'suspend'", "duplicate_modifier");
}

YK_TEST(suspend_native_declarations_share_only_identical_contracts) {
    yk::DiagnosticEngine diag("native.yk");
    auto mod = compileSingleWithStd(R"(
@Native("io.read") private suspend fun read(index: Int): String?
@Native("io.read") internal suspend fun alias(n: Int): String?
internal fun interface Reader { internal suspend fun readAt(index: Int): String? }
internal suspend fun use(n: Int): String? {
    val direct: suspend (Int) -> String? = ::read
    val reader = Reader(::alias)
    return direct(n) ?: reader.readAt(n)
}
)",
                                    diag);
    if (diag.hasErrors())
        throw yk::test::TestFailure(diag.items().front().message);
    YK_ASSERT_EQ(mod.nativeRequirements.size(), 1u);
    const auto& req = mod.nativeRequirements.front();
    YK_ASSERT_TRUE(req.name == "io.read" && req.isSuspend && !req.isVal);
    YK_ASSERT_TRUE(req.paramTypeSigs == std::vector<std::string>{"Int"} && req.retTypeSig == "String?");
    const std::string first = "@Native(\"io.read\") internal suspend fun read(n: Int): String?\n";
    const std::string second = "@Native(\"io.read\") internal fun readNow(n: Int): String?\n";
    assertCompileFails(first + second, "conflicting @Native", "native_sync_after_suspend");
    assertCompileFails(second + first, "conflicting @Native", "native_suspend_after_sync");
    assertCompileFails(first + "@Native(\"io.read\") internal suspend fun other(n: Long): String?", "conflicting @Native", "native_suspend_argument");
    assertCompileFails(first + "@Native(\"io.read\") internal suspend fun other(n: Int): String", "conflicting @Native", "native_suspend_return");
    assertCompileFails(first + "@Native(\"io.read\") internal val initial: String?", "conflicting @Native", "native_suspend_value");
    assertCompileFails("@Native(\"io.get\") internal suspend fun get(): Int\n@Native(\"io.get\") internal val initial: Int", "conflicting @Native", "native_suspend_value_same_signature");
    assertCompileFails("@Native(\"io.cb\") internal suspend fun a(f: () -> Int)\n@Native(\"io.cb\") internal suspend fun b(f: suspend () -> Int)", "conflicting @Native", "native_suspend_callback_type");
}

YK_TEST(suspend_dependency_provides_native_reference_without_local_keyword) {
    const std::string lib = R"(
namespace lib
@PublishedApi
@Native("io.read")
internal suspend fun read(n: Int): String?
public inline fun action(): suspend (Int) -> String? = ::read
public suspend fun load(n: Int): String? = read(n)
public val factory: () -> suspend (Int) -> String? = ::action
)";
    // 消费方源码不出现挂起关键字，调用能力完全来自依赖与内联体
    const std::string src = R"(
import lib.*
private fun direct() = ::load
private fun viaInline() = action()
private fun viaGlobal() = factory()
)";
    yk::DiagnosticEngine diag("App.yk");
    auto mod = checkWithStd("app", "App.yk", {{"lib", "Lib.yk", true, true, lib}, {"app", "App.yk", false, true, src}}, diag);
    if (diag.hasErrors())
        throw yk::test::TestFailure(diag.items().front().message);
    YK_ASSERT_TRUE(mod.usesSuspend && mod.nativeRequirements.empty());
    size_t matched = 0;
    for (const auto& f : mod.hostExportFuncs) {
        if (f.shortName == "direct" || f.shortName == "viaInline" || f.shortName == "viaGlobal") {
            YK_ASSERT_TRUE(!f.isSuspend && f.paramTypeSigs.empty() && f.retTypeSig == "SuspendFn(Int)->String?");
            ++matched;
        }
    }
    YK_ASSERT_EQ(matched, 3u);
}

YK_TEST(suspend_reference_overload_selection) {
    assertCompileOkAndVerified(R"(
internal fun choose(f: () -> Int): Int = 1
internal fun choose(f: suspend () -> Int): String = "suspend"
internal fun chooseOpen(f: (Actions) -> Int): Int = 1
internal fun chooseOpen(f: suspend (Actions) -> Int): String = "suspend"
internal fun map(f: (Int) -> Int): Int = 1
internal fun map(f: suspend (Int) -> Int): String = "suspend"
internal fun plain(): Int = 0
internal suspend fun paused(): Int = 1

internal interface Job {
    internal suspend fun load(): Int
}

internal class Actions : Job {
    internal fun read(): Int = 0
    internal override suspend fun load(): Int = 1
    internal suspend fun <T> echo(v: T): T = v
    internal fun select(): String = choose(this::load)
}

internal class Source(internal val job: Job)
internal class Fetch<T>(internal val value: T) {
    internal suspend fun run(): T = value
}
internal fun select(f: (Fetch<Int>) -> Int): Int = 1
internal fun select(f: suspend (Fetch<Int>) -> Int): String = "suspend"
internal fun selectFetch(): String = select(Fetch<Int>::run)
internal fun optional(job: Job?): String = if (job !== null) choose(job::load) else ""
internal fun optionalAction(actions: Actions?): String = if (actions != null) choose(actions::load) else ""
internal fun nested(s: Source): String = choose(s.job::load)
internal fun create(): String = choose(Actions()::load)
internal fun createGeneric(): String = map(Actions()::echo)

internal fun localOverload(): String {
    fun select(f: () -> Int): Int = 1
    fun select(f: suspend () -> Int): String = "suspend"
    return select(::paused)
}

internal fun verify(actions: Actions): Int {
    val job: Job = actions
    fun local(): Int = 0
    suspend fun asyncLocal(): Int = 1
    val a: Int = choose(::plain)
    val b: String = choose(::paused)
    val c: Int = choose(::local)
    val d: String = choose(::asyncLocal)
    val e: Int = choose(actions::read)
    val f: String = choose(actions::load)
    val g: Int = chooseOpen(Actions::read)
    val h: String = chooseOpen(Actions::load)
    val i: String = choose(job::load)
    val j: String = map(actions::echo)
    return a + b.length + c + d.length + e + f.length + g + h.length + i.length + j.length
}
)",
                               "reference_overload_selection");
    const std::string mixed = R"(
internal class Delivery {
    internal operator fun invoke(x: Int): Int = x
    internal suspend operator fun <T : AnyRef> invoke(x: T): T = x
    internal fun capture(): suspend (String) -> String = ::invoke
}
)";
    assertCompileOkAndVerified(mixed + R"(
internal fun select(f: (String) -> String): Int = 1
internal fun select(f: suspend (String) -> String): String = "suspend"
internal fun select(f: (Delivery, String) -> String): Int = 2
internal fun select(f: suspend (Delivery, String) -> String): String = "unbound"
internal fun chooseBound(d: Delivery): String = select(d::invoke)
internal fun chooseUnbound(): String = select(Delivery::invoke)
internal fun ordinary(d: Delivery): (Int) -> Int = d::invoke
internal suspend fun run(d: Delivery, s: String): String {
    val recv: suspend Delivery.(String) -> String = Delivery::invoke
    val bound: suspend (String) -> String = d::invoke
    return d.recv(bound(d.capture()(s)))
}
)",
                               "generic_reference_after_nonmatching_method");
    assertCompileFails(mixed + "internal fun bad(d: Delivery): (String) -> String = d::invoke", "no matching overload", "generic_reference_wrong_mode");
    assertCompileFails(mixed + "internal fun bad(): suspend String.(String) -> String = Delivery::invoke", "no matching overload", "generic_reference_wrong_receiver");
    assertCompileFails(R"(
internal class Actions {
    internal fun read(x: Int): Int = x
    private suspend fun <T> read(x: T): T = x
}
internal fun bad(a: Actions): suspend (String) -> String = a::read
)",
                       "cannot access private method", "private_generic_method_reference");
    assertCompileFails(R"(
internal class Actions {
    internal fun read(x: Int): Int = x
    internal suspend fun <T : AnyRef> read(x: T, y: String): T = x
    internal suspend fun <T : AnyRef> read(x: String, y: T): T = y
}
internal fun bad(a: Actions): suspend (String, String) -> String = a::read
)",
                       "ambiguity", "ambiguous_generic_method_reference");
    assertCompileFails(R"(
internal fun choose(f: () -> Int): Int = 1
internal fun choose(f: suspend () -> Int): Int = 2
internal fun test(): Int = choose { 0 }
)",
                       "ambiguity", "lambda_still_ambiguous");
}

YK_TEST(suspend_interface_slots_sam_and_delegation) {
    assertCompileOkAndVerified(R"(
internal interface Job<T> {
    internal suspend fun read(value: T): T
    internal suspend fun next(value: T): T = read(value)
}

internal fun interface Task<T> : Job<T> {
    internal override suspend fun next(value: T): T = read(value)
    internal fun ready(): Boolean = true
}

internal class Adapter<T>(task: Task<T>) : Task<T> by task

internal suspend fun pause(value: String): String = value

internal suspend fun test(value: String): String {
    val action: Task<String> = ::pause
    val bound: suspend (String) -> String = action::next
    val unbound: suspend (Task<String>, String) -> String = Task<String>::next
    val delegated: Task<String> = Adapter<String>(action)
    val other: Task<String> = { x -> delegated.next(x) }
    return if (other.ready()) other.read(bound(unbound(action, value))) else ""
}
)",
                               "inherited_abstract_slot");
    assertCompileFails(R"(
internal fun interface Job {
    internal fun ready(): Int = 1
    internal suspend fun step(): Int
}
internal fun plain(): Int = 0
internal fun bad(): Job = Job(::plain)
)",
                       "no matching overload", "sam_does_not_pick_first_default");
    assertCompileFails("internal interface Parent { internal suspend fun read(): Int }\ninternal interface Child : Parent { internal override suspend fun read(): Int = 1 }\ninternal fun bad(job: Child): Int = job.read()",
                       "only allowed from a suspend", "overridden_slot_boundary");
}

YK_TEST(suspend_inline_cleanup_keeps_exit_targets_local) {
    const std::string prefix = "internal inline fun late(block: () -> Unit) { defer { block() } }\n";
    assertCompileFails(prefix + "internal suspend fun run(): Int { late { return 1 }; return 2 }", "cannot jump out of 'defer'", "inline_cleanup_nonlocal_return");
    assertCompileFails(prefix + "internal inline fun forward(block: () -> Unit) { late { block() } }\ninternal fun run(): Int { forward { return 1 }; return 2 }", "cannot jump out of 'defer'", "sync_forwarded_nonlocal_return");
    yk::DiagnosticEngine diag("inline_cleanup_outer_inline_target.yk");
    compileSingleWithStd(prefix + "internal inline fun helper(): Int { late { return 1 }; return 2 }\ninternal suspend fun run(): Int = helper()", diag);
    YK_ASSERT_EQ(diag.items().size(), 1u);
    YK_ASSERT_CONTAINS(diag.items().front().message, "cannot jump out of 'defer'");
    assertCompileFails(prefix + "internal suspend fun run(x: Int?): Int? { late { val y = x? }; return 2 }", "cannot jump out of 'defer'", "inline_cleanup_nonlocal_propagation");
    assertCompileOkAndVerified(prefix + R"(
internal inline fun maybe(x: Int?): Int? = x?
internal suspend fun run(): Int {
    late {
        fun inner(): Int { return 2 }
        var i = 0
        while (i < 3) {
            i++
            if (i == 1) continue
            break
        }
        maybe(null)
        inner()
        return@late
    }
    return 7
}
)",
                               "inline_cleanup_local_targets");
}

YK_TEST(suspend_default_argument_context) {
    assertCompileOkAndVerified(R"(
@Native("actions.next")
internal suspend fun next(n: Int): Int

internal suspend fun <T> identity(value: T): T = value
internal suspend fun <T> first(value: T, fallback: T = identity(value)): T = fallback
internal inline suspend fun nested(x: Int, y: Int = first(next(x))): Int = y
internal interface Reader {
    internal suspend fun load(x: Int, y: Int = nested(x)): Int
}
internal class Service(internal val initial: Int) {
    internal suspend fun load(x: Int = next(initial)): Int = x
}
internal suspend fun run(reader: Reader, service: Service): Int {
    suspend fun local(x: Int, y: Int = if (x > 0) {
        var v = x
        val step: suspend () -> Unit = { v = next(v) }
        step()
        v
    } else 0): Int = y
    val action: suspend (Int) -> Int = { x -> local(x) }
    return action(reader.load(service.load()))
}
)",
                               "defaults_follow_declaration");
    assertCompileFails("internal suspend fun next(): Int = 1\ninternal fun sync(x: Int = next()): Int = x\ninternal suspend fun bad(): Int = sync()", "only allowed from a suspend", "ordinary_default_from_suspend");
    assertCompileFails("internal suspend fun next(): Int = 1\ninternal class Item(internal val x: Int = next())\ninternal suspend fun bad(): Int = Item().x", "only allowed from a suspend", "constructor_default_from_suspend");
    assertCompileFails("internal suspend fun next(): Int = 1\ninternal suspend fun load(x: Int = next()): Int = x\ninternal fun bad(): Int = load()", "only allowed from a suspend", "suspend_default_from_sync");
    assertCompileFails("internal suspend fun next(): Int = 1\ninternal suspend fun load(x: Int = next()): Int = x\ninternal suspend fun bad() { defer { load() } }", "inside 'defer'", "suspend_default_in_cleanup");
}

YK_TEST(suspend_declarations_checked_before_use) {
    assertCompileFails("internal struct Data<T>(internal var n: T) { internal mutating suspend fun touch() {} }", "non-inline 'mutating'", "generic_mutating_suspend");
    assertCompileFails("internal class Data<T>(internal val n: T) { internal suspend operator fun plus(v: T): T = n }", "only allowed for 'invoke'", "generic_operator_suspend");
    assertCompileFails("internal interface Data<T> { internal suspend operator fun plus(v: T): T }", "only allowed for 'invoke'", "generic_interface_operator_suspend");
    assertCompileFails("internal class Data<T>(internal val n: T) { internal suspend fun toString(): String = \"x\" }", "object protocol", "unused_generic_to_string");
    assertCompileFails("internal struct Data<T>(internal val n: T) { internal suspend fun hashCode(): Int = 0 }", "object protocol", "unused_generic_hash_code");
    assertCompileFails("internal interface Data<T> { internal suspend fun toString(): String }", "object protocol", "unused_interface_to_string");
    assertCompileFails("internal interface Eq<T> { internal suspend fun equals(other: Eq<T>): Boolean }", "object protocol", "unused_interface_equals");
    assertCompileFails("internal class Data<T>(internal val n: T) { internal suspend fun equals(other: Data<T>): Boolean = true }", "object protocol", "unused_generic_equals");
    assertCompileFails("internal typealias Alias<T> = Data<T>\ninternal class Data<T>(internal val n: T) { internal suspend fun equals(other: Alias<T>): Boolean = true }", "object protocol", "unused_generic_alias_equals");
    assertCompileOkAndVerified("internal class Data<T>(internal val n: T) { internal suspend fun toString(n: Int): String = \"x\"\ninternal suspend fun equals(other: T): Boolean = true }", "object_protocol_name_overloads");

    const std::string source = "internal suspend fun next(): Int = 1\n";
    auto rejectsDefault = [&](const std::string& decl, const std::string& name) { assertCompileFails(source + decl, "only allowed from a suspend", name); };
    rejectsDefault("internal fun plain(n: Int = next()): Int = n", "unused_default");
    rejectsDefault("internal fun plain(n: Int = next()): Int = n\ninternal fun use(): Int = plain(5)", "explicit_argument_only");
    rejectsDefault("internal fun plain(cb: suspend () -> Int, n: Int = cb()): Int = n", "indirect_default");
    rejectsDefault("internal interface Reader { internal fun plain(n: Int = next()): Int }", "unused_interface_default");
    rejectsDefault("internal class Data(internal val x: Int = next())", "unused_constructor_default");
    rejectsDefault("internal fun <T> plain(x: T, n: Int = next()): Int = n", "independent_generic_default");
    rejectsDefault("internal interface Reader<T> { internal fun plain(n: Int = next()): Int }", "generic_interface_default");
    rejectsDefault("internal suspend fun <T> tick(value: T): T = value\ninternal fun <T> plain(x: T, y: T = tick(x)): T = y", "generic_result_default");
    rejectsDefault("internal fun <T> plain(cb: suspend () -> T, y: T = cb()): T = y", "generic_callback_default");
    rejectsDefault("internal fun <T> plain(x: T, y: T = if (next() > 0) x else x): T = y", "generic_branch_default");
    rejectsDefault("internal fun caller() { fun local(n: Int = next()): Int = n }", "unused_local_default");
    rejectsDefault("internal fun <T> caller(x: T) { fun local(n: Int = next()): Int = n\nlocal(3) }\ninternal fun run() { caller(1) }", "generic_local_explicit_argument");
    rejectsDefault("internal class Data<T>(internal val x: T) { internal fun caller() { fun local(n: Int = next()): Int = n } }", "generic_member_unused_local_default");
    rejectsDefault("internal fun <T> pick(x: T, n: Int = next()): Int = n\ninternal fun run() { println(pick(\"x\", 3)) }", "declaration_error_survives_overload_probe");
    assertCompileOkAndVerified(source + "internal fun plain(cb: suspend () -> Int = ::next): Int = 1", "storing_is_not_invoking");
    assertCompileOkAndVerified(R"(
internal fun choose(value: String): Int = 0
internal suspend fun choose(value: AnyRef): Int = 1
internal fun <T : AnyRef> pick(value: T, n: Int = choose(value)): Int = n
internal fun <T : AnyRef> outer(value: T): Int {
    fun local(n: Int = choose(value)): Int = n
    return local()
}
internal fun call(): Int = pick("sync") + outer("sync")
)",
                               "generic_default_resolves_at_instantiation");
    assertCompileOkAndVerified("private fun value(x: Int = 1, y: Int = x + 1): Int = y\ninternal fun result(): Int = value()", "ordinary_defaults_without_suspend");

    yk::DiagnosticEngine diag("App.yk");
    checkWithStd("app", "App.yk", {{"lib", "Lib.yk", true, true, "namespace lib\npublic suspend fun next(): Int = 1"}, {"app", "App.yk", false, true, "import lib.next\ninternal fun plain(n: Int = next()): Int = n"}}, diag);
    YK_ASSERT_TRUE(std::ranges::any_of(diag.items(), [](const auto& error) { return error.kind == yk::DiagnosticKind::SuspendBoundary && error.file == "App.yk"; }));
}

YK_TEST(suspend_dependency_default_uses_declaring_context) {
    const std::string lib = R"(
namespace lib
public suspend fun next(x: Int): Int = x + 1
public suspend fun load(x: Int, fallback: Int = next(x)): Int = fallback
)";
    const std::string src = R"(
import lib.load
internal fun next(x: Int): String = "unrelated"
internal suspend fun use(): Int = load(3)
)";
    yk::DiagnosticEngine diag("App.yk");
    auto mod = checkWithStd("app", "App.yk", {{"lib", "Lib.yk", true, true, lib}, {"app", "App.yk", false, true, src}}, diag);
    if (diag.hasErrors())
        throw yk::test::TestFailure(diag.items().front().message);
    YK_ASSERT_TRUE(mod.usesSuspend);
}

YK_TEST(suspend_default_inline_forwarding) {
    const std::string source = "internal inline suspend fun pause(): Int = 1\n";
    assertCompileFails(source + "internal inline fun call(block: () -> Int, n: Int = block()): Int = n\ninternal suspend fun run(): Int = call({ pause() })", "default argument of a non-suspend function",
                       "ordinary_default_calls_inline_argument");
    assertCompileFails(source + "internal inline fun use(block: () -> Int): Int = block()\ninternal inline fun call(block: () -> Int, n: Int = use(block)): Int = n\ninternal suspend fun run(): Int = call({ pause() })",
                       "default argument of a non-suspend function", "ordinary_default_forwards_to_inline_call");
    assertCompileOkAndVerified(source + "internal inline fun call(block: () -> Int, n: Int = block()): Int = block() + n\ninternal suspend fun run(): Int = call({ pause() }, 2)", "ordinary_default_not_used");
    assertCompileOkAndVerified(source + "internal inline fun call(block: () -> Int, next: () -> Int = block): Int = next()\ninternal suspend fun run(): Int = call({ pause() })", "ordinary_default_forwards_without_invoking");
    assertCompileFails(source + "internal inline fun visit(block: () -> Int): Int { fun local(x: Int = block()): Int = x\nreturn local() }\ninternal suspend fun run(): Int = visit { pause() }", "default argument of a non-suspend function",
                       "ordinary_local_default_invokes_outer_inline_parameter");
    assertCompileOkAndVerified(source + "internal inline suspend fun visit(block: () -> Int): Int { suspend fun local(x: Int = block()): Int = x\nreturn local() }\ninternal suspend fun run(): Int = visit { pause() }",
                               "suspend_local_default_invokes_outer_inline_parameter");
    assertCompileFails(source + "internal inline fun call(block: () -> Int, n: Int = if (true) { defer { block() }; 1 } else 0): Int = n\ninternal suspend fun run(): Int = call({ pause() })", "inside 'defer'", "cleanup_inside_default");
    for (const std::string form : {"block", "{ block() }"}) {
        assertCompileFails(source + "inline fun call(block: () -> Int, next: () -> Int = " + form + ") { defer { next() } }\nsuspend fun run() { call({ pause() }) }", "inside 'defer'", "default_cleanup_" + form);
        assertCompileFails(source + "inline fun store(block: () -> Int, noinline next: () -> Int = " + form + "): () -> Int = next\nsuspend fun run(): Int = store({ pause() })()", "inline parameter", "default_escape_" + form);
        assertCompileFails(source + "inline fun call(block: () -> Int, crossinline next: () -> Int = " + form + "): Int = next()\nsuspend fun run(): Int = call({ pause() })", "inline parameter", "default_crossinline_" + form);
    }
    assertCompileFails("internal inline fun store(block: () -> Int, noinline next: () -> Int = block): () -> Int = next\ninternal fun run(): Int { val f = store({ return 1 }); return f() }", "inline parameter", "default_nonlocal_escape");
    assertCompileOkAndVerified(R"(
internal suspend fun tick(n: Int): Int = n + 1
internal inline suspend fun call(block: () -> Int, n: Int = block()): Int = n
internal inline fun forward(block: () -> Int, next: () -> Int = { block() }): Int = next()
internal suspend fun run(): Int = call({ tick(1) }) + forward({ tick(2) })
)",
                               "default_inline_direct_and_forwarded");
}

YK_TEST(suspend_default_local_function_captures_argument) {
    assertCompileOkAndVerified(R"(
internal suspend fun tick(n: Int): Int = n + 1
internal suspend fun call(x: Int, extra: Int = if (x > 0) {
    suspend fun local(): Int = tick(x)
    local()
} else 0): Int = extra
internal class Service(internal val n: Int) {
    internal inline suspend fun invoke(x: Int = if (n > 0) {
        suspend fun local(): Int = tick(this.n)
        local()
    } else 0): Int = x
}
internal suspend fun run(): Int {
    val kept = 7
    return call(5) * 10 + kept + Service(2).invoke()
}
)",
                               "direct_and_inline_default_local_capture");
}

YK_TEST(suspend_local_defaults_keep_declaration_scope) {
    assertCompileOkAndVerified(R"(
internal suspend fun run(seed: Int): Int {
    val n = seed
    suspend fun aux(): Int = seed
    suspend fun local(x: Int = aux(), y: Int = x + seed + n): Int = y
    if (seed > 0) {
        val n = "shadow"
        suspend fun aux(): String = n
        return local()
    }
    val call: suspend () -> Int = { local(2) }
    return call()
}

internal class Holder<T>(internal val seed: T) {
    internal suspend fun run(): T {
        suspend fun choose(x: T = this.seed, block: suspend () -> T = { x }): T = block()
        return choose()
    }
}
)",
                               "local_default_declaration_scope");
    assertCompileOkAndVerified(R"(
internal suspend fun outer(p: Int, n: Int = if (p > 0) {
    suspend fun child(x: Int = p + 1): Int = x
    child()
} else 0): Int = n
internal suspend fun run(seed: Int): Int {
    suspend fun local(p: Int, n: Int = if (p > 0) {
        suspend fun child(x: Int = p + seed): Int = x
        child()
    } else 0): Int = n
    return outer(seed + 1) + local(2)
}
)",
                               "nested_default_captures_enclosing_argument");
    assertCompileFails("internal suspend fun run(seed: Int): Int { suspend fun aux(): Int = seed\nfun local(x: Int = aux()): Int = x\nreturn 0 }", "only allowed from a suspend", "unused_local_default_calls_local_suspend");
    assertCompileFails("internal suspend fun run(): Int { suspend fun local(n: Int = later): Int = n\nval later = 1\nreturn local() }", "unresolved identifier 'later'", "later_variable_not_in_default_scope");
}

YK_TEST(suspend_default_argument_write_roots) {
    yk::DiagnosticEngine diag("write_roots.yk");
    auto mod = compileSingleWithStd(R"(
internal suspend fun tick(): Int = 4
internal class Cell(internal var n: Int) {
    internal suspend fun implicit(x: Int = if (true) { n = tick(); n } else 0): Int = x
    internal suspend fun explicit(x: Int = if (true) { this.n = tick(); this.n } else 0): Int = x
}
internal suspend fun assign(cell: Cell, x: Int = if (true) { cell.n = tick(); cell.n } else 0): Int = x
internal suspend fun run(): Int = assign(Cell(1)) + Cell(2).implicit() + Cell(3).explicit()
)",
                                    diag);
    if (diag.hasErrors())
        throw yk::test::TestFailure(diag.items().front().message);
    int roots = 0;
    for (const auto& f : mod.functions) {
        if (f.name != "run" || !f.body)
            continue;
        yk::walkHir(*f.body, [&]<class N>(const N& node) {
            if constexpr (std::is_same_v<N, yk::HirLValue>) {
                YK_ASSERT_TRUE(node.rootExpr && node.rootExpr->kind == yk::HirExpr::Kind::CallArgParamRef && node.rootExpr->symbolId == 0);
                ++roots;
            }
            return true;
        });
    }
    YK_ASSERT_TRUE(roots == 3);
}

YK_TEST(suspend_default_argument_smart_cast_identity) {
    const std::string prefix = "internal suspend fun tick(): Int = 1\ninternal suspend fun call(p: String?, y: Int = if (p != null) { ";
    const std::string suffix = " } else 0): Int = y\nsuspend fun run(): Int = call(\"ok\")";
    assertCompileOkAndVerified(prefix + "var n = 2; n = tick(); p.length" + suffix, "default_local_assignment_preserves_parameter_fact");
    assertCompileFails(prefix + "val n: String? = null; tick(); n.length" + suffix, "on type 'String?'", "default_parameter_fact_cannot_narrow_local");
    assertCompileFails("internal fun call(p: String?, y: Int = if (p != null) { val n: String? = null; n.length } else 0): Int = y\ninternal fun run(): Int = call(\"ok\")", "on type 'String?'", "ordinary_default_binding_identity");
}

YK_TEST(suspend_default_argument_locals_belong_to_caller) {
    yk::DiagnosticEngine diag("defaults.yk");
    auto mod = compileSingleWithStd(R"(
internal suspend fun stage(value: Int): Int = value + 1
internal suspend fun target(n: Int, delta: Int = if (n > 0) {
    val temporary = stage(n)
    temporary
} else 0): Int = n + delta

internal suspend fun run(): Int {
    val kept = 7
    val result = target(stage(1))
    return kept * 10 + result
}
)",
                                    diag);
    if (diag.hasErrors())
        throw yk::test::TestFailure(diag.items().front().message);
    uint32_t kept = yk::INVALID_LIR_ID, temporary = yk::INVALID_LIR_ID;
    for (const auto& f : mod.functions) {
        if (f.name != "run" || !f.body)
            continue;
        yk::walkHir(*f.body, [&]<class N>(const N& node) {
            if constexpr (std::is_same_v<N, yk::HirStmt>) {
                if (node.varName == "kept")
                    kept = node.varId;
                else if (node.varName == "temporary")
                    temporary = node.varId;
            }
            return true;
        });
        YK_ASSERT_TRUE(kept < f.localCount && temporary < f.localCount);
    }
    YK_ASSERT_TRUE(kept != temporary);
}

YK_TEST(suspend_trailing_lambda_skips_default_arguments) {
    assertCompileOkAndVerified(R"(
internal suspend fun next(n: Int): Int = n + 1
internal inline suspend fun <T> select(n: Int = next(1), action: (Int) -> T): T = action(n)
internal inline suspend fun <T> Int.select(n: Int = next(this), action: (Int) -> T): T = action(n)
internal class Worker {
    internal inline suspend fun <T> run(n: Int = next(2), action: (Int) -> T): T = action(n)
}
internal interface Job {
    internal suspend fun run(n: Int = next(3), action: suspend (Int) -> Int): Int
}
internal fun ordinary(n: Int = 4, action: (Int) -> Int): Int = action(n)
internal fun sync(): Int = ordinary { it + 1 } + ordinary(n = 7) { it - 1 }
internal suspend fun use(worker: Worker, job: Job): Int {
    suspend fun local(n: Int = next(4), action: suspend (Int) -> Int): Int = action(n)
    val a = select { next(it) }
    val b = a.select { next(it) }
    val c = worker.run { next(it) }
    val d = job.run { next(it) }
    val e = local { next(it) }
    return a + b + c + d + e
}
)",
                               "trailing_lambda_default_slots");
    assertCompileFails("internal fun execute(n: Int = 1, action: () -> Int): Int = action()\ninternal fun bad(): Int = execute({ 1 })", "no overload", "positional_lambda_does_not_skip_defaults");
    assertCompileFails("internal fun run(n: Int = 1, action: () -> Int): Int = action()\ninternal fun bad(): Int = run(action = { 1 }) { 2 }", "no overload", "trailing_lambda_duplicate_argument");
}

YK_TEST(suspend_condition_smart_cast_after_assignment) {
    const std::string prefix = R"(
internal suspend fun tick(): Boolean = true
internal suspend fun run(seed: String?): Int {
    var text: String? = seed
)";
    const std::string suffix = "\n    return 0\n}";
    auto reject = [&](const std::string& body, const char* label) { assertCompileFails(prefix + body + suffix, "String?", label); };
    reject("if (text != null && if (tick()) { text = null; true } else true) return text.length", "rhs_writes_checked_root");
    reject("if (text != if (tick()) { text = null; null } else null) return text.length", "null_comparison_uses_left_snapshot");
    assertCompileOkAndVerified(prefix + "if ((if (tick()) { text = null; null } else null) != text) return text.length" + suffix, "null_comparison_reads_right_after_assignment");
    assertCompileOkAndVerified(prefix + "if (text != if (tick()) null else null) return text.length" + suffix, "null_comparison_keeps_stable_left");
    reject("val read = { text?.length }\nif (text != null && if (tick()) { text = null; true } else true) return text.length", "rhs_writes_read_only_capture");
    reject("if (!(text == null || if (tick()) { text = null; false } else false)) return text.length", "negated_or_invalidates_root");
    reject("if (text == null) return 0\nval ok = tick() && if (true) { text = null; true } else false\nreturn text.length", "discarded_short_circuit_result");
    reject("while (text != null && if (tick()) { text = null; true } else false) { return text.length }", "while_condition_writes_root");
    reject("if (text != null) when { if (tick()) { text = null; true } else false -> return text.length\nelse -> return 0 }", "when_matching_condition");
    reject("if (text != null) when { if (tick()) { text = null; false } else true -> return 0\nelse -> return text.length }", "when_next_condition");
    reject("if (text != null) when (true) { if (tick()) { text = null; true } else false -> return text.length\nelse -> return 0 }", "when_subject_condition");
    reject("if (text != null) when (true) { false, if (tick()) { text = null; true } else false -> return text.length\nelse -> return 0 }", "when_multiple_conditions");
    reject("if (text == null) return 0\nwhen { if (tick()) { text = null; false } else true -> text = \"x\" }\nreturn text.length", "when_no_match");
    reject("when (text) { if (tick()) { text = null; \"test\" } else \"x\" -> return 1\nnull -> return 0\nelse -> return text.length }", "when_subject_takes_snapshot");
    assertCompileOkAndVerified(prefix + "when (val old = text) { if (tick()) { text = null; \"test\" } else \"x\" -> return 1\nnull -> return 0\nelse -> return old.length }\n}", "when_saved_subject_is_stable");
    assertCompileOkAndVerified(prefix + R"(
    var other = seed
    if (text != null && tick() && if (tick()) { other = null; true } else false) return text.length
    if (!(text == null || tick())) return text.length
    when {
        text != null && tick() -> return text.length
        else -> return 0
    }
}
)",
                               "stable_short_circuit_paths");
    assertCompileFails("internal fun run(seed: String?): Int { var text = seed; if (text != null && if (true) { text = null; true } else false) return text.length; return 0 }", "String?", "sync_short_circuit_assignment");
}

YK_TEST(suspend_skipped_condition_paths) {
    const std::string prefix = R"(
internal class Item { internal fun consume(n: Int): Int = n }
internal suspend fun tick(): Boolean = true
internal suspend fun run(seed: String?, item: Item?, value: Int?, flag: Boolean): Int {
    var text = seed
)";
    const std::string setText = R"(if (tick()) { text = "x"; 1 } else { text = "y"; 2 })";
    assertCompileFails(prefix + "val n = value ?: " + setText + "\nreturn text.length + n\n}", "String?", "skipped_elvis_rhs_assignment");
    assertCompileFails(prefix + "item?.consume(" + setText + ")\nreturn text.length\n}", "String?", "skipped_safe_call_argument");
    const std::string earlyExit = "if (tick()) { text = null; return 1 } else return 2";
    assertCompileOkAndVerified(prefix + "if (text == null) return 0\nval n = value ?: " + earlyExit + "\nreturn text.length + n\n}", "diverging_elvis_rhs");
    assertCompileOkAndVerified(prefix + "if (text == null) return 0\nval n = flag && " + earlyExit + "\nreturn text.length\n}", "diverging_boolean_rhs");
}

YK_TEST(suspend_read_only_capture_smart_cast) {
    assertCompileOkAndVerified(R"(
internal suspend fun pause() {}

internal suspend fun read(init: String?): Int {
    var value: String? = init
    val reader = { value?.length ?: 0 }
    val shadow = {
        var value: String? = init
        value = null
    }
    if (value != null) {
        val size = value.length
        pause()
        shadow()
        return size + value.length + reader()
    }
    return 0
}
)",
                               "read_only_capture");
    assertCompileFails(R"(
internal fun changed(init: String?): Int {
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
internal fun shared(init: String?): Int {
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
internal suspend fun pause() {}
internal suspend fun step(): Int {
    pause()
    return 1
}

internal suspend fun keepSmartCasts(v: String?): Int {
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
internal suspend fun step() {}
internal suspend fun badCapturedVar(init: String?): Int {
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
internal struct Box(@PublishedApi internal var n: Int) {
    public inline mutating fun add(x: Int) {
        n = n + x
    }
}

internal suspend fun pause() {}
internal suspend fun runBox(): Int {
    val b = arrayOf(Box(10))
    b[0].add(5)
    pause()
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

YK_TEST(suspend_types_mangler_and_identity) {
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
}

YK_TEST(suspend_nested_values_keep_exact_host_contracts) {
    yk::DiagnosticEngine diag("host.yk");
    auto mod = compileSingleWithStd(R"(
public struct Packet(public val action: suspend () -> Int)
public class Service {
    public fun factory(): suspend () -> Int = { 7 }
    public fun ready(): Int = 1
}
public fun make(): Packet = Packet { 1 }
public fun nested(f: () -> suspend () -> Int): Int = 7
public suspend fun run(f: suspend () -> Int): Int = f()
@Native("test.nested") internal fun forward(f: () -> suspend () -> Int): suspend () -> Int
public fun ready(): Int = 1
)",
                                    diag);
    if (diag.hasErrors())
        throw yk::test::TestFailure(diag.items().front().message);
    bool packet = false, make = false, nested = false, factory = false, run = false;
    for (const auto& f : mod.hostExportFuncs) {
        make |= f.shortName == "make" && !f.isSuspend && f.retTypeSig.ends_with("Packet");
        nested |= f.shortName == "nested" && !f.isSuspend && f.paramTypeSigs == std::vector<std::string>{"Fn()->SuspendFn()->Int"};
        run |= f.shortName == "run" && f.isSuspend && f.paramTypeSigs == std::vector<std::string>{"SuspendFn()->Int"};
    }
    for (const auto& type : mod.hostTypeContracts) {
        if (type.qualifiedName.ends_with("Packet"))
            packet = type.fields.size() == 1 && type.fields.front().typeSig == "SuspendFn()->Int";
        for (const auto& m : type.methods)
            factory |= m.name == "factory" && m.retTypeSig == "SuspendFn()->Int";
    }
    YK_ASSERT_TRUE(packet && make && nested && factory && run);
    YK_ASSERT_EQ(mod.nativeRequirements.size(), 1u);
    const auto& req = mod.nativeRequirements.front();
    YK_ASSERT_TRUE(!req.isSuspend && req.paramTypeSigs == std::vector<std::string>{"Fn()->SuspendFn()->Int"} && req.retTypeSig == "SuspendFn()->Int");
}

YK_TEST(suspend_shared_generic_recheck_preserves_function_boundaries) {
    const std::string lib = R"(namespace lib
public fun <T> echo(x: T): T = x
public suspend fun <T> echoLater(x: T): T = x
public fun label(x: AnyRef): Int = 0
public class Handler<T : AnyRef>(public val id: T) {
    public suspend fun <U : AnyRef> deliver(x: U): Int = label(id)
}
)";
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
    // 私有依赖内的泛型方法可以调用定义模块自己的函数
    YkDepModule module{"lib", 0, &source, 1u};
    auto rejectLeak = [&](const std::string& body) {
        const auto leaking = "import lib.*\n" + body;
        YkSourceFile client{"Client.yk", leaking.data(), leaking.size()};
        const YkCompileModuleOptions opts{"app", &client, 1u, &module, 1u, YK_COMPILE_BYTECODE, YK_ARCH_X64};
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> result(yk_compile_module(&opts), yk_compile_result_destroy);
        YK_ASSERT_TRUE(result && !yk_compile_succeeded(result.get()) && yk_compile_diag_count(result.get()) > 0u);
        YK_ASSERT_CONTAINS(std::string(yk_compile_diag_at(result.get(), 0u)->message), "private dependency module 'lib'");
    };
    rejectLeak("public class Client<T : AnyRef>(public val item: T) { public suspend fun <U : AnyRef> run(x: U, n: Int = label(item)): Int = n }");
    rejectLeak("public class Client<T : AnyRef>(public val item: Handler<T>)");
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
    std::string app = R"(import lib.*
internal suspend fun next(h: Handler<String>, s: String): Int = h.deliver(echoLater(s))
internal suspend fun nextAny(h: Handler<AnyRef>, s: String): Int = h.deliver(s)
)";
    for (size_t i = 0; i < types.size(); ++i) {
        const auto index = std::to_string(i);
        const auto alias = "Fn" + index;
        app += "typealias " + alias + " = " + types[i] + "\n";
        app += "fun run" + index + "(x: " + alias + "): " + alias + " = echo<" + alias + ">(x)\n";
    }
    YkSourceFile consumer{"App.yk", app.data(), app.size()};
    auto result = compile({"app", &consumer, 1u, &module, 1u, YK_COMPILE_BYTECODE, YK_ARCH_X64});
    const auto& probes = compileResultPlan(*result).sharedGenericCallDeps;
    auto countProbes = [&](const std::string& prefix) { return static_cast<size_t>(std::ranges::count_if(probes, [&](const auto& probe) { return probe.templateKey.starts_with(prefix); })); };
    YK_ASSERT_EQ(countProbes("gfunc:lib::echo#"), types.size());
    YK_ASSERT_EQ(countProbes("gfunc:lib::echoLater#"), 1u);
    const std::string methodKey = "gfunc:lib::lib.Handler.deliver#";
    YK_ASSERT_EQ(countProbes(methodKey), 2u);
    auto delivery = [&](const std::string& receiver) {
        auto it = std::ranges::find_if(probes, [&](const auto& probe) { return probe.templateKey.starts_with(methodKey) && probe.logicalTypeArgs == std::vector<std::string>{receiver, "String"}; });
        YK_ASSERT_TRUE(it != probes.end());
        return *it;
    };
    const auto concrete = delivery("lib::lib.Handler<String>");
    const auto erased = delivery("lib::lib.Handler<AnyRef>");
    YK_ASSERT_EQ(concrete.exportSymbolKey, erased.exportSymbolKey);
    const std::vector<SharedVerifyDepInput> deps{{"lib", false, {{"Lib.yk", lib}}, dep.get()}};
    std::string reason;
    if (!verifySharedGenericDeps("app", {{"App.yk", app}}, deps, probes, reason))
        throw yk::test::TestFailure(reason);
    auto changed = concrete;
    changed.sigHash ^= 1u;
    YK_ASSERT_FALSE(verifySharedGenericDeps("app", {{"App.yk", app}}, deps, {changed}, reason));

    // 仅 String 接收者改选新重载，AnyRef 仍能共享。两者物理签名相同也不能合并重验
    const auto edited = lib + "public fun label(x: String): Int = 1\n";
    YkSourceFile editedSource{"Lib.yk", edited.data(), edited.size()};
    auto replacement = compile({"lib", &editedSource, 1u, nullptr, 0u, YK_COMPILE_BYTECODE, YK_ARCH_X64});
    const std::vector<SharedVerifyDepInput> editedDeps{{"lib", false, {{"Lib.yk", edited}}, replacement.get()}};
    if (!verifySharedGenericDeps("app", {{"App.yk", app}}, editedDeps, {erased}, reason))
        throw yk::test::TestFailure(reason);
    YK_ASSERT_FALSE(verifySharedGenericDeps("app", {{"App.yk", app}}, editedDeps, {concrete}, reason));
    YK_ASSERT_FALSE(verifySharedGenericDeps("app", {{"App.yk", app}}, editedDeps, probes, reason));
}

YK_TEST(suspend_generic_property_call_uses_view_type) {
    const std::string holder = "internal class Holder<T>(internal var value: T)\n";
    assertCompileOkAndVerified(holder + R"(
internal fun plain(h: Holder<() -> Int>): Int = h.value()
internal suspend fun pause() {}
internal suspend fun run(h: Holder<suspend () -> Int>): Int {
    h.value = {
        pause()
        4
    }
    return h.value()
}
internal suspend fun optional(h: Holder<(suspend () -> Int)?>): Int = h.value?.invoke() ?: 0
)",
                               "callable_property");
    assertCompileFails(holder + "internal fun bad(h: Holder<suspend () -> Int>): Int = h.value()", "only allowed from a suspend", "suspend_generic_property");
    assertCompileFails(holder + "internal suspend fun bad(h: Holder<(suspend () -> Int)?>): Int = h.value()", "nullable function property", "nullable_generic_property");
}

YK_TEST(suspend_do_condition_continue_paths) {
    const std::string prefix = "internal suspend fun test(n: Int): Boolean = false\ninternal suspend fun run(b: Boolean, x: String?) { do { ";
    assertCompileFails(prefix + "if (b) continue; val n = 1 } while (test(n)) }", "skipped by 'continue'", "skipped_local");
    assertCompileFails(prefix + "val n = if (b) continue else 1 } while (test(n)) }", "skipped by 'continue'", "skipped_in_initializer");
    assertCompileFails(prefix + "if (b) continue; val n = 1 } while (test(({ -> n })())) }", "skipped by 'continue'", "skipped_capture");
    assertCompileFails(prefix + "if (b) continue; if (x == null) break } while (test(x.length)) }", "on type 'String?'", "skipped_narrowing");
    assertCompileOkAndVerified(prefix + "val n = 1; if (b) continue; val unused = 2 } while (test(n)) }", "initialized_before_continue");
    assertCompileOkAndVerified(prefix + "if (x == null) break; if (b) continue } while (test(x.length)) }", "narrowed_before_continue");
}

YK_TEST(suspend_mixed_overload_priority) {
    const std::string calls = R"(
internal fun pick(x: Int): Int = x
internal suspend fun <T : AnyRef> pick(x: T): T = x
internal fun prefer(x: AnyRef): Int = 1
internal suspend fun <T : AnyRef> prefer(x: T): T = x
internal class Task {
    internal operator fun invoke(): Int = 0
    internal suspend operator fun <T : AnyRef> invoke(x: T): T = x
    internal suspend fun run(s: String): String = invoke(s)
}
internal class Worker {
    internal suspend fun run(s: String): String = work(s)
    internal suspend fun call(s: String): String = preferExt<String>(s)
}
internal fun Worker.preferExt(x: AnyRef): Int = 1
internal suspend fun <T : AnyRef> Worker.preferExt(x: T): T = x
internal fun Worker.work(x: Int): Int = x
internal suspend fun <T : AnyRef> Worker.work(x: T): T = x
internal class Factory {
    internal companion {
        internal fun create(x: Int): Int = x
        internal suspend fun <T : AnyRef> create(x: T): T = x
    }
    internal suspend fun build(s: String): String = create(s)
}
)";
    assertCompileOkAndVerified(calls + R"(
internal fun sync(t: Task, s: String): Int = t() + pick(1) + prefer(s)
internal suspend fun test(t: Task, w: Worker, s: String): String = t(w.work(t.invoke(pick(s))))
internal suspend fun explicitly(w: Worker, s: String): String = w.preferExt<String>(prefer<String>(s))
internal fun <T> make(): T = panic("unused")
internal fun factory(): Int = pick(make())
)",
                               "fallback_by_shape_type_and_receiver");
    assertCompileOkAndVerified(R"(
internal fun route(x: String): Int = 42
internal fun create(x: String): Int = 42
internal fun fallback(x: Int): Int = x
internal class Worker {
    internal companion {
        internal suspend fun <T> create(x: T): T = x
    }
    internal fun first(s: String): Int = route(s) + create(s)
    internal suspend fun second(s: String): String = fallback(s)
}
internal suspend fun <T> Worker.route(x: T): T = x
internal suspend fun <T> Worker.fallback(x: T): T = x
)",
                               "implicit_generic_candidates_preserve_top_level_calls");
    assertCompileOkAndVerified(R"(
internal fun choose(vararg x: Int): Int = 1
internal suspend fun <T> choose(vararg x: T): Int = 42
internal fun feed(x: (Int) -> Int): Int = 1
internal suspend fun <T> feed(x: suspend (String) -> T): T = x("s")
internal suspend fun pause(): Int = 42
internal fun first(): Int = choose(*arrayOf(1, 2)) + feed { n: Int -> n }
internal suspend fun second(): Int = choose(*arrayOf("s")) + feed { s: String -> pause() }
)",
                               "typed_lambda_and_spread_applicability");
    assertCompileFails(calls + R"(
internal fun early(): Int = pick(late())
internal class Hidden {
    private fun hidden(): Int = 42
}
internal fun late() = Hidden().hidden()
)",
                       "cannot access private method", "precheck_keeps_late_body_visibility");
    assertCompileFails(calls + R"(
internal fun early(): Int = pick(late())
internal suspend fun step(): Int = 42
internal fun late() = step()
)",
                       "only allowed from a suspend", "precheck_keeps_late_body_suspend_boundary");
    assertCompileFails(calls + "internal fun bad(t: Task, s: String): String = t(s)", "only allowed from a suspend", "generic_operator_suspends");
    assertCompileFails(calls + "internal suspend fun bad(s: String): String = prefer(s)", "return type mismatch", "expected_result_does_not_reselect");
    assertCompileFails(R"(
internal suspend fun pick(x: String): String = x
internal fun <T : AnyRef> pick(x: T): T = x
internal fun bad(s: String): String = pick(s)
)",
                       "only allowed from a suspend", "caller_does_not_reselect");
    assertCompileFails(R"(
internal class Task {
    private fun pick(x: String): String = x
    internal suspend fun <T : AnyRef> pick(x: T): T = x
}
internal suspend fun bad(t: Task, s: String): String = t.pick(s)
)",
                       "cannot access private method", "visibility_does_not_reselect");
    assertCompileFails(R"(
internal class Task {
    internal fun invoke(x: String): String = x
    internal suspend operator fun <T : AnyRef> invoke(x: T): T = x
}
internal suspend fun bad(t: Task, s: String): String = t(s)
)",
                       "requires 'operator fun invoke'", "operator_does_not_reselect");
    assertCompileFails(R"(
internal interface Left
internal interface Right
internal class Both : Left, Right
internal fun pick(x: Left): Int = 1
internal fun pick(x: Right): Int = 2
internal suspend fun <T : AnyRef> pick(x: T): Int = 3
internal suspend fun bad(): Int = pick(Both())
)",
                       "ambiguity", "ambiguous_ordinary_overloads_do_not_fall_back");
    assertCompileFails(R"(
internal fun pick(action: () -> Int): Int = action()
internal suspend fun <T> pick(action: suspend () -> T): T = action()
internal suspend fun pause(): Int = 1
internal suspend fun bad(): Int = pick { pause() }
)",
                       "only allowed from a suspend", "ordinary_lambda_body_does_not_reselect");
}

YK_TEST(suspend_mixed_overload_argument_expectations) {
    // 后备声明故意标为挂起，普通调用若误选后备便会越过挂起边界
    assertCompileOkAndVerified(R"(
internal fun pick(x: Long): Int = 42
internal suspend fun <T> pick(x: T): Int = 1
internal fun arrayPick(xs: Array<Long>): Int = 42
internal suspend fun <T> arrayPick(xs: T): Int = 1
internal fun pack(vararg xs: Long): Int = 42
internal suspend fun <T> pack(vararg xs: T): Int = 1
internal class Task {
    internal operator fun invoke(n: Int = 1, x: Long): Int = n
    internal suspend operator fun <T> invoke(n: Int = 1, x: T): Int = n
}
internal inline fun feed(action: () -> Int): Int = action()
internal suspend fun <T> feed(action: T): Int = 1
internal inline fun forward(action: () -> Int): Int = feed(action)
internal fun direct(): Int = pick(if (true) 1 else 2) + arrayPick(arrayOf(1))
internal fun named(t: Task): Int = t(x = -1) + t.invoke(x = if (true) 1 else 2, n = 3)
internal fun variable(x: Int): Int = pack(1, when (x) {
    0 -> 2
    else -> 3
})
internal suspend fun fallback(): Int = arrayPick(arrayOf("a")) + pack(*arrayOf(1, 2))
)",
                               "ordinary_argument_expectations_before_generic_fallback");
    assertCompileOkAndVerified(R"(
internal fun pick(x: Long): Int = 42
internal fun pick(x: String): Int = 2
internal suspend fun <T> pick(x: T): Int = 1
internal fun run(): Int = pick(if (true) 1 else 2)
internal fun keep(x: Int): Int = 42
internal suspend fun keep(x: Long): Int = 2
internal suspend fun <T> keep(x: T): Int = 1
internal fun exact(): Int = keep(if (true) 1 else 2)
)",
                               "existing_ordinary_ranking_precedes_contextual_retry");
    assertCompileFails(R"(
internal fun pick(x: Array<Long>): Int = 42
internal suspend fun <T> pick(x: T): Int = 1
internal fun run(): Int = pick(arrayOf("a"))
)",
                       "only allowed from a suspend", "array_element_mismatch_reaches_generic_fallback");
}

YK_TEST(suspend_mixed_overload_generic_reference_signatures) {
    const std::string declarations = R"(
internal fun <T> echo(x: T): T = x
internal fun <T> text(x: T): String = "text"
internal fun <T> tagged(prefix: String, x: T): T = x
internal fun <T : AnyRef> bounded(x: T): T = x
internal class Tag<B> {
    internal fun <T> tagged(prefix: B, x: T): T = x
}
internal fun byArity(s: String, fn: () -> String): Int = 1
internal suspend fun <T> byArity(s: T, fn: (T) -> T): Int = 42
internal fun byResult(s: String, fn: (String) -> Int): Int = 1
internal suspend fun <T> byResult(s: T, fn: (T) -> String): Int = 42
internal fun byBound(s: String, fn: (Int) -> Int): Int = 1
internal suspend fun <T> byBound(s: T, fn: (T) -> T): Int = 42
internal fun byParam(s: String, fn: (Int, String) -> String): Int = 1
internal suspend fun <T> byParam(s: T, fn: (String, T) -> T): Int = 42
internal fun byReceiver(s: String, fn: (Tag<String>, Int, String) -> String): Int = 1
internal suspend fun <T> byReceiver(s: T, fn: (Tag<String>, String, T) -> T): Int = 42
)";
    assertCompileOkAndVerified(declarations + R"(
internal fun ordinary(tag: Tag<Int>): Int = byParam("a", tag::tagged)
internal suspend fun select(tag: Tag<String>): Int {
    val a = byArity("a", ::echo)
    val b = byResult("b", ::text)
    val c = byParam("c", ::tagged)
    val d = byParam("d", tag::tagged)
    val e = byReceiver("e", Tag<String>::tagged)
    val f = byBound("f", ::bounded)
    return a + b + c + d + e + f
}
)",
                               "generic_reference_checks_arity_parameters_return_and_owner");
    assertCompileFails(declarations + "internal fun bad(): Int = byArity(\"a\", ::echo)", "only allowed from a suspend", "generic_reference_arity_requires_suspend");
}

YK_TEST(suspend_mixed_overload_constructor_references) {
    const std::string declarations = R"(
internal class Envelope(internal val text: String)
internal class Item<T>(internal val value: T)
internal enum Packet { Data(text: String), Empty }
internal enum Choice<T> { Some(value: T), None }
internal fun build(s: String, fn: () -> Envelope): Int = 1
internal suspend fun <T> build(s: T, fn: (T) -> Envelope): Int = 42
internal fun wrap(s: String, fn: (String) -> Int): Int = 1
internal suspend fun <T> wrap(s: T, fn: (T) -> Item<T>): Int = 42
internal fun pack(s: String, fn: (Int) -> Packet): Int = 1
internal suspend fun <T> pack(s: T, fn: (T) -> Packet): Int = 42
internal fun choose(s: String, fn: (Int) -> Choice<String>): Int = 1
internal suspend fun <T> choose(s: T, fn: (T) -> Choice<T>): Int = 42
)";
    assertCompileOkAndVerified(declarations + R"(
internal suspend fun run(): Int {
    val a = build("a", ::Envelope)
    val b = pack("b", Packet::Data)
    val c = pack("c", ::Data)
    val d = choose("d", Choice<String>::Some)
    val e = choose("e", Choice::Some)
    val f = wrap("f", ::Item)
    return a + b + c + d + e + f
}
)",
                               "constructor_reference_arity_and_variant_payload");
    assertCompileFails(declarations + "internal fun bad(): Int = build(\"a\", ::Envelope)", "only allowed from a suspend", "constructor_mismatch_reaches_generic_fallback");
}

YK_TEST(suspend_mixed_overload_dependency_fingerprints) {
    const std::string lib = R"(
namespace lib
public typealias Label = String
public fun choose(tag: Int, x: AnyRef): Int = 42
public suspend fun <T : AnyRef> choose(tag: Label, x: T): Int = 12
public inline fun <T : AnyRef> top(x: T): Int = choose(1, x)

public class Service {
    public suspend fun read(tag: Int, x: AnyRef): Int = 41
    public fun <T : AnyRef> read(tag: Label, x: T): Int = 11
}
public inline suspend fun <T : AnyRef> member(s: Service, x: T): Int = s.read(1, x)

public class Left<T>(internal val x: T)
public class Right<T>(internal val x: T)
public inline fun <T> Left<T>.route(): Int = 40
public inline suspend fun <T> Right<T>.route(): Int = 10
public inline fun <T> extension(x: Left<T>): Int = x.route()
)";
    const std::string app = R"(
import lib.*
internal fun direct(): Int = top("a") + extension(Left("b"))
internal suspend fun access(): Int = member(Service(), "c")
)";
    // 单独编译定义方。消费方是否另行调用同名候选，不应改变已用模板的契约
    yk::DiagnosticEngine libDiag("Lib.yk");
    const auto published = checkWithStd("lib", "Lib.yk", {{"lib", "Lib.yk", false, true, lib}}, libDiag);
    if (libDiag.hasErrors())
        throw yk::test::TestFailure(libDiag.items().front().message);
    auto check = [&](const std::string& extra) {
        yk::DiagnosticEngine diag("App.yk");
        const auto consumer = checkWithStd("app", "App.yk", {{"lib", "Lib.yk", true, true, lib}, {"app", "App.yk", false, true, app + extra}}, diag);
        if (diag.hasErrors())
            throw yk::test::TestFailure(diag.items().front().message);
        for (const auto& entry : consumer.importedBodyContracts) {
            if (entry.moduleName != "lib")
                continue;
            const auto found = std::ranges::find(published.exportedBodyContracts, entry.key, &yk::HirContractEntry::key);
            if (found == published.exportedBodyContracts.end() || found->hash != entry.hash)
                throw yk::test::TestFailure("dependency body fingerprint mismatch for " + entry.key);
        }
        for (auto prefix : {"gfunc:lib::top#", "gfunc:lib::member#", "gfunc:lib::extension#"})
            YK_ASSERT_TRUE(std::ranges::any_of(consumer.importedBodyContracts, [&](const auto& entry) { return entry.moduleName == "lib" && entry.key.starts_with(prefix); }));
    };
    check("");
    check(R"(
internal suspend fun more(): Int = choose("a", "b") + Service().read("c", "d") + Right("e").route()
)");
}

YK_TEST(suspend_plugin_preserves_mixed_overload_candidates) {
    const std::string source = R"(
internal fun pick(x: Int): Int = x
internal suspend fun <T> pick(x: T): Int = 2
internal class Task {
    internal operator fun invoke(n: Int): Int = n
    internal suspend operator fun <T> invoke(x: T): Int = 2
}
internal suspend fun <T> route(x: T): Int = pick(x)
internal suspend fun <T> apply(t: Task, x: T): Int = t(x)
internal suspend fun run(t: Task): Int = route(1) + route("s") + apply(t, 1) + apply(t, "s")
)";
    auto inspect = [](const YkPluginApi* api, YkPluginContext pass, void*) -> int {
        unsigned checked = 0;
        for (size_t i = 0; i < api->count(pass, 0); ++i) {
            auto fn = api->child(pass, 0, i);
            YkNodeInfo info{};
            if (!api->inspect(pass, fn, &info))
                return 0;
            if (info.kind != YK_NODE_FUNCTION || info.is_dependency || (std::string_view(info.name) != "route" && std::string_view(info.name) != "apply"))
                continue;
            for (size_t j = 0; j < info.child_count; ++j) {
                auto node = api->child(pass, fn, j);
                YkNodeInfo call{};
                if (!api->inspect(pass, node, &call))
                    return 0;
                if (call.kind != YK_NODE_CALL)
                    continue;
                if (call.binding != YK_BINDING_DEPENDENT || call.candidate_count != 2)
                    return api->error(pass, node, "expected a dependent call with both candidates");
                unsigned suspended = 0;
                for (size_t k = 0; k < call.candidate_count; ++k) {
                    YkNodeInfo target{};
                    if (!api->inspect(pass, api->candidate(pass, node, k), &target))
                        return 0;
                    if (target.bits & YK_CORO_FUNCTION_SUSPEND)
                        ++suspended;
                }
                if (suspended != 1)
                    return api->error(pass, node, "expected one ordinary and one suspend candidate");
                ++checked;
            }
        }
        return checked == 2;
    };
    YkPluginPass pass{YK_PLUGIN_ABI_VERSION, "contract", "mixed", inspect, nullptr};
    YkSourceFile file{"Dispatch.yk", source.data(), source.size()};
    YkCompileModuleOptions options{"dispatch", &file, 1, nullptr, 0, YK_COMPILE_BYTECODE, YK_ARCH_X64};
    std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> result(yk_compile_with_plugins(&options, &pass, 1), yk_compile_result_destroy);
    YK_ASSERT_TRUE(result);
    if (!yk_compile_succeeded(result.get()))
        throw test::TestFailure(yk_compile_diag_at(result.get(), 0)->message);
}

YK_TEST(suspend_operator_invoke_resolution) {
    assertCompileOkAndVerified(R"(
internal class Worker(internal val delta: Int)
internal suspend operator fun Worker.invoke(n: Int = 2): Int = delta + n
internal val task = Worker(1)
internal object Entry {
    internal suspend operator fun invoke(): Int = task()
}
internal class Generic<T>(internal val value: T)
internal suspend operator fun <T> Generic<T>.invoke(): T = value
internal class Method {
    internal suspend operator fun <T> invoke(x: T): T = x
}
internal interface Action {
    internal suspend operator fun invoke(n: Int = 1): Int
}
internal class Explicit {
    internal suspend fun invoke(): Int = 1
}
internal interface Source {
    internal val worker: Worker
    internal val callback: suspend (Int) -> Int
}
internal interface Derived : Source {
    internal suspend fun perform(): Int = worker(3) + callback(1)
}
internal class Input
internal val Input.worker: Worker get() = Worker(1)
internal suspend fun Input.perform(): Int = worker(3)
internal suspend fun read(input: Input): Int = input.worker(2)
internal class Holder(internal val worker: Worker) {
    internal suspend fun run(): Int = worker(1)
}
internal class Batch
internal class Runner {
    internal suspend operator fun Batch.invoke(n: Int): Int = n
    internal suspend fun run(job: Batch): Int = job(3)
}
internal suspend fun properties(source: Source, holder: Holder?, worker: Worker?): Int {
    val safe = holder?.worker(3) ?: 0
    return safe + source.worker(2) + if (worker == null) 0 else worker(4)
}
internal suspend fun run(local: Worker, a: Action, m: Method, e: Explicit): Int {
    val item = Generic(2)
    return local() + Worker(2)(n = 2) + task() + Entry() + item() + a() + m(2) + e.invoke()
}
)",
                               "suspend_operator_kinds");
    assertCompileOkAndVerified("internal class Task\ninternal suspend operator fun <T> Task.invoke(n: T): T = n\ninternal fun f(): Int = 1\ninternal fun run(f: Int): Int = f()", "unrelated_extension_keeps_function");
    assertCompileFails("internal class Job { internal val invoke: suspend (Int) -> Int = { it } }\ninternal suspend fun run(): Int = Job()(1)", "unresolved method 'invoke'", "property_named_invoke_is_not_operator");
    assertCompileFails("internal class Job { internal suspend fun invoke(): Int = 1 }\ninternal suspend fun run(job: Job): Int = job()", "requires 'operator fun invoke'", "named_invoke_is_not_operator");
    assertCompileFails("internal interface Job { internal suspend fun invoke(): Int }\ninternal suspend fun run(job: Job): Int = job()", "requires 'operator fun invoke'", "interface_invoke_is_not_operator");
    assertCompileFails("internal class Job\ninternal suspend operator fun Job.invoke(): Int = 1\ninternal fun run(job: Job): Int = job()", "only allowed from a suspend", "suspend_extension_operator_boundary");
}

YK_TEST(suspend_extension_invoke_follows_named_functions) {
    assertCompileOkAndVerified(R"(
internal class Worker
internal suspend operator fun Worker.invoke(n: Int = 2): Int = n
internal fun f(): Int = 42
internal fun direct(f: Worker): Int = f()
internal fun local(f: Worker): Int {
    fun f(value: Long): Int = 42
    return f(if (true) 1 else 2)
}
internal suspend fun forced(f: Worker): Int = f.invoke()
internal suspend fun omitted(f: Worker): Int = f(7)
)",
                               "named_function_precedes_suspending_extension");
    assertCompileOkAndVerified(R"(
internal suspend operator fun <T : AnyRef> T.invoke(): Int = 2
internal fun f(): Int = 42
internal fun run(f: Int): Int = f()
internal fun <T : AnyRef> via(value: T): Int = 42
internal fun pick(via: String): Int = via("matched")
)",
                               "named_function_precedes_generic_extension");
    assertCompileFails(R"(
internal class Worker
internal operator fun Worker.invoke(): Int = 2
internal suspend fun f(): Int = 42
internal fun run(f: Worker): Int = f()
)",
                       "only allowed from a suspend", "selected_suspending_function_cannot_fall_back");
    assertCompileFails(R"(
internal class Worker
internal operator fun Worker.invoke(): Int = 2
internal fun f(x: Int = 1): Int = x
internal fun f(x: String = "s"): Int = x.length
internal fun run(f: Worker): Int = f()
)",
                       "ambiguity", "ambiguous_named_functions_cannot_fall_back");
    assertCompileFails(R"(
internal class Worker
internal suspend operator fun Worker.invoke(): Int = 2
internal fun f(x: String): Int = x.length
internal fun run(f: Worker): Int = f()
)",
                       "only allowed from a suspend", "extension_fallback_checks_suspension");
}

YK_TEST(suspend_local_vararg_calls_and_references) {
    assertCompileOkAndVerified(R"(
internal fun ordinary(seed: Int): Int {
    fun count(vararg items: Int): Int = seed + items.size
    val ref: (List<Int>) -> Int = ::count
    return count() + count(1, 2, 3) + count(*arrayOf(4, 5)) + ref(listOf(6))
}
internal suspend fun bump(n: Int): Int = n + 1
internal suspend fun run(seed: Int): Int {
    suspend fun count(vararg items: Int): Int = bump(seed + items.size)
    suspend fun collect(base: Int = bump(1), vararg items: Int, finish: suspend (Int) -> Int): Int = finish(base + items.size)
    val ref: suspend (List<Int>) -> Int = ::count
    val a = count() + count(1, bump(2), *listOf(3)) + ref(listOf(4))
    val b = collect(items = *arrayOf(1, 2)) { bump(it) }
    return a + b + collect(1, 2, 3, { bump(it) })
}
internal suspend fun <T : AnyRef> use(value: T): T {
    suspend fun first(vararg items: T): T = items[0]
    val ref: suspend (List<T>) -> T = ::first
    return ref(listOf(first(value, value)))
}
internal suspend fun check(): String = use("s")
)",
                               "local_vararg_list_signature");
    assertCompileFails("internal fun bad(): Int { suspend fun count(vararg items: Int): Int = items.size\nreturn count(1, 2) }", "only allowed from a suspend", "local_vararg_suspend_boundary");
    assertCompileFails("internal suspend fun bad(): Int { suspend fun count(vararg items: Int): Int = items.size\nreturn count(*arrayOf(\"s\")) }", "element type mismatch", "local_vararg_wrong_spread");
    assertCompileFails("internal fun bad(): (Int) -> Int { fun count(vararg items: Int): Int = items.size\nreturn ::count }", "no matching overload for local function reference", "local_vararg_reference_requires_list");
    assertCompileFails("internal fun bad() { fun f(vararg a: Int, vararg b: Int) {} }", "at most one 'vararg'", "local_vararg_repeated");
    assertCompileFails("internal fun bad() { fun f(vararg a: Int = 1) {} }", "'vararg' parameter cannot have a default", "local_vararg_default");
    assertCompileFails("internal fun bad() { fun f(vararg a: Int, n: Int) {} }", "'vararg' parameter must be the last parameter", "local_vararg_position");
}

YK_TEST(suspend_local_vararg_overload_priority) {
    const std::string head = R"(
internal class Worker
internal operator fun Worker.invoke(vararg values: Int): Int = values.size
internal fun run(worker: Worker): Int {
    fun count(vararg values: Int): Int = values.size
    suspend fun count(vararg values: String): Int = values.size
    suspend fun worker(vararg values: String): Int = values.size
)";
    assertCompileOkAndVerified(head + R"(
    return count(1, 2) + count(*listOf(3)) + worker(4, 5) + worker(*arrayOf(6))
}
)",
                               "local_vararg_overload_and_extension_fallback");
    assertCompileFails(head + "return count(*listOf(\"s\")) }", "only allowed from a suspend", "local_vararg_spread_selects_suspending_overload");
    assertCompileFails(head + "return worker(\"s\") }", "only allowed from a suspend", "local_vararg_suspending_match_precedes_extension");
    assertCompileFails(head + "return count() }", "ambiguity", "local_vararg_empty_ambiguity");
}

YK_TEST(suspend_generic_vararg_invoke) {
    const std::string declarations = R"(
internal class Pack {
    internal suspend operator fun <T> invoke(vararg items: T): Int = items.size
}
internal class Apply
internal suspend operator fun <T, R> Apply.invoke(vararg items: T, finish: suspend (T) -> R): R = finish(items[0])
internal suspend fun bump(n: Int): Int = n + 1
)";
    assertCompileOkAndVerified(declarations + R"(
internal suspend fun run(pack: Pack, apply: Apply): Int {
    val a = pack(1, 2, 3) + pack.invoke("a", "b") + pack.invoke<Int>()
    val b = pack(*arrayOf(1, 2)) + pack.invoke(*listOf("s"))
    val c = apply(1, 2, 3) { bump(it) }
    val d = apply.invoke(*arrayOf(4, 5), { bump(it) })
    return a + b + c + d
}
)",
                               "generic_member_and_extension_vararg_invoke");
    assertCompileFails(declarations + "internal fun bad(pack: Pack): Int = pack(1, 2, 3)", "only allowed from a suspend", "generic_vararg_member_still_suspends");
    assertCompileFails(declarations + "internal fun bad(apply: Apply): Int = apply(1, 2) { bump(it) }", "only allowed from a suspend", "generic_vararg_extension_still_suspends");

    const std::string fallback = R"(
internal class Ticket
internal suspend operator fun Ticket.invoke(vararg items: Int): Int = items.size
internal fun <T : AnyRef> ticket(vararg items: T): Int = items.size
)";
    assertCompileOkAndVerified(fallback + R"(
internal fun named(ticket: Ticket): Int = ticket("a", "b") + ticket(*arrayOf("s"))
internal suspend fun extension(ticket: Ticket): Int = ticket(1, 2) + ticket(*arrayOf(3, 4))
)",
                               "vararg_named_generic_then_extension");
    assertCompileFails(fallback + "internal fun bad(ticket: Ticket): Int = ticket(*arrayOf(1, 2))", "only allowed from a suspend", "vararg_bound_mismatch_uses_extension");
    assertCompileOkAndVerified(R"(
internal class Worker
internal operator fun Worker.invoke(vararg items: Int, block: (String) -> Int): Int = block("ok")
internal suspend fun <R> worker(vararg items: Int, block: (Int) -> R): Int = items.size
internal fun run(worker: Worker): Int = worker(1, 2) { s: String -> s.length }
)",
                               "vararg_trailing_lambda_signature_before_inference");
}

YK_TEST(ordinary_member_and_extension_vararg_invoke) {
    assertCompileOkAndVerified(R"(
internal class Pack {
    internal operator fun invoke(vararg items: Int): Int = items.size
}
internal class Apply
internal operator fun Apply.invoke(vararg items: Int, finish: (Int) -> Int): Int = finish(items[0])
internal class Worker
internal class Scope {
    internal operator fun Worker.invoke(vararg items: Int): Int = items.size
    internal fun scoped(worker: Worker): Int = worker() + worker(1, 2, 3) + worker.invoke(*arrayOf(4, 5))
}
internal fun run(pack: Pack, apply: Apply): Int {
    val a = pack() + pack(1, 2, 3) + pack.invoke(*arrayOf(1, 2))
    return a + apply(1, 2, 3) { it + 1 } + apply.invoke(*listOf(4, 5), { it })
}
)",
                               "ordinary_member_and_extension_vararg_invoke");
    assertCompileFails(R"(
internal class Worker
internal operator fun Worker.invoke(n: Int = 1): Int = n
internal operator fun Worker.invoke(s: String = "ok"): Int = s.length
internal fun run(worker: Worker): Int = worker()
)",
                       "ambiguous call to extension function 'invoke'", "ambiguous_extension_defaults");
}

YK_TEST(suspend_operator_inheritance) {
    assertCompileOkAndVerified(R"(
internal interface Call<T> { internal suspend operator fun invoke(item: T): T }
internal interface Middle<T> : Call<T> { internal override suspend fun invoke(item: T): T }
internal class Leaf : Middle<String> { internal override suspend fun invoke(item: String): String = item }
internal class Adapter(value: Call<String>) : Call<String> by value
internal interface Default : Call<String> { internal override suspend fun invoke(item: String): String = item }
internal class Derived : Default
internal interface Plain { internal suspend fun invoke(item: String): String = item }
internal interface Joint : Plain, Call<String>
internal class Both : Plain, Call<String>
internal interface Add { internal operator fun plus(n: Int): Int }
internal class Sum : Add { internal override fun plus(n: Int): Int = n }
internal fun total(): Int = Sum() + 3
internal suspend fun run(mid: Middle<String>, both: Joint): String {
    val x = Leaf()
    return x("a") + mid("b") + Adapter(x)("c") + Derived()("d") + both("e") + Both()("f")
}
)",
                               "inherited_operator_across_dispatch");
    assertCompileFails(R"(
internal interface Plain { internal suspend fun invoke(n: Int): Int = n }
internal interface Op { internal suspend operator fun invoke(n: Int): Int }
internal class Both : Plain, Op
internal class Other : Plain
internal suspend fun bad(x: Other): Int = x(1)
)",
                       "requires 'operator fun invoke'", "shared_default_does_not_grant_operator");
    assertCompileFails(R"(
internal interface Op { internal suspend operator fun invoke(n: Int): Int }
internal class Worker : Op {
    internal override suspend fun invoke(n: Int): Int = n
    internal suspend fun invoke(s: String): Int = s.length
}
internal suspend fun bad(x: Worker): Int = x("plain")
)",
                       "requires 'operator fun invoke'", "operator_on_matching_overload_only");
    assertCompileFails(R"(
internal interface Op { internal suspend operator fun invoke(n: Int): Int }
internal class Worker : Op { internal override suspend fun invoke(n: Int): Int = n }
internal fun bad(): Int = Worker()(1)
)",
                       "only allowed from a suspend", "inherited_operator_still_suspends");
}

YK_TEST(suspend_loop_writes_follow_lexical_binding) {
    const std::string head = R"(
internal suspend fun tick(): Boolean = true
internal suspend fun run(seed: String?): Int {
    var text = seed
    val read = { text?.length }
    if (text == null) return 0
)";
    auto reject = [&](const std::string& body, const char* label) { assertCompileFails(head + body + "\n}", "on type 'String?'", label); };
    reject("while (tick()) { val n = text.length; text = null }\nreturn read() ?: 0", "captured_var_loop_reentry");
    reject("while (tick()) { text = null; break }\nreturn text.length", "captured_var_loop_exit");
    reject("for (n in 0..3) { if (tick()) text = null }\nreturn text.length", "captured_var_for_exit");
    reject("do { text = null } while (tick())\nreturn text.length", "captured_var_do_exit");
    reject("do { if (text == null) break } while (if (text.length == 2) { text = null; continue } else tick())\nreturn 1", "do_condition_reentry");
    assertCompileOkAndVerified(head + "while (tick()) { var text: String? = null; text = null }\nreturn text.length\n}", "captured_var_shadow");
    assertCompileOkAndVerified(head + "do { var text: String? = null } while (if (tick()) { text = null; true } else false)\nreturn text.length\n}", "do_condition_shadow");
}

YK_TEST(suspend_defer_smart_cast_lifetime) {
    const std::string prefix = R"(
internal var seen = 0
internal suspend fun tick(): Boolean = false
internal suspend fun run(seed: String?, flag: Boolean): Int {
    var text = seed
)";
    const std::string narrowed = "if (text == null) return 0\n";
    auto reject = [&](const std::string& body, const char* label) { assertCompileFails(prefix + body + "\n}", "on type 'String?'", label); };
    auto accept = [&](const std::string& body, const char* label) { assertCompileOkAndVerified(prefix + body + "\n}", label); };

    // 登记不执行清理，返回值先于清理求值。后登记的清理先执行
    assertCompileFails("internal fun run(seed: String?): Int { var text = seed; defer { text = \"yes\" }; return text.length }", "on type 'String?'", "sync_defer_cannot_narrow_return");
    reject("defer { text = \"yes\" }; tick(); return text.length", "defer_cannot_narrow_return");
    accept(narrowed + "defer { text = null }; defer { seen = text.length }; tick(); return text.length", "defer_narrowing_before_write");
    reject(narrowed + "defer { seen = text.length }; defer { text = null }; tick(); return 1", "later_defer_writes_first");
    reject(narrowed + "defer { seen = text.length }; return if (tick()) { text = null; 1 } else 0", "return_value_writes_before_defer");
    reject(narrowed + "if (flag) { defer { text = null }; text = \"ok\" }; tick(); return text.length", "defer_invalidates_at_exit");

    // 只读捕获仍用共享存储。不同作用域的同名变量、闭包内同号的局部量不会覆盖外部绑定
    const std::string reader = "val read = { text?.length ?: 0 }\n" + narrowed + "defer { seen = text.length }\n";
    reject(reader + "text = null; tick(); return read()", "defer_observes_box_write");
    accept(reader + "defer { var text: String? = null; text = null }; tick(); return read()", "defer_shadow_keeps_box");
    reject("val clear = { text = null }\n" + narrowed + "defer { seen = text.length }; tick(); clear(); return 1", "defer_writable_capture");
    reject("val clear = { text = null }\n" + narrowed + "defer { seen = text.length }; tick(); return 1", "defer_writable_capture_only_suspends");
    reject(narrowed + "defer { val clear = { text = null }; clear(); seen = text.length }; tick(); return 1", "writer_inside_defer");
    accept(narrowed + "defer { val read = { text?.length ?: 0 }; seen = text.length + read() }; tick(); return 1", "reader_inside_defer");
    accept(narrowed + "if (flag) { defer { seen = text.length }; var text: String? = null; text = null }; tick(); return text.length", "declaration_after_defer_shadows");
    reject(narrowed + "if (flag) { defer { seen = text.length }; var text = seed; if (text == null) return 0; defer { seen = text.length }; text = null }; tick(); return 1", "defer_writes_shadow_after_second_registration");
    accept(narrowed + "if (flag) { defer { seen = text.length }; var text = seed; text = null; if (text == null) return 0; defer { seen = text.length } }; tick(); return 1", "defer_shadow_written_before_second_registration");
    assertCompileOkAndVerified(R"(
internal fun run(seed: String?): Int {
    var text = seed
    if (text == null) return 0
    if (true) {
        defer {
            val write = { var n = 1; n = 0 }
            write()
        }
    }
    return text.length
}
)",
                               "defer_closure_local_independent");

    // do 的条件在本层清理之前、内层清理之后求值，标签跳转同理
    reject("do { if (text == null) break; defer { seen = text.length } } while (if (tick()) { text = null; true } else false); return 1", "do_condition_writes_before_defer");
    accept("do { if (text == null) break; defer { text = null }; if (flag) continue } while (tick() && text.length > 0); return 1", "do_defer_after_condition");
    reject("do { if (text == null) break; if (flag) { defer { text = null }; text = \"ok\"; continue } } while (tick() && text.length > 0); return 1", "inner_defer_before_do_condition");
    reject(R"(
    outer@ do {
        if (text == null) break
        do {
            defer { text = null }
            text = "ok"
            continue@outer
        } while (tick())
        if (text == null) break
    } while (tick() && text.length > 0)
    return 1
)",
           "labeled_continue_defer_before_condition");
}
