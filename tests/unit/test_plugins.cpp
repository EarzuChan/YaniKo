#include "frontend/typechecker.hpp"
#include "frontend/parser.hpp"
#include "frontend/lexer.hpp"
#include "frontend/hir_visit.hpp"
#include "test_framework.hpp"
#include "backend/bytecode_emitter.hpp"
#include "lowering/lowering.hpp"
#include "yaniko/runtime.h"
#include "yaniko/plugin.h"
#include "frontend/hir_verify.hpp"
#include "frontend/hir_inliner.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

using namespace yk;

namespace {
HirModule checkSource(const std::string& source, DiagnosticEngine& diag) {
    Lexer lexer(source, diag);
    Parser parser(lexer.tokenize(), diag);
    auto ast = parser.parseModule();
    TypeChecker checker("probe", "Probe.yk", diag);
    return checker.checkFiles({{"probe", "Probe.yk", false, true, &ast}});
}
} // namespace

YK_TEST(plugin_unused_template_diagnostics) {
    const std::string source = "internal fun <T> dormant(x: T): Int = missing(x)\n";
    DiagnosticEngine unused("Probe.yk");
    auto mod = checkSource(source, unused);
    YK_ASSERT_FALSE(unused.hasErrors());
    YK_ASSERT_EQ(mod.templates.size(), 1u);
    YK_ASSERT_TRUE(mod.templates.front().instances.empty());
    DiagnosticEngine used("Probe.yk");
    checkSource(source + "internal fun main(): Int = dormant(1)", used);
    YK_ASSERT_TRUE(used.hasErrors());
    YK_ASSERT_CONTAINS(used.items().front().message, "unresolved function 'missing'");
    YK_ASSERT_EQ(used.items().front().line, 1u);
    DiagnosticEngine early("Probe.yk");
    checkSource("internal fun <T> invalid(): T = zeroed<T>()", early);
    YK_ASSERT_TRUE(early.hasErrors());
    YK_ASSERT_CONTAINS(early.items().front().message, "zeroed");
}

YK_TEST(plugin_dependent_result_binding) {
    DiagnosticEngine diag("Probe.yk");
    auto mod = checkSource(R"(
internal fun pick(x: Int): Int = 10
internal fun pick(x: Long): String = "long"
internal fun <T> route(x: T) = pick(x)
internal fun main() {
    val i: Int = route(1)
    val s: String = route(2L)
}
)",
                           diag);
    if (diag.hasErrors())
        throw test::TestFailure(diag.items().front().message);
    YK_ASSERT_EQ(mod.templates.size(), 1u);
    YK_ASSERT_EQ(mod.templates.front().instances.size(), 2u);
    for (auto id : mod.templates.front().instances) {
        auto& instance = mod.functions.at(id);
        auto arg = instance.canonicalArguments.at(0);
        YK_ASSERT_TRUE(instance.body && instance.body->kind == HirExpr::Kind::Call);
        auto& pick = mod.functions.at(instance.body->symbolId);
        YK_ASSERT_EQ(pick.params.at(0).type, arg);
        YK_ASSERT_EQ(instance.returnType, arg == mod.types.intType() ? mod.types.intType() : mod.types.stringType());
    }
}

YK_TEST(plugin_mixed_template_bindings) {
    const std::string source = R"(
internal fun pick(x: String): Int = 1
internal fun pick(x: Int): Int = 2
internal fun <T> combine(x: T, n: Int): Int = pick(x) + pick(n) + pick(1)
)";
    DiagnosticEngine diag("Mixed.yk");
    Lexer lexer(source, diag);
    Parser parser(lexer.tokenize(), diag);
    auto ast = parser.parseModule();
    TypeChecker checker("probe", "Mixed.yk", diag);
    unsigned visited = 0;
    LogicalPass pass = [&](const LogicalProgram& program, const HirModule&, LogicalBuilder&) {
        for (auto& fn : program.functions) {
            if (fn.declaration->name != "combine")
                continue;
            ++visited;
            YK_ASSERT_TRUE(fn.instances.empty());
            auto& left = fn.body->operands.at(0);
            auto& dependent = left.operands.at(0);
            YK_ASSERT_EQ(dependent.target, INVALID_LIR_ID);
            YK_ASSERT_EQ(dependent.candidates.size(), 2u);
            for (auto* fixed : {&left.operands.at(1), &fn.body->operands.at(1)}) {
                YK_ASSERT_TRUE(fixed->target != INVALID_LIR_ID);
                YK_ASSERT_EQ(program.functions.at(fixed->target).declaration->params.at(0).type.name, "Int");
                YK_ASSERT_TRUE(fixed->type.resolution == Resolution::Known);
            }
        }
    };
    checker.checkPasses({{"probe", "Mixed.yk", false, true, &ast}}, std::span(&pass, 1));
    YK_ASSERT_FALSE(diag.hasErrors());
    YK_ASSERT_EQ(visited, 1u);
}

