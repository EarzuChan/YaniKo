#include "frontend/typechecker.hpp"
#include "frontend/parser.hpp"
#include "frontend/lexer.hpp"
#include "backend/bytecode_emitter.hpp"
#include "lowering/lowering.hpp"
#include "frontend/hir_verify.hpp"
#include "frontend/hir_visit.hpp"
#include "test_framework.hpp"
#include "yaniko/compiler.h"
#include "yaniko/runtime.h"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_set>

namespace yk {
extern thread_local int compileFault;
}

namespace {
thread_local const char* failSite = nullptr;
thread_local std::unordered_set<void*> live;
thread_local bool sawImports = false;
using Result = std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)>;
Result compile(const std::string& src) {
    YkCompileOptions opts{"probe", "a.yk", src.data(), src.size(), YK_COMPILE_BYTECODE, YK_ARCH_X64};
    return Result(yk_compile(&opts), yk_compile_result_destroy);
}
} // namespace

extern "C" void* ykvm_test_calloc(size_t count, size_t size, const char* site) {
    if (failSite && strstr(site, "YkVmBoundImport"))
        sawImports = true;
    if (failSite && strstr(site, failSite))
        return nullptr;
    void* ptr = std::calloc(count, size);
    if (failSite && sawImports && ptr)
        live.insert(ptr);
    return ptr;
}
extern "C" void ykvm_test_free(void* ptr) {
    if (failSite)
        live.erase(ptr);
    std::free(ptr);
}

YK_TEST(vm_partial_module_cleanup) {
    auto res = compile(R"(
struct TripleValue(val x: Long, val y: Long, val z: Long)
val VALUE = TripleValue(1L,2L,3L)
object Sample { val text = "ok" }
fun main() { println(Sample.text) }
)");
    YK_ASSERT_EQ(yk_compile_succeeded(res.get()), 1);
    size_t size = 0;
    auto data = yk_compile_output_bytes(res.get(), &size);
    yk_vm_install();
    std::string leaks;
    for (auto site : {"YkVmValue", "global_agg_size", "YkString*", "YkSingletonSlot"}) {
        auto space = yk_space_create();
        yk_space_register_std_natives(space);
        YK_ASSERT_EQ(yk_space_load_module_file(space, YK_STD_YKB_PATH, nullptr, 0), YK_OK);
        sawImports = false;
        failSite = site;
        auto status = yk_space_load_module(space, data, size, nullptr, 0);
        failSite = nullptr;
        yk_space_destroy(space);
        YK_ASSERT_TRUE(sawImports);
        YK_ASSERT_EQ(status, YK_ERR_OOM);
        if (!live.empty())
            leaks += std::string(site) + " ";
        live.clear();
    }
    YK_ASSERT_EQ(leaks, std::string());
}

YK_TEST(compiler_diagnostic_lifetime) {
    auto base = compile("fun a(): Int = missing");
    yk::compileFault = 1;
    auto result = compile("fun a(): Int = missing");
    yk::compileFault = 0;
    auto n = yk_compile_diag_count(base.get());
    YK_ASSERT_TRUE(n > 0);
    YK_ASSERT_EQ(yk_compile_diag_count(result.get()), n + 1);
    for (size_t i = 0; i < n; ++i) {
        auto d = yk_compile_diag_at(result.get(), i);
        YK_ASSERT_EQ(std::string(d->file), std::string("a.yk"));
        YK_ASSERT_EQ(std::string(d->message), std::string(yk_compile_diag_at(base.get(), i)->message));
    }
    YK_ASSERT_CONTAINS(std::string(yk_compile_diag_at(result.get(), n)->message), "internal compiler error");
}

YK_TEST(compiler_diagnostic_oom) {
    struct Reset {
        ~Reset() {
            yk::compileFault = 0;
        }
    } reset;
    yk::compileFault = 2;
    auto result = compile("fun a(): Int = missing");
    YK_ASSERT_EQ(yk_compile_succeeded(result.get()), 0);
    size_t n = 1;
    YK_ASSERT_TRUE(!yk_compile_output_bytes(result.get(), &n) && n == 0);
}

