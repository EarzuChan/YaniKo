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
        Lexer lex("internal fun <T> score(x: T): Int { val temp = x; return 7 }\ninternal fun main(): Int = score(1) + score(2L)", diag);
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
internal class Box<T>(internal val x: T) { internal fun read(): T = x }
internal class Unused<T>(internal val x: T)
internal fun main(): Int = Box(1).read() + Box(2L).read().toInt()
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
internal class Item
public fun <T> score(x: T): Int = 7
public inline fun <T> wrapped(x: T): Int = score(x)
internal fun main(): Int = wrapped(1) + score(1L) + score("abc") + score(Item())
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