YK_TEST(plugin_logical_invalidation) {
    const std::string source = R"(
internal class Item
internal fun pick(x: AnyRef): Int = 1
internal fun pick(x: String): Int = 2
internal fun pick(x: Int): Int = 3
internal fun pick(x: Long): Int = 4
internal fun <T : AnyRef> probe(x: T): Boolean = false
internal fun <T : AnyRef> outer(x: T): Int {
    val tested = probe(x)
    return pick(x)
}
internal fun <T> route(x: T, y: T) = pick(x)
internal fun <T> unused(x: T): Int = missing(x)
internal fun main(): Int = outer("s") + outer(Item()) + route(1, 3) + route(2L, 4L)
)";
    DiagnosticEngine diag("Probe.yk");
    Lexer lexer(source, diag);
    Parser parser(lexer.tokenize(), diag);
    auto ast = parser.parseModule();
    TypeChecker checker("probe", "Probe.yk", diag);
    unsigned visited = 0;
    auto check = [&](const HirModule& mod, bool witnessDemanded) {
        unsigned outer = 0, route = 0, probe = 0;
        for (auto& fn : mod.functions) {
            if (fn.templateId == INVALID_LIR_ID)
                continue;
            auto& name = mod.templates.at(fn.templateId).name;
            if (name == "probe") {
                ++probe;
                YK_ASSERT_TRUE(fn.body->kind == (witnessDemanded ? HirExpr::Kind::TypeCheck : HirExpr::Kind::BoolLit));
                YK_ASSERT_EQ(fn.canonicalArguments.at(0), mod.types.anyRefType());
                YK_ASSERT_EQ(fn.witnessSlots.size(), witnessDemanded ? 1u : 0u);
            }
            if (name == "outer" || name == "route") {
                auto key = fn.canonicalArguments.at(0);
                if (name == "outer") {
                    ++outer;
                    YK_ASSERT_TRUE(key == mod.types.anyRefType() || key == mod.types.stringType());
                    YK_ASSERT_EQ(fn.witnessSlots.size(), (witnessDemanded && key == mod.types.anyRefType()) ? 1u : 0u);
                } else {
                    ++route;
                    YK_ASSERT_FALSE(mod.types.isReference(key));
                }
                unsigned picks = 0;
                walkHir(*fn.body, [&](const auto& n) {
                    if constexpr (std::is_same_v<std::decay_t<decltype(n)>, HirExpr>) {
                        if (n.kind == HirExpr::Kind::Call && mod.functions.at(n.symbolId).name == "pick") {
                            ++picks;
                            auto expected = mod.types.isReference(key) && key != mod.types.stringType() ? mod.types.anyRefType() : key;
                            YK_ASSERT_EQ(mod.functions.at(n.symbolId).params.at(0).type, expected);
                        }
                    }
                    return true;
                });
                YK_ASSERT_EQ(picks, 1u);
            }
        }
        YK_ASSERT_EQ(outer, 2u);
        YK_ASSERT_EQ(probe, 1u);
        YK_ASSERT_EQ(route, 2u);
    };
    LogicalPass first = [&](const LogicalProgram& program, const HirModule& mod, LogicalBuilder& builder) {
        check(mod, false);
        for (uint32_t i = 0; i < program.functions.size(); ++i) {
            auto& fn = program.functions[i];
            if (fn.declaration->name == "probe") {
                ++visited;
                YK_ASSERT_TRUE(builder.testParameter(i, 0, 0));
            } else if (fn.declaration->name == "unused") {
                YK_ASSERT_TRUE(fn.body->type.resolution == Resolution::PendingDiagnostic);
                YK_ASSERT_TRUE(builder.returnInteger(i, 42));
            } else if (fn.declaration->name == "route") {
                YK_ASSERT_TRUE(fn.body->type.resolution == Resolution::Dependent);
                YK_ASSERT_EQ(fn.body->candidates.size(), 4u);
                YK_ASSERT_TRUE(fn.body->operands.at(0).type.resolution == Resolution::Parameter);
                YK_ASSERT_TRUE(builder.redirectArgument(i, 0, 1));
            }
        }
    };
    LogicalPass second = [&](const LogicalProgram& program, const HirModule& mod, LogicalBuilder& builder) {
        check(mod, true);
        for (uint32_t i = 0; i < program.functions.size(); ++i) {
            auto& fn = program.functions[i];
            if (fn.declaration->name == "probe") {
                ++visited;
                YK_ASSERT_TRUE(fn.body->kind == AstExpr::Kind::TypeCheck);
            } else if (fn.declaration->name == "route") {
                YK_ASSERT_EQ(fn.body->operands.at(0).name, "y");
                for (auto id : fn.instances)
                    YK_ASSERT_EQ(mod.functions.at(id).body->callArgs.at(0).value->symbolId, 1u);
            } else if (fn.declaration->name == "unused") {
                YK_ASSERT_EQ(fn.body->integer, 42u);
                YK_ASSERT_TRUE(builder.returnInteger(i, 43));
            }
        }
    };
    LogicalPass passes[] = {first, second};
    auto mod = checker.checkPasses({{"probe", "Probe.yk", false, true, &ast}}, passes);
    if (diag.hasErrors())
        throw test::TestFailure(diag.items().front().message);
    YK_ASSERT_EQ(visited, 2u);
    check(mod, true);
    Lowering lowering;
    auto bytes = emitBytecode(lowering.lower(mod), diag);
    YK_ASSERT_FALSE(diag.hasErrors());
    yk_vm_install();
    std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> space(yk_space_create(), yk_space_destroy);
    YK_ASSERT_EQ(yk_space_load_module(space.get(), bytes.data(), bytes.size(), nullptr, 0), YK_OK);
    int32_t result = 0;
    YK_ASSERT_EQ(yk_space_call_main(space.get(), "probe", &result), YK_OK);
    YK_ASSERT_EQ(result, 10);
}