YK_TEST(inline_lvalue_recursion) {
    for (const std::string src : {"inline fun f(a: Array<Int>): Int { a[f(a)] = 1; return 0 }", "inline fun f(a: Array<Int>): Int { a[g(a)] = 1; return 0 }\ninline fun g(a: Array<Int>): Int = f(a)",
                                  "inline fun f(): Array<Int> { f()[0] = 1; return arrayOf(0) }", "struct V(var x: Int) { mutating fun incX() { x++ } }\ninline fun f(a: Array<V>): Int { a[f(a)].incX(); return 0 }",
                                  "class G { operator fun get(i: Int,j: Int): Int = i\noperator fun set(i: Int,j: Int,v: Int) {} }\ninline fun f(g: G): Int { g[0,f(g)] = 1; return 0 }"}) {
        auto r = compile(src);
        YK_ASSERT_TRUE(yk_compile_diag_count(r.get()) > 0);
        YK_ASSERT_CONTAINS(std::string(yk_compile_diag_at(r.get(), 0)->message), "recursive");
    }
    auto ok = compile("inline fun id(x: Int): Int = x\nfun main(): Int = id(id(3))");
    YK_ASSERT_EQ(yk_compile_succeeded(ok.get()), 1);
}

YK_TEST(inline_depth_diagnostic) {
    std::string src = "fun main(): Int = f0()\n";
    for (int i = 0; i < 70; ++i)
        src += "inline fun f" + std::to_string(i) + "(): Int = f" + std::to_string(i + 1) + "()\n";
    auto r = compile(src + "inline fun f70(): Int = 1");
    YK_ASSERT_TRUE(yk_compile_diag_count(r.get()) > 0);
    YK_ASSERT_CONTAINS(std::string(yk_compile_diag_at(r.get(), 0)->message), "inline expansion depth");
}

