#include "frontend/hir_logical.hpp"
#include "frontend/hir_slots.hpp"
#include <map>
#include <stdexcept>

namespace yk {
uint32_t LogicalBuilder::declareUnit(const std::string& name) {
    auto ast = std::make_unique<AstModule>();
    auto& d = ast->functions.emplace_back();
    d.name = name;
    d.isTestEntry = true;
    d.sourceFile = "<generated:" + name + ">";
    d.body = std::make_unique<AstExpr>();
    d.body->kind = AstExpr::Kind::Block;
    ast->declOrder.push_back({AstModule::DeclKind::Func, 0});
    auto id = static_cast<uint32_t>(m_program.functions.size());
    m_program.generated.push_back(std::move(ast));
    m_program.functions.push_back({&d, nullptr, d.sourceFile, false, SymbolicExpr{d.loc, AstExpr::Kind::Block, {Resolution::Known, AstTypeName{}}}});
    m_program.functions.back().body->type.spelling.name = "Unit";
    ++m_program.revision;
    return id;
}

bool LogicalBuilder::install(uint32_t id, BodyEdit edit) {
    auto& f = m_program.functions.at(id);
    // 未实例化模板没有可交给 HIR 校验器的函数体，退出钩子仍须遵守 defer 的挂起边界
    if (edit.op == YK_BODY_EXIT) {
        auto suspends = [&](auto& self, const BuiltExpr& e) -> bool {
            if (e.op == YK_BUILD_CALL && m_program.functions.at(e.target).declaration->isSuspend)
                return true;
            for (auto& arg : e.operands)
                if (self(self, arg))
                    return true;
            return false;
        };
        if (suspends(suspends, edit.value)) {
            m_diag.error(f.file, f.declaration->loc, "cannot call suspend function inside 'defer'");
            return false;
        }
    }
    if (edit.op == YK_BODY_REPLACE) {
        f.layers.clear();
        m_program.replacedBodies.insert(f.declaration);
        m_program.edits.erase(f.declaration);
    }
    f.layers.push_back(std::move(edit));
    ++m_program.revision;
    return true;
}
void LogicalBuilder::prepend(uint32_t id, uint32_t provider, bool propagate) {
    auto& f = m_program.functions.at(id);
    f.provider = provider;
    f.propagate = propagate;
    ++m_program.revision;
}

namespace {
using E = HirExpr::Kind;
using S = HirStmt::Kind;
using Expr = std::unique_ptr<HirExpr>;

Expr makeExpr(E kind, TypeId type, SourceLoc loc) {
    auto e = std::make_unique<HirExpr>();
    e->kind = kind;
    e->type = type;
    e->loc = loc;
    return e;
}

uint32_t receiverCount(const LogicalFunction& f) {
    return receiverSlotCount(*f.declaration, f.owner != nullptr);
}

struct Context {
    uint32_t slot;
    uint32_t provider;
    TypeId type;
    bool propagate;
};

struct CallGraph {
    HirModule& mod;
    std::unordered_map<uint32_t, Context> contexts;
    std::unordered_map<uint32_t, const LogicalFunction*> sources;
    const LogicalFunction* enclosing = nullptr;
    DiagnosticEngine* diagnostics = nullptr;
    void checkProvider(const Context& context, bool reuse, SourceLoc loc) const {
        if (!enclosing || enclosing->dependency || reuse)
            return;
        auto& d = *enclosing->declaration;
        auto& source = *sources.at(context.provider);
        if (d.visibility == AstVisibility::Public && (d.isInline || !d.typeParams.empty() || (enclosing->owner && !enclosing->owner->typeParams.empty()))) {
            if (!visibleInPublicInline(source.declaration->visibility, source.published) || source.privateDependency)
                diagnostics->error(enclosing->file, loc, "non-public context provider or private dependency in public template '" + d.name + "'");
        }
    }
    std::map<std::pair<uint64_t, uint32_t>, Context> slots;
    const Context* target(uint32_t id, uint64_t hash, uint32_t slot) const {
        if (hash) {
            auto it = slots.find({hash, slot});
            return it == slots.end() ? nullptr : &it->second;
        }
        auto it = contexts.find(id);
        return it == contexts.end() ? nullptr : &it->second;
    }
    const Context* target(const HirExpr& node) const {
        if (node.kind == E::VirtualCall || (node.kind == E::PropGetCall && node.isVirtualProp))
            return target(INVALID_LIR_ID, node.vcallIfaceHash, node.vcallSlotIdx);
        if (node.kind == E::Call || node.kind == E::MethodCall || node.kind == E::PropGetCall)
            return target(node.symbolId, 0, 0);
        auto id = mod.protocolTarget(node);
        return id == INVALID_LIR_ID ? nullptr : target(id, 0, 0);
    }
    const Context* target(const HirImplicitSite& call) const {
        return target(call.funcId, call.ifaceHash, call.slot);
    }
};
struct Binding {
    Context context;
    TypeId env = INVALID_TYPE_ID;
    uint32_t field = 0;
    bool boundReference = false;
    Expr read(SourceLoc loc) const {
        if (env == INVALID_TYPE_ID) {
            auto arg = makeExpr(E::ParamRef, context.type, loc);
            arg->symbolId = context.slot;
            return arg;
        }
        auto arg = makeExpr(E::ClassFieldAccess, context.type, loc);
        arg->object = makeExpr(E::ParamRef, env, loc);
        arg->fieldIndex = field;
        return arg;
    }
};
Expr provide(const CallGraph& graph, const Context& target, const Binding* caller, SourceLoc loc) {
    bool reuse = caller && (caller->boundReference || target.propagate) && caller->context.provider == target.provider;
    graph.checkProvider(target, reuse, loc);
    if (reuse)
        return caller->read(loc);
    auto arg = makeExpr(E::Call, target.type, loc);
    arg->symbolId = target.provider;
    return arg;
}
template <class T> void supply(T& node, CallGraph& graph, const Binding* caller) {
    if constexpr (std::is_same_v<T, HirExpr>) {
        if (node.kind == E::ClosureCreate && node.closureFunc && node.closureFunc->body) {
            auto& fn = *node.closureFunc;
            const HirExpr* frefBody = fn.body.get();
            while (frefBody && (frefBody->kind == E::UncheckedRefCast || frefBody->kind == E::NullableWrap))
                frefBody = frefBody->operand ? frefBody->operand.get() : frefBody->object.get();
            auto* context = (fn.isFunctionReference && frefBody) ? graph.target(*frefBody) : nullptr;
            if (!context && caller && caller->context.propagate) {
                walkHir(*fn.body, [&]<class N>(const N& n) {
                    auto capture = [&](const auto& site) {
                        auto* target = graph.target(site);
                        if (target && target->propagate && target->provider == caller->context.provider)
                            context = target;
                    };
                    if constexpr (std::is_same_v<N, HirExpr>)
                        capture(n);
                    else if constexpr (std::is_base_of_v<HirImplicitCaller, N>)
                        visitImplicitCalls(n, graph.mod, graph.mod.types, capture);
                    return !context;
                });
            }
            for (auto& cap : node.closureCaptureExprs)
                supply(*cap, graph, caller);
            if (!context) {
                supply(*fn.body, graph, nullptr);
                return;
            }
            auto& types = graph.mod.types;
            auto old = node.closureEnvType;
            auto name = "__plugin_env_" + std::to_string(types.allTypes().size());
            std::vector<StructFieldInfo> fields;
            if (types.isValid(old))
                fields = types.get(old).fields;
            uint32_t index = static_cast<uint32_t>(fields.size());
            fields.push_back({"$context", context->type, 0, 0, true, false});
            auto env = types.reserveClosureEnv(name, name);
            types.finalizeClassLayout(env, std::move(fields));
            fn.params.at(0).type = env;
            node.closureEnvType = env;
            node.closureCaptureExprs.push_back(provide(graph, *context, caller, node.loc));
            transformHir(
                *fn.body, [](auto&) {},
                [&]<class N>(N& n) {
                    if constexpr (std::is_same_v<N, HirExpr>)
                        if (n.kind == E::ParamRef && n.symbolId == 0)
                            n.type = env;
                    return !std::is_same_v<N, HirFunction>;
                });
            Binding captured{*context, env, index, fn.isFunctionReference};
            supply(*fn.body, graph, &captured);
            return;
        }
    }
    if constexpr (std::is_same_v<T, HirFunction>)
        caller = nullptr;
    hirChildren(node, [&](auto& child) {
        if constexpr (requires { child.get(); }) {
            if (child)
                supply(*child, graph, caller);
        } else
            supply(child, graph, caller);
    });
    if constexpr (std::is_base_of_v<HirImplicitCaller, T>) {
        visitImplicitCalls(node, graph.mod, graph.mod.types, [&](const HirImplicitSite& call) {
            if (auto* target = graph.target(call)) {
                if (!node.implicitArgs)
                    node.implicitArgs = std::make_unique<std::vector<HirImplicitArg>>();
                auto physicalSlot = target->slot + (call.ifaceHash ? 1u : 0u);
                node.implicitArgs->push_back({call.kind, call.index, physicalSlot, provide(graph, *target, caller, call.loc)});
            }
        });
    } else if constexpr (std::is_same_v<T, HirExpr>) {
        auto* selected = graph.target(node);
        if (!selected)
            return;
        auto& target = *selected;
        if (node.kind == E::PropGetCall)
            node.kind = node.isVirtualProp ? E::VirtualCall : E::MethodCall;
        // 虚调用参数下标不含接收者，默认值引用的符号编号却始终含接收者
        auto paramSlot = target.slot + (node.kind == E::VirtualCall ? 1u : 0u);
        for (auto& a : node.callArgs) {
            if (a.paramIndex >= target.slot)
                ++a.paramIndex;
            if (a.defaultSlot && a.value)
                rewriteDefaultRefs(*a.value, [&](HirExpr& e) {
                    if (e.kind == E::CallArgParamRef && e.symbolId >= paramSlot)
                        ++e.symbolId;
                });
        }
        if (node.genericCall) {
            auto g = std::make_shared<HirGenericCall>(*node.genericCall);
            g->parameters.insert(g->parameters.begin() + target.slot, target.type);
            node.genericCall = g;
        }
        auto arg = provide(graph, target, caller, node.loc);
        node.callArgs.insert(node.callArgs.begin(), HirCallArgInit{target.slot, std::move(arg)});
    }
}

struct Materializer {
    const LogicalProgram& program;
    HirModule& mod;
    DiagnosticEngine& diag;
    const LogicalFunction& fn;
    HirFunction& out;
    Expr build(const BuiltExpr& b) {
        auto loc = out.loc;
        switch (b.op) {
        case YK_BUILD_INTEGER: {
            auto e = makeExpr(E::IntLit, mod.types.intType(), loc);
            e->rawIntBits = static_cast<uint32_t>(b.index);
            return e;
        }
        case YK_BUILD_PARAMETER:
        case YK_BUILD_HIDDEN: {
            auto index = receiverCount(fn) + (b.op == YK_BUILD_HIDDEN ? 0 : static_cast<uint32_t>(b.index) + (fn.provider != INVALID_LIR_ID));
            auto& p = out.params.at(index);
            auto e = makeExpr(E::ParamRef, p.type, loc);
            e->symbolId = p.id;
            return e;
        }
        case YK_BUILD_CALL: {
            auto& instances = program.functions.at(b.target).instances;
            if (instances.empty()) {
                diag.error(fn.file, loc, "internal error: missing generated call target in '" + out.name + "'");
                return makeExpr(E::IntLit, mod.types.intType(), loc);
            }
            auto id = instances.front();
            auto& callee = mod.functions.at(id);
            auto e = makeExpr(E::Call, callee.returnType, loc);
            e->symbolId = id;
            for (auto& arg : b.operands)
                e->callArgs.push_back({static_cast<uint32_t>(e->callArgs.size()), build(arg)});
            return e;
        }
        case YK_BUILD_EQUAL: {
            auto e = makeExpr(E::Binary, mod.types.booleanType(), loc);
            e->binaryOp = HirBinaryOp::Eq;
            e->lhs = build(b.operands.at(0));
            e->rhs = build(b.operands.at(1));
            if (e->lhs->type != e->rhs->type || !(mod.types.isNumeric(e->lhs->type) || e->lhs->type == mod.types.booleanType() || e->lhs->type == mod.types.charType()))
                diag.error(fn.file, loc, "expected matching primitive equality operands in '" + out.name + "'");
            return e;
        }
        default:
            throw std::logic_error("invalid expression operation");
        }
    }
    void layer(const BodyEdit& edit) {
        auto value = build(edit.value);
        auto loc = out.loc;
        bool returns = edit.op == YK_BODY_RETURN_IF || edit.op == YK_BODY_REPLACE;
        auto expected = returns ? out.returnType : mod.types.unitType();
        if (value->type != expected) {
            diag.error(fn.file, loc, "expected " + mod.types.nameOf(expected) + ", got " + mod.types.nameOf(value->type) + " in '" + out.name + "'");
            return;
        }
        if (edit.op == YK_BODY_REPLACE) {
            out.body = std::move(value);
            out.isExprBody = true;
            return;
        }
        auto block = makeExpr(E::Block, out.body->type, loc);
        auto stmt = std::make_unique<HirStmt>();
        stmt->loc = loc;
        if (edit.op == YK_BODY_EXIT) {
            stmt->kind = S::Defer;
            stmt->body = std::move(value);
        } else if (edit.op == YK_BODY_RETURN_IF) {
            stmt->expr = makeExpr(E::If, mod.types.unitType(), loc);
            stmt->expr->cond = build(edit.condition.value());
            stmt->expr->thenBranch = makeExpr(E::Return, mod.types.nothingType(), loc);
            stmt->expr->thenBranch->returnValue = std::move(value);
        } else
            stmt->expr = std::move(value);
        block->stmts.push_back(std::move(stmt));
        block->tailExpr = std::move(out.body);
        out.body = std::move(block);
    }
};
} // namespace

void materializeLayers(const LogicalProgram& program, HirModule& mod, DiagnosticEngine& diag) {
    CallGraph graph{mod};
    graph.diagnostics = &diag;
    for (auto& fn : program.functions)
        for (auto id : fn.instances)
            graph.sources.emplace(id, &fn);
    auto& contexts = graph.contexts;
    for (auto& fn : program.functions) {
        if (fn.provider == INVALID_LIR_ID)
            continue;
        auto& src = program.functions.at(fn.provider);
        if (src.instances.size() != 1 || src.provider != INVALID_LIR_ID || (!fn.owner && (fn.declaration->name == "main" || fn.declaration->isTestEntry))) {
            diag.error(fn.file, fn.declaration->loc, "invalid context provider, entry point or inconsistent dispatch slot for '" + fn.declaration->name + "'");
            return;
        }
        auto p = src.instances.front();
        auto type = mod.functions.at(p).returnType;
        for (auto& key : fn.slots) {
            graph.slots.emplace(key, Context{0, p, type, fn.propagate});
            mod.interfaceSlots.at(key.first).at(key.second).contextType = type;
        }
        auto slot = receiverCount(fn);
        auto bind = [&](uint32_t id) {
            auto& out = mod.functions.at(id);
            if (out.params.size() < slot || out.isNative || out.isExternal || out.isBuiltin) {
                diag.error(fn.file, out.loc, "cannot change ABI of '" + out.name + "'");
                return false;
            }
            contexts.emplace(id, Context{slot, p, type, fn.propagate});
            shiftFunctionLocalSlots(out, slot);
            out.params.insert(out.params.begin() + slot, HirParam{slot, out.loc, "$context", type, ExternalParamMode::Value, HirParam::Kind::Context});
            if (!out.logicalParamKeys.empty() && slot <= out.logicalParamKeys.size()) {
                out.logicalParamKeys.insert(out.logicalParamKeys.begin() + slot, mod.types.logicalTypeKey(type, true));
            }
            return true;
        };
        for (auto id : fn.instances)
            if (!bind(id))
                return;
        for (auto id : fn.bridges)
            if (!bind(id))
                return;
    }
    for (auto& fn : program.functions)
        for (auto id : fn.instances) {
            auto& out = mod.functions.at(id);
            if (!out.body && !program.replacedBodies.contains(fn.declaration))
                continue;
            Materializer builder{program, mod, diag, fn, out};
            for (auto& edit : fn.layers)
                builder.layer(edit);
        }
    if (contexts.empty() && graph.slots.empty())
        return;
    mod.hasPluginContexts = true;
    for (auto& type : mod.types.allTypes()) {
        for (auto& table : type.itable) {
            for (uint32_t i = 0; i < table.methodFuncIds.size(); ++i) {
                auto id = table.methodFuncIds[i];
                auto s = graph.slots.find({table.ifaceTypeHash, i});
                auto f = contexts.find(id);
                if ((s != graph.slots.end()) != (f != contexts.end()) || (s != graph.slots.end() && (s->second.provider != f->second.provider || s->second.propagate != f->second.propagate))) {
                    auto& impl = mod.functions.at(id);
                    diag.error(impl.sourceFile, impl.loc, "inconsistent interface dispatch context for '" + impl.name + "'");
                    return;
                }
            }
        }
    }
    for (auto& out : mod.functions)
        if (out.body) {
            graph.enclosing = graph.sources.contains(out.id) ? graph.sources.at(out.id) : nullptr;
            std::optional<Binding> caller;
            if (contexts.contains(out.id))
                caller = Binding{contexts.at(out.id)};
            supply(*out.body, graph, caller ? &*caller : nullptr);
        }
    graph.enclosing = nullptr;
    for (auto& g : mod.globals)
        supply(g, graph, nullptr);
}
} // namespace yk