YK_TEST(plugin_reject_dependent_result) {
    const std::string source = R"(
internal fun pick(x: Int): Int = 10
internal fun pick(x: Long): String = "long"
internal fun <T> route(x: T) = pick(x)
internal fun main(): Int = route(1)
)";
    DiagnosticEngine diag("Probe.yk");
    Lexer lexer(source, diag);
    Parser parser(lexer.tokenize(), diag);
    auto ast = parser.parseModule();
    TypeChecker checker("probe", "Probe.yk", diag);
    bool continued = false;
    LogicalPass passes[] = {[](const LogicalProgram& program, const HirModule&, LogicalBuilder& builder) {
                                for (uint32_t i = 0; i < program.functions.size(); ++i)
                                    if (program.functions[i].declaration->name == "route")
                                        YK_ASSERT_FALSE(builder.returnInteger(i, 1));
                            },
                            [&](const LogicalProgram&, const HirModule&, LogicalBuilder&) { continued = true; }};
    auto mod = checker.checkPasses({{"probe", "Probe.yk", false, true, &ast}}, passes);
    YK_ASSERT_TRUE(diag.hasErrors());
    YK_ASSERT_CONTAINS(diag.items().front().message, "invalid replacement in 'route'");
    YK_ASSERT_EQ(diag.items().front().line, 4u);
    YK_ASSERT_FALSE(continued);
    YK_ASSERT_TRUE(mod.exportedBodyContracts.empty());
}