YK_TEST(hir_structure_clone_and_transform) {
    using namespace yk;
    HirModule mod;
    HirBuilder builder(mod.types);
    HirExpr root;
    root.kind = HirExpr::Kind::Block;
    uint32_t expected = 0;
    auto leaf = [&]() { return builder.integer(mod.types.intType(), ++expected, {}); };
    root.object = leaf();
    root.indexExpr = leaf();
    root.safeAction = leaf();
    root.fallbackExpr = leaf();
    root.operand = leaf();
    root.lhs = leaf();
    root.rhs = leaf();
    root.arrayInitBody = leaf();
    root.cond = leaf();
    root.thenBranch = leaf();
    root.elseBranch = leaf();
    root.whenSubject = leaf();
    root.tailExpr = leaf();
    root.returnValue = leaf();
    root.templateExprs.push_back(leaf());
    root.enumPayloadArgs.push_back(leaf());
    root.arrayElems.push_back(leaf());
    root.closureCaptureExprs.push_back(leaf());
    auto fill = [&](HirLValue& lv) {
        lv.rootExpr = leaf();
        auto& step = lv.steps.emplace_back();
        step.indexExpr = leaf();
        step.indexArgs.push_back(leaf());
        step.indexArgs.push_back(leaf());
    };
    root.isMutatingCall = true;
    fill(root.mutatingLValue);
    auto& arg = root.callArgs.emplace_back();
    arg.value = leaf();
    arg.isMutPtr = true;
    fill(arg.mutPtrLValue);
    auto& entry = root.whenEntries.emplace_back();
    entry.body = leaf();
    entry.conditions.emplace_back().expr = leaf();
    root.closureFunc = std::make_unique<HirFunction>();
    root.closureFunc->body = leaf();
    root.closureFunc->captures.emplace_back();
    for (unsigned k = 0; k <= static_cast<unsigned>(HirStmt::Kind::Expr); ++k) {
        auto& st = *root.stmts.emplace_back(std::make_unique<HirStmt>());
        st.kind = static_cast<HirStmt::Kind>(k);
        st.expr = leaf();
        if (st.kind == HirStmt::Kind::Assign)
            fill(st.lvalue);
        if (st.kind == HirStmt::Kind::LocalFunc) {
            st.localFunc = std::make_unique<HirFunction>();
            st.localFunc->body = leaf();
        }
        if (st.kind == HirStmt::Kind::For) {
            st.value = leaf();
            st.iterable = leaf();
            st.cond = leaf();
            st.body = leaf();
        }
    }
    for (unsigned k = 0; k <= static_cast<unsigned>(HirExpr::Kind::UncheckedRefCast); ++k) {
        auto& e = root.arrayElems.emplace_back(leaf());
        e->kind = static_cast<HirExpr::Kind>(k);
    }
    auto copy = cloneHir(root);
    unsigned count = 0;
    transformHir(
        *copy,
        [&]<class T>(T& ptr) {
            if constexpr (std::is_same_v<T, std::unique_ptr<HirExpr>>) {
                ++count;
                YK_ASSERT_TRUE(builder.replace(ptr, builder.integer(mod.types.intType(), 77, {})));
            }
        },
        [](auto&) { return true; });
    YK_ASSERT_EQ(count, expected);
    YK_ASSERT_EQ(root.object->rawIntBits, 1u);
    YK_ASSERT_EQ(copy->object->rawIntBits, 77u);
    mod.globals.emplace_back().initExpr = cloneHir(root);
    unsigned seen = 0, captures = 0;
    walkHir(mod, [&]<class T>(const T&) {
        if constexpr (std::is_same_v<T, HirExpr>)
            ++seen;
        if constexpr (std::is_same_v<T, HirCapture>)
            ++captures;
        return true;
    });
    YK_ASSERT_EQ(seen, expected + 1);
    YK_ASSERT_EQ(captures, 1u);
}

YK_TEST(hir_verifier_reports_node) {
    using namespace yk;
    HirModule mod;
    auto& f = mod.functions.emplace_back();
    f.name = "probe";
    f.sourceFile = "probe.yk";
    f.returnType = mod.types.intType();
    HirBuilder b(mod.types);
    f.body = b.integer(f.returnType, 42, {42, 3});
    YK_ASSERT_FALSE(b.replace(f.body, b.integer(mod.types.longType(), 0, {})));
    DiagnosticEngine valid("test");
    YK_ASSERT_TRUE(verifyHir(mod, valid));
    using E = HirExpr::Kind;
    for (auto kind : {E::ParamRef, E::Call, E::BoolLit, E::Break, E::ClosureCreate, E::VirtualCall, E::NullLit, E::InlineReturn}) {
        f.body->kind = kind;
        f.body->symbolId = 10;
        uint32_t id = 0;
        for (bool full : {false, true}) {
            DiagnosticEngine d("test");
            YK_ASSERT_FALSE(verifyHir(mod, d, {{&id, 1}, full}));
            YK_ASSERT_EQ(d.items().front().line, 42u);
            YK_ASSERT_EQ(d.items().front().file, std::string("probe.yk"));
        }
    }
}

YK_TEST(hir_verifier_result_types) {
    using namespace yk;
    HirModule mod;
    auto& f = mod.functions.emplace_back();
    f.name = "result";
    f.returnType = mod.types.intType();
    HirBuilder b(mod.types);
    uint32_t id = 0;
    for (bool full : {false, true}) {
        f.isExprBody = true;
        f.body = b.integer(mod.types.longType(), 7, {});
        DiagnosticEngine expr("result.yk");
        YK_ASSERT_FALSE(verifyHir(mod, expr, {{&id, 1}, full}));
        YK_ASSERT_CONTAINS(expr.items().front().message, "expression body result type mismatch");

        f.isExprBody = false;
        auto ret = std::make_unique<HirExpr>();
        ret->kind = HirExpr::Kind::Return;
        ret->type = mod.types.nothingType();
        ret->returnValue = std::move(f.body);
        f.body = std::move(ret);
        DiagnosticEngine stmt("result.yk");
        YK_ASSERT_FALSE(verifyHir(mod, stmt, {{&id, 1}, full}));
        YK_ASSERT_CONTAINS(stmt.items().front().message, "return type mismatch");
    }
}