YK_TEST(plugin_shared_function_ownership) {
    const std::string library = R"(
public fun <T> identity(x: T): T = x
public fun <T> dormant(x: T): Int = missing(x)
public fun <T> matches(x: AnyRef): Boolean = x is T
public fun <T : AnyValue> value(x: T): T = x
public class Holder {
    public fun <T> echo(x: T): T = x
}
)";
    DiagnosticEngine diag("Lib.yk");
    Lexer lexer(library, diag);
    Parser parser(lexer.tokenize(), diag);
    auto ast = parser.parseModule();
    TypeChecker definition("liba", "Lib.yk", diag);
    auto lib = definition.checkFiles({{"liba", "Lib.yk", false, true, &ast}});
    if (diag.hasErrors())
        throw test::TestFailure(diag.items().front().message);
    std::unordered_map<std::string, uint64_t> exports;
    for (auto& fn : lib.functions) {
        if (fn.templateId == INVALID_LIR_ID)
            continue;
        auto& name = lib.templates.at(fn.templateId).name;
        YK_ASSERT_TRUE(name == "identity" || name == "matches" || name == "echo");
        YK_ASSERT_EQ(fn.witnessSlots.size(), name == "matches" ? 1u : 0u);
        YK_ASSERT_TRUE(fn.isExported && fn.body && !fn.exportSymbolKey.empty());
        YK_ASSERT_TRUE(exports.emplace(fn.exportSymbolKey, fn.sigHash).second);
    }
    YK_ASSERT_EQ(exports.size(), 3u);
    auto use = [&](const std::string& source) {
        Lexer lex(source, diag);
        Parser p(lex.tokenize(), diag);
        auto app = p.parseModule();
        TypeChecker consumer("app", "Main.yk", diag);
        return consumer.checkFiles({{"liba", "Lib.yk", true, true, &ast}, {"app", "Main.yk", false, true, &app}});
    };
    auto mod = use(R"(import liba.*
internal fun main(): Int {
    val s = Holder().echo(identity("a"))
    return if (matches<String>(s)) value(identity(1)) else 0
})");
    if (diag.hasErrors())
        throw test::TestFailure(diag.items().front().message);
    unsigned imports = 0, local = 0;
    for (auto& fn : mod.functions) {
        if (fn.templateId == INVALID_LIR_ID)
            continue;
        if (fn.isImported) {
            YK_ASSERT_EQ(exports.at(fn.exportSymbolKey), fn.sigHash);
            exports.erase(fn.exportSymbolKey);
            YK_ASSERT_FALSE(fn.body);
            ++imports;
        } else {
            YK_ASSERT_TRUE(fn.body && !fn.isExported);
            ++local;
        }
    }
    YK_ASSERT_EQ(imports, 3u);
    YK_ASSERT_EQ(local, 2u);
    use("import liba.dormant\ninternal fun main(): Int = dormant(\"a\")");
    YK_ASSERT_TRUE(diag.hasErrors());
    YK_ASSERT_CONTAINS(diag.items().front().message, "unresolved function 'missing'");
}

YK_TEST(plugin_uninstantiated_owner) {
    const std::string source = R"(
internal annotation class Mark(internal val key: String)
internal class Never<T : AnyRef>(internal val value: T) {
    @Mark("unused")
    internal fun answer(x: T): Int = 0
}
)";
    DiagnosticEngine diag("Probe.yk");
    Lexer lexer(source, diag);
    Parser parser(lexer.tokenize(), diag);
    auto ast = parser.parseModule();
    TypeChecker checker("probe", "Probe.yk", diag);
    unsigned visits = 0;
    LogicalPass passes[] = {[&](const LogicalProgram& program, const HirModule&, LogicalBuilder& builder) {
                                for (auto& type : program.types) {
                                    if (type.declaration->name != "Never")
                                        continue;
                                    ++visits;
                                    YK_ASSERT_EQ(type.declaration->typeParams.at(0).upperBound.name, "AnyRef");
                                    auto id = type.methods.at(0);
                                    auto& fn = program.functions.at(id);
                                    YK_ASSERT_TRUE(fn.instances.empty());
                                    YK_ASSERT_EQ(fn.annotations.at(0).args.at(0).strVal, "unused");
                                    YK_ASSERT_TRUE(builder.returnInteger(id, 9));
                                }
                            },
                            [&](const LogicalProgram& program, const HirModule&, LogicalBuilder&) {
                                for (auto& fn : program.functions)
                                    if (fn.declaration->name == "answer") {
                                        ++visits;
                                        YK_ASSERT_EQ(fn.body->integer, 9u);
                                        YK_ASSERT_TRUE(fn.instances.empty());
                                    }
                            }};
    checker.checkPasses({{"probe", "Probe.yk", false, true, &ast}}, passes);
    if (diag.hasErrors())
        throw test::TestFailure(diag.items().front().message);
    YK_ASSERT_EQ(visits, 2u);
}

YK_TEST(plugin_owner_logical_results_and_sharing) {
    for (bool reverse : {false, true}) {
        std::string source = R"(
internal class A
internal class B
internal class G<T : AnyRef>(internal val x:T) {
    internal fun same() = x
}
internal fun <T : AnyRef> echo(x:T) = x
internal fun pick(x: A): Int = 1
internal fun pick(x: B): Int = 2
)";
        auto a = "internal fun first(): Int = pick(echo(G(A()).same()))\n";
        auto b = "internal fun second(): Int = pick(echo(G(B()).same()))\n";
        source += reverse ? b : a;
        source += reverse ? a : b;
        DiagnosticEngine diag("Probe.yk");
        auto mod = checkSource(source, diag);
        if (diag.hasErrors())
            throw test::TestFailure(diag.items().front().message);
        size_t methods = 0, functions = 0;
        for (auto& t : mod.templates) {
            if (t.name == "same")
                methods += t.instances.size();
            if (t.name == "echo")
                functions += t.instances.size();
        }
        YK_ASSERT_EQ(methods, 1u);
        YK_ASSERT_EQ(functions, 1u);
    }
}

YK_TEST(plugin_binding_before_inline) {
    const std::string source = R"(
internal inline fun <T> echo(x: T): T = x
internal fun pick(x: Int): Int = x
internal fun pick(x: String): Int = x.length
internal fun main(): Int = pick(echo("abc"))
)";
    DiagnosticEngine diag("Probe.yk");
    Lexer lexer(source, diag);
    Parser parser(lexer.tokenize(), diag);
    auto ast = parser.parseModule();
    TypeChecker checker("probe", "Probe.yk", diag);
    bool visited = false;
    LogicalPass passes[] = {[&](const LogicalProgram& program, const HirModule& mod, LogicalBuilder&) {
        auto& call = program.functions.back().body.value();
        auto& pick = program.functions.at(call.target);
        YK_ASSERT_EQ(pick.declaration->params.at(0).type.name, "String");
        auto& inner = call.operands.at(0);
        YK_ASSERT_TRUE(program.functions.at(inner.target).declaration->isInline);
        YK_ASSERT_EQ(inner.inferredArguments.at(0), mod.types.stringType());
        visited = true;
    }};
    checker.checkPasses({{"probe", "Probe.yk", false, true, &ast}}, passes);
    if (diag.hasErrors())
        throw test::TestFailure(diag.items().front().message);
    YK_ASSERT_TRUE(visited);
}

YK_TEST(plugin_handle_and_context_lifetime) {
    struct State {
        YkHandle stale = 0;
        YkPluginContext context = 0;
        const YkPluginApi* api = nullptr;
        int mode = 0;
        int runs = 0;
    } state;
    auto callback = [](const YkPluginApi* api, YkPluginContext c, void* data) -> int {
        auto& s = *static_cast<State*>(data);
        ++s.runs;
        s.api = api;
        YkNodeInfo n{};
        if (s.mode == 1)
            return api->inspect(c, s.stale, &n);
        if (s.mode == 2)
            return api->inspect(s.context, s.stale, &n);
        if (s.mode == 3)
            throw std::runtime_error("callback");
        for (size_t i = 0; i < api->count(c, 0); ++i) {
            auto f = api->child(c, 0, i);
            if (!api->inspect(c, f, &n))
                return 0;
            if (n.is_dependency || n.kind != YK_NODE_FUNCTION || std::string(n.name) != "main")
                continue;
            s.stale = api->child(c, f, n.child_count - 1);
            s.context = c;
            if (!api->inspect(c, s.stale, &n) || n.kind != YK_NODE_INTEGER || n.bits != 7)
                return 0;
            if (!api->replace_integer(c, f, 19))
                return 0;
            if (s.mode == 4)
                return api->inspect(c, s.stale, &n);
            return 1;
        }
        return 0;
    };
    YkPluginPass pass{YK_PLUGIN_ABI_VERSION, "demo", "change", callback, &state};
    const std::string src = "internal fun main(): Int = 7";
    YkSourceFile file{"Demo.yk", src.data(), src.size()};
    YkCompileModuleOptions options{"probe", &file, 1, nullptr, 0, YK_COMPILE_BYTECODE, YK_ARCH_X64};
    auto run = [&](int mode, std::string expected) {
        state.mode = mode;
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> result(yk_compile_with_plugins(&options, &pass, 1), yk_compile_result_destroy);
        YK_ASSERT_TRUE(result);
        size_t length = 0;
        auto* bytes = yk_compile_output_bytes(result.get(), &length);
        if (!expected.empty()) {
            YK_ASSERT_FALSE(yk_compile_succeeded(result.get()));
            YK_ASSERT_EQ(length, 0u);
            auto* diagnostic = yk_compile_diag_at(result.get(), 0);
            YK_ASSERT_TRUE(diagnostic);
            YK_ASSERT_CONTAINS(diagnostic->message, expected);
            if (mode != 5)
                YK_ASSERT_CONTAINS(diagnostic->message, "plugin 'demo', pass 'change'");
        } else {
            if (!yk_compile_succeeded(result.get()))
                throw test::TestFailure(yk_compile_diag_at(result.get(), 0)->message);
            YK_ASSERT_TRUE(bytes && length);
        }
    };
    pass.abi_version = 6;
    run(5, "ABI version mismatch");
    YK_ASSERT_EQ(state.runs, 0);
    pass.abi_version = YK_PLUGIN_ABI_VERSION;
    run(0, "");
    YK_ASSERT_EQ(state.api->count(state.context, 0), 0u);
    run(1, "expired node");
    run(2, "expired pass");
    run(3, "threw an exception");
    run(4, "expired node");
    run(0, "");
}