YK_TEST(hir_template_rejects_mismatched_references) {
    using namespace yk;
    for (bool local : {false, true}) {
        DiagnosticEngine diag("score.yk");
        Lexer lex("fun <T> score(x: T): Int { val temp = x; return 7 }\nfun main(): Int = score(1) + score(2L)", diag);
        Parser parser(lex.tokenize(), diag);
        auto ast = parser.parseModule();
        TypeChecker checker("probe", "score.yk", diag);
        checker.checkFiles({{"probe", "score.yk", false, true, &ast}}, [local](const HirTemplate& t, const HirFunction& sample, const HirModule& mod) {
            std::vector<TemplateEdit> edits;
            if (t.name == "score") {
                // 两个实例共享源码位置，参数和局部变量的类型却随 T 而变。
                auto ref = std::make_unique<HirExpr>();
                ref->kind = local ? HirExpr::Kind::LocalRef : HirExpr::Kind::ParamRef;
                ref->symbolId = local ? sample.body->stmts.at(0)->varId : sample.params.at(0).id;
                ref->type = mod.types.intType();
                walkHir(*sample.body, [&]<class T>(const T& node) {
                    if constexpr (std::is_same_v<T, HirExpr>)
                        if (node.kind == HirExpr::Kind::IntLit)
                            ref->loc = node.loc;
                    return true;
                });
                edits.push_back({ref->loc, std::move(ref)});
            }
            return edits;
        });
        YK_ASSERT_TRUE(diag.hasErrors());
        const std::string expected = local ? "local reference type mismatch" : "parameter reference type mismatch";
        YK_ASSERT_CONTAINS(diag.items().front().message, expected);
    }
}

YK_TEST(hir_type_template_instances) {
    using namespace yk;
    DiagnosticEngine diag("box.yk");
    Lexer lex(R"(
class Box<T>(val x: T) { fun read(): T = x }
class Unused<T>(val x: T)
fun main(): Int = Box(1).read() + Box(2L).read().toInt()
)",
              diag);
    Parser parser(lex.tokenize(), diag);
    auto ast = parser.parseModule();
    TypeChecker checker("probe", "box.yk", diag);
    auto mod = checker.checkFiles({{"probe", "box.yk", false, true, &ast}});
    YK_ASSERT_FALSE(diag.hasErrors());
    std::unordered_set<TypeId> owners;
    bool unused = false;
    for (const auto& t : mod.templates) {
        if (t.typeDeclaration && t.name == "Box")
            owners.insert(t.typeInstances.begin(), t.typeInstances.end());
        if (t.typeDeclaration && t.name == "Unused")
            unused = t.typeInstances.empty();
    }
    YK_ASSERT_TRUE(unused);
    YK_ASSERT_EQ(owners.size(), 2u);
    for (const auto& t : mod.templates)
        if (!t.typeDeclaration && t.name == "read")
            for (auto id : t.instances)
                YK_ASSERT_EQ(owners.erase(mod.functions.at(id).ownerStructType), 1u);
    YK_ASSERT_TRUE(owners.empty());
}