extern "C" const YkPluginPass* yk_memory_context();
extern "C" const YkPluginPass* yk_memory_guard();
extern "C" const YkPluginPass* yk_memory_invalid();

YK_TEST(plugin_c11_registration) {
    std::ifstream input(std::filesystem::path(YK_DEFAULT_STD_DIR).parent_path() / "tests/plugins/order.yk");
    std::ostringstream text;
    text << input.rdbuf();
    auto source = text.str();
    YK_ASSERT_FALSE(source.empty());
    YkSourceFile file{"Order.yk", source.data(), source.size()};
    YkCompileModuleOptions options{"probe", &file, 1, nullptr, 0, YK_COMPILE_BYTECODE, YK_ARCH_X64};
    int runs = 0;
    YkPluginPass count{YK_PLUGIN_ABI_VERSION, "sentinel", "after",
                       [](const YkPluginApi*, YkPluginContext, void* state) {
                           ++*static_cast<int*>(state);
                           return 1;
                       },
                       &runs};
    auto compile = [&](YkPluginPass first, YkPluginPass second, int expected) {
        YkPluginPass passes[] = {first, second, count};
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile_with_plugins(&options, passes, 3), yk_compile_result_destroy);
        YK_ASSERT_TRUE(res);
        size_t n = 0;
        auto* data = yk_compile_output_bytes(res.get(), &n);
        if (expected < 0) {
            YK_ASSERT_FALSE(yk_compile_succeeded(res.get()));
            YK_ASSERT_EQ(n, 0u);
            auto* diag = yk_compile_diag_at(res.get(), 0);
            YK_ASSERT_TRUE(diag);
            const auto entry = source.find("fun main(");
            YK_ASSERT_TRUE(entry != std::string::npos);
            const auto entryLine = 1u + static_cast<uint32_t>(std::count(source.begin(), source.begin() + entry, '\n'));
            YK_ASSERT_EQ(diag->line, entryLine);
            YK_ASSERT_CONTAINS(diag->message, "plugin 'invalid', pass 'bad-type', declaration 'main': expected Unit, got Int");
            return;
        }
        if (!yk_compile_succeeded(res.get()))
            throw test::TestFailure(yk_compile_diag_at(res.get(), 0)->message);
        yk_vm_install();
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> space(yk_space_create(), yk_space_destroy);
        yk_space_register_std_natives(space.get());
        YK_ASSERT_EQ(yk_space_load_module_file(space.get(), YK_STD_YKB_PATH, nullptr, 0), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(space.get(), data, n, nullptr, 0), YK_OK);
        int32_t result = 0;
        YK_ASSERT_EQ(yk_space_call_main(space.get(), "probe", &result), YK_OK);
        YK_ASSERT_EQ(result, expected);
    };
    compile(*yk_memory_invalid(), *yk_memory_context(), -1);
    YK_ASSERT_EQ(runs, 0);
    compile(*yk_memory_guard(), *yk_memory_context(), 64);
    compile(*yk_memory_context(), *yk_memory_guard(), 54);
    YK_ASSERT_EQ(runs, 2);
}

YK_TEST(plugin_independent_contracts) {
    auto check = [](int value, bool extra, bool hidden, int impl) {
        auto src = std::string("public fun source(): Int = 1\n") + (extra ? "internal fun unrelated(): Int = 5\n" : "") + "public fun work(x: Int): Int = x + " + std::to_string(impl) + "\n" +
                   "public inline fun expand(): Int = 1\npublic fun <T> generic(x: T): Int = 1\n";
        DiagnosticEngine diag("Decl.yk");
        Lexer lexer(src, diag);
        Parser parser(lexer.tokenize(), diag);
        auto ast = parser.parseModule();
        TypeChecker checker("probe", "Decl.yk", diag);
        LogicalPass edit = [&](const LogicalProgram& program, const HirModule&, LogicalBuilder& builder) {
            for (uint32_t i = 0; i < program.functions.size(); ++i) {
                auto& d = *program.functions[i].declaration;
                if (d.name == "generic" || d.name == "expand")
                    YK_ASSERT_TRUE(builder.returnInteger(i, value));
                if (hidden && d.name == "work")
                    builder.prepend(i, 0, true);
            }
        };
        auto mod = checker.checkPasses({{"probe", "Decl.yk", false, true, &ast}}, std::span(&edit, 1));
        if (diag.hasErrors())
            throw test::TestFailure(diag.items().front().message);
        std::unordered_map<std::string, uint64_t> hashes;
        for (auto& f : mod.functions)
            if (f.name == "work") {
                hashes[f.name] = f.sigHash;
                YK_ASSERT_EQ(f.params.size(), hidden ? 2u : 1u);
            }
        for (auto& e : mod.exportedBodyContracts)
            hashes[e.key.starts_with("inline:") ? "inline" : "generic"] = e.hash;
        YK_ASSERT_EQ(hashes.size(), 3u);
        return hashes;
    };
    auto base = check(2, false, false, 1);
    auto changed = check(3, false, false, 1);
    YK_ASSERT_TRUE(base.at("inline") != changed.at("inline"));
    YK_ASSERT_TRUE(base.at("generic") != changed.at("generic"));
    YK_ASSERT_EQ(base.at("work"), changed.at("work"));
    YK_ASSERT_TRUE(base == check(2, true, false, 1));
    YK_ASSERT_TRUE(base == check(2, false, false, 2));
    YK_ASSERT_TRUE(base.at("work") != check(2, false, true, 1).at("work"));
}

YK_TEST(plugin_indirect_validation) {
    DiagnosticEngine diag("Probe.yk");
    auto mod = checkSource("internal fun target(x: Int): Int = x\ninternal fun caller(): Int = target(1)", diag);
    YK_ASSERT_FALSE(diag.hasErrors());
    for (auto& f : mod.functions)
        if (f.name == "target")
            f.params.push_back({1, f.loc, "extra", mod.types.intType()});
    YK_ASSERT_FALSE(verifyHir(mod, diag, {}, false));
    YK_ASSERT_CONTAINS(diag.items().front().message, "invalid HIR in 'caller': argument count");
}

YK_TEST(plugin_missing_inline_template) {
    DiagnosticEngine diag("Probe.yk");
    auto mod = checkSource("internal inline fun leaf(): Int = 17\ninternal fun caller(): Int = 0", diag);
    YK_ASSERT_FALSE(diag.hasErrors());
    auto leaf = std::ranges::find(mod.functions, std::string("leaf"), &HirFunction::name);
    auto caller = std::ranges::find(mod.functions, std::string("caller"), &HirFunction::name);
    YK_ASSERT_TRUE(leaf != mod.functions.end() && caller != mod.functions.end());
    auto call = std::make_unique<HirExpr>();
    call->kind = HirExpr::Kind::Call;
    call->type = mod.types.intType();
    call->symbolId = leaf->id;
    caller->body = std::move(call);
    leaf->body.reset();
    leaf->unexpandedBody.reset();
    YK_ASSERT_FALSE(verifyHir(mod, diag, {}, false));
    YK_ASSERT_CONTAINS(diag.items().front().message, "invalid HIR in 'caller': missing inline template for leaf");
    DiagnosticEngine expansion("Probe.yk");
    inlineHirModule(mod, expansion);
    YK_ASSERT_TRUE(expansion.hasErrors());
    YK_ASSERT_CONTAINS(expansion.items().front().message, "internal error: missing inline template for 'leaf'");
}