YK_TEST(hir_template_refresh) {
    using namespace yk;
    const std::string src = R"(
public var state: Int = 0
class Item
public fun <T> score(x: T): Int = 7
public inline fun <T> wrapped(x: T): Int = score(x)
fun main(): Int = wrapped(1) + score(1L) + score("abc") + score(Item())
)";
    DiagnosticEngine diag("Demo.yk");
    Lexer lex(src, diag);
    Parser parser(lex.tokenize(), diag);
    auto ast = parser.parseModule();
    TypeChecker checker("probe", "Demo.yk", diag);
    unsigned edits = 0;
    auto mod = checker.checkFiles({{"probe", "Demo.yk", false, true, &ast}}, [&](const HirTemplate& t, const HirFunction& sample, const HirModule& logical) {
        std::vector<TemplateEdit> result;
        if (t.name == "score") {
            ++edits;
            YK_ASSERT_EQ(t.parameters.size(), 1u);
            YK_ASSERT_EQ(t.instances.size(), 3u);
            YK_ASSERT_EQ(sample.body->rawIntBits, 7u);
            result.push_back({sample.body->loc, HirBuilder(logical.types).integer(sample.returnType, 11, sample.body->loc)});
        }
        return result;
    });
    if (diag.hasErrors())
        throw test::TestFailure(diag.items().front().message);
    YK_ASSERT_EQ(edits, 1u);
    uint32_t shared = 0, values = 0, wrapped = 0, helpers = 0, stale = 0;
    for (auto& f : mod.functions) {
        if (f.name.starts_with("__yk_g"))
            ++helpers;
        if (f.templateId == INVALID_LIR_ID)
            continue;
        const auto& t = mod.templates[f.templateId];
        if (t.name == "wrapped") {
            ++wrapped;
            YK_ASSERT_TRUE(f.unexpandedBody && f.unexpandedBody->genericCall);
            YK_ASSERT_EQ(f.instanceRevision, 1u);
        }
        if (t.name != "score")
            continue;
        YK_ASSERT_TRUE(f.unexpandedBody && f.unexpandedBody.get() != f.body.get());
        YK_ASSERT_EQ(f.unexpandedBody->rawIntBits, 11u);
        YK_ASSERT_EQ(f.body->rawIntBits, 11u);
        YK_ASSERT_EQ(f.instanceRevision, 1u);
        stale = f.id;
        if (f.canonicalArguments.at(0) == mod.types.anyRefType())
            ++shared;
        else
            ++values;
    }
    YK_ASSERT_EQ(shared, 1u);
    YK_ASSERT_EQ(values, 2u);
    YK_ASSERT_EQ(wrapped, 1u);
    YK_ASSERT_EQ(helpers, 2u);
    auto count = mod.functions.size();
    auto contracts = mod.exportedBodyContracts.size();
    YK_ASSERT_TRUE(contracts >= 2);
    checker.finalizeModuleContractsAndImports(mod);
    YK_ASSERT_EQ(count, mod.functions.size());
    YK_ASSERT_EQ(contracts, mod.exportedBodyContracts.size());
    Lowering lower;
    auto bytes = emitBytecode(lower.lower(mod), diag);
    yk_vm_install();
    auto space = yk_space_create();
    std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> owner(space, yk_space_destroy);
    YK_ASSERT_EQ(yk_space_load_module(space, bytes.data(), bytes.size(), nullptr, 0), YK_OK);
    int32_t code = 0;
    YK_ASSERT_EQ(yk_space_call_main(space, "probe", &code), YK_OK);
    YK_ASSERT_EQ(code, 44);
    auto& staleFn = mod.functions[stale];
    auto key = staleFn.canonicalArguments[0];
    staleFn.canonicalArguments[0] = mod.types.booleanType();
    DiagnosticEngine wrongKey("Demo.yk");
    YK_ASSERT_FALSE(verifyHir(mod, wrongKey));
    staleFn.canonicalArguments[0] = key;
    staleFn.instanceRevision = 0;
    YK_ASSERT_FALSE(verifyHir(mod, diag));
    YK_ASSERT_CONTAINS(diag.items().back().message, "stale generic instance");
}
