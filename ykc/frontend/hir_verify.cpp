#include "frontend/hir_verify.hpp"
#include "frontend/hir_visit.hpp"
#include <algorithm>

namespace yk {
std::unique_ptr<HirExpr> HirBuilder::integer(TypeId type, uint64_t bits, SourceLoc loc) const {
    if (!m_types.isValid(type) || !m_types.isInteger(type))
        return {};
    auto e = std::make_unique<HirExpr>();
    e->kind = HirExpr::Kind::IntLit;
    e->type = type;
    e->rawIntBits = bits;
    e->loc = loc;
    return e;
}
bool HirBuilder::replace(std::unique_ptr<HirExpr>& slot, std::unique_ptr<HirExpr> value) const {
    if (!slot || !value || !m_types.isValid(value->type) || value->type != slot->type)
        return false;
    slot = std::move(value);
    return true;
}

namespace {
using E = HirExpr::Kind;
using S = HirStmt::Kind;
struct Verifier {
    const HirModule& mod;
    DiagnosticEngine& diag;
    const TypeTable& types;
    bool expanded;
    const HirFunction* fn = nullptr;
    std::vector<uint32_t> loops, blocks;
    std::vector<uint32_t> localFunctions;
    std::vector<TypeId> localTypes;
    bool exposed = false;
    struct DeferScope {
        size_t firstBlock;
        size_t firstLoop;
    };
    const DeferScope* cleanup = nullptr;
    void dispatch(const HirExpr& e) {
        const auto* slot = mod.dispatchSlot(e.vcallIfaceHash, e.vcallSlotIdx);
        if (!e.vcallIfaceHash || !slot) {
            error(e.loc, "invalid virtual dispatch");
            return;
        }
        if (slot->contextType != INVALID_TYPE_ID) {
            const auto* context = e.callArgs.empty() ? nullptr : e.callArgs.front().value.get();
            if (!context || e.callArgs.front().paramIndex != 0 || !compatible(context->type, slot->contextType) || e.callArgs.size() + 1 != slot->argumentCount())
                error(e.loc, "invalid virtual context argument");
        }
    }
    void error(SourceLoc loc, const std::string& msg) {
        diag.error(fn && !fn->sourceFile.empty() ? fn->sourceFile : mod.sourceFile, loc, "invalid HIR in '" + (fn ? fn->name : mod.moduleName) + "': " + msg);
    }
    bool compatible(TypeId a, TypeId b) const {
        return types.isValid(a) && types.isValid(b) && (a == b || a == types.nothingType() || types.isSubtype(a, b) || types.canonicalOf(a) == types.canonicalOf(b));
    }
    template <class N> void children(const N& n) {
        hirChildren(n, [&](const auto& child) {
            if constexpr (requires { child.get(); }) {
                if (child)
                    check(*child);
            } else
                check(child);
        });
    }
    void check(const HirCapture& cap) {
        if (!types.isValid(cap.type) || !fn || cap.innerParamIndex >= fn->params.size())
            error(fn ? fn->loc : SourceLoc{}, "invalid capture");
    }
    void checkBodyResult(const HirFunction& f, const HirExpr& body) {
        // 块体由各个 return 提供结果，Unit 表达式体允许丢弃末值。
        if (f.isExprBody && f.returnType != types.unitType() && !compatible(body.type, f.returnType))
            error(body.loc, "expression body result type mismatch");
    }
    void check(const HirFunction& f, bool snapshot = false) {
        auto outer = fn;
        fn = &f;
        const size_t localBase = localFunctions.size();
        if (auto it = mod.localTypeFunctions.find(f.ownerStructType); it != mod.localTypeFunctions.end())
            localFunctions.insert(localFunctions.end(), it->second.begin(), it->second.end());
        if (f.templateId != INVALID_LIR_ID && (f.templateId >= mod.templates.size() || mod.templates[f.templateId].revision != f.instanceRevision))
            error(f.loc, "stale generic instance");
        if (!types.isValid(f.returnType))
            error(f.loc, "invalid return type");
        for (auto& p : f.params)
            if (!types.isValid(p.type))
                error(p.loc, "invalid parameter type");
        for (auto& c : f.captures)
            if (!outer || c.outerVarId >= (c.outerIsParam ? outer->params.size() : outer->localCount))
                error(f.loc, "capture outside enclosing function");
        auto saved = std::move(loops);
        loops.clear();
        auto outerTypes = std::move(localTypes);
        localTypes.assign(f.localCount, INVALID_TYPE_ID);
        const auto* savedCleanup = cleanup;
        cleanup = nullptr;
        const auto& body = snapshot ? f.unexpandedBody : f.body;
        if (body)
            checkBodyResult(f, *body);
        if (snapshot)
            check(*body);
        else
            children(f);
        cleanup = savedCleanup;
        localTypes = std::move(outerTypes);
        loops = std::move(saved);
        localFunctions.resize(localBase);
        fn = outer;
    }
    // 协议调用不会经过普通 call()，在进入降级前用相同的物理参数表核对供给
    void implicitTarget(SourceLoc loc, uint32_t id, size_t arity, const HirExpr* context, uint32_t slot, uint32_t receiverCount = 1) {
        if (id >= mod.functions.size()) {
            error(loc, "unknown implicit call target");
            return;
        }
        const auto& callee = mod.functions[id];
        if (callee.isSuspend || callee.params.size() != arity + (context ? 1 : 0))
            error(loc, "invalid implicit calling contract for " + callee.name);
        else if (context && (slot != receiverCount || slot >= callee.params.size() || !compatible(context->type, callee.params[slot].type)))
            error(loc, "invalid implicit context argument for " + callee.name);
    }
    template <class N> void implicitCalls(const N& node) {
        if (!mod.hasPluginContexts && !node.implicitArgs)
            return;
        size_t matched = 0;
        visitImplicitCalls(node, mod, types, [&](const HirImplicitSite& call) {
            const auto* arg = node.implicitArg(call.kind, call.index);
            if (arg)
                ++matched;
            if (arg && !arg->value) {
                error(call.loc, "missing implicit context value");
                return;
            }
            if (!call.ifaceHash) {
                bool topLevel = false;
                if constexpr (std::is_same_v<N, HirLValue>)
                    topLevel = node.rootKind == HirLValue::RootKind::DelegatedGlobal && (call.kind == HirImplicitCall::DelegateGet || call.kind == HirImplicitCall::DelegateSet);
                implicitTarget(call.loc, call.funcId, call.arity, arg ? arg->value.get() : nullptr, arg ? arg->slot : 0, topLevel ? 0 : 1);
                return;
            }
            const auto* slot = mod.dispatchSlot(call.ifaceHash, call.slot);
            if (!slot || slot->isSuspend || slot->sourceArity != call.arity || slot->argumentCount() != call.arity + (arg ? 1 : 0))
                error(call.loc, "invalid implicit virtual calling contract");
            else if (arg && (arg->slot != 1 || !compatible(arg->value->type, slot->contextType)))
                error(call.loc, "invalid implicit virtual context argument");
        });
        if (node.implicitArgs && node.implicitArgs->size() != matched)
            error(node.loc, "unexpected implicit context argument");
    }
    void check(const HirLValue& lv) {
        implicitCalls(lv);
        if (!types.isValid(lv.rootType))
            error(lv.loc, "invalid lvalue type");
        if (fn && lv.rootKind == HirLValue::RootKind::Local && lv.rootId >= fn->localCount)
            error(lv.loc, "invalid local lvalue");
        if (lv.rootKind == HirLValue::RootKind::Global && lv.rootId >= mod.globals.size())
            error(lv.loc, "invalid global lvalue");
        if (lv.rootKind == HirLValue::RootKind::Expr && !lv.rootExpr)
            error(lv.loc, "missing lvalue receiver");
        for (auto& step : lv.steps) {
            if ((step.kind == HirLValueStep::Kind::Index || step.kind == HirLValueStep::Kind::RawArrayIndex) && !step.indexExpr)
                error(step.loc, "missing index");
            for (auto& arg : step.indexArgs)
                if (!arg)
                    error(step.loc, "missing index argument");
        }
        children(lv);
    }
    void check(const HirStmt& s) {
        implicitCalls(s);
        bool loop = s.kind == S::For || s.kind == S::While || s.kind == S::DoWhile;
        if (loop)
            loops.push_back(s.loopId);
        if ((loop && !s.body) || (s.kind == S::LocalFunc && !s.localFunc) || (s.kind == S::Assign && !s.value))
            error(s.loc, "missing statement operand");
        if (s.localFunc && (s.localFunc->id >= mod.localContracts.size() || mod.localContracts[s.localFunc->id].isSuspend != s.localFunc->isSuspend))
            error(s.loc, "inconsistent local function calling contract");
        if (loop && s.kind != S::For && (!s.cond || s.cond->type != types.booleanType()))
            error(s.loc, "invalid loop condition");
        if (s.kind == S::For && !s.iterable)
            error(s.loc, "missing iterable");
        auto declareLocal = [&](uint32_t id, TypeId type) {
            if (!types.isValid(type))
                error(s.loc, "invalid variable type");
            if (fn && id < localTypes.size())
                localTypes[id] = type;
        };
        if (s.kind == S::VarDecl || (s.kind == S::For && !s.forIsDestructure))
            declareLocal(s.varId, s.varType);
        for (auto& binding : s.destructureItems)
            if (!binding.isWildcard)
                declareLocal(binding.varId, binding.varType);
        if (s.kind == S::Defer) {
            const auto* outer = cleanup;
            const DeferScope current{blocks.size(), loops.size()};
            cleanup = &current;
            children(s);
            cleanup = outer;
        } else
            children(s);
        if (loop)
            loops.pop_back();
    }
    void call(const HirExpr& e) {
        if (e.symbolId >= mod.functions.size()) {
            error(e.loc, "unknown call target");
            return;
        }
        auto& callee = mod.functions[e.symbolId];
        if (exposed && callee.privateDependency)
            error(e.loc, "private dependency in public template");
        if (!callee.body && !callee.isNative && !callee.isExternal && !callee.isImported && !callee.isBuiltin && !callee.isPrelude && expanded)
            error(e.loc, "unresolved call to " + callee.name);
        if (e.kind == E::MethodCall && !e.object && !e.isMutatingCall)
            error(e.loc, "missing receiver");
        if (expanded && callee.isInline)
            error(e.loc, "unexpanded inline call");
        // 展开前的内联调用必须有可复制的模板，否则展开结果会缺少返回值
        if (!expanded && callee.isInline && !callee.body && !callee.unexpandedBody)
            error(e.loc, "missing inline template for " + callee.name);
        const size_t offset = e.kind == E::MethodCall ? 1 : 0;
        if (e.callArgs.size() + offset != callee.params.size()) {
            error(e.loc, "argument count for " + callee.name);
            return;
        }
        if (!compatible(callee.returnType, e.type) && !compatible(e.type, callee.returnType))
            error(e.loc, "result type for " + callee.name);
        if (e.genericCall) {
            if (e.genericCall->parameters.size() != callee.params.size())
                error(e.loc, "invalid logical signature");
            if (e.genericCall->arguments.size() != callee.canonicalArguments.size())
                error(e.loc, "generic arity mismatch");
            else
                for (size_t i = 0; i < callee.canonicalArguments.size(); ++i) {
                    auto raw = e.genericCall->arguments[i], key = callee.canonicalArguments[i];
                    if (canonicalArgument(types, raw, callee.isInline, callee.runtimeTypeRequired, i) != key)
                        error(e.loc, "generic instance key mismatch");
                }
            for (auto t : e.genericCall->arguments)
                if (!types.isValid(t))
                    error(e.loc, "invalid logical type argument");
        }
        std::vector<bool> seen(callee.params.size());
        for (auto& a : e.callArgs) {
            if (a.paramIndex < offset || a.paramIndex >= seen.size() || seen[a.paramIndex] || (!a.value && !a.isMutPtr)) {
                error(e.loc, "invalid argument slot for " + callee.name);
                continue;
            }
            seen[a.paramIndex] = true;
            if (!a.value)
                continue;
            auto actual = a.value->type;
            auto physical = callee.params[a.paramIndex].type;
            if (compatible(actual, physical))
                continue;
            if (e.genericCall && a.paramIndex < e.genericCall->parameters.size() && compatible(actual, e.genericCall->parameters[a.paramIndex]))
                continue;
            // 泛型类的共享构造器以 AnyRef 接收可空引用。
            if (types.isValid(callee.ownerStructType) && physical == types.anyRefType() && types.isNullableRef(actual)) {
                const auto& shared = types.get(callee.ownerStructType).genericArgIsShared;
                if (std::find(shared.begin(), shared.end(), true) != shared.end())
                    continue;
            }
            error(a.value->loc, "argument type for " + callee.name + " (" + std::to_string(actual) + " vs " + std::to_string(physical) + ")");
        }
    }
    void check(const HirExpr& e) {
        if (!types.isValid(e.type)) {
            error(e.loc, "invalid expression type");
            return;
        }
        if (mod.hasPluginContexts) {
            if (auto id = mod.protocolTarget(e); id != INVALID_LIR_ID) {
                size_t arity = e.kind == E::Equals || e.kind == E::When || e.kind == E::Binary ? 2 : 1;
                if (e.callArgs.size() > 1 || (!e.callArgs.empty() && !e.callArgs.front().value))
                    error(e.loc, "invalid object protocol arguments");
                else
                    implicitTarget(e.loc, id, arity, e.callArgs.empty() ? nullptr : e.callArgs.front().value.get(), e.callArgs.empty() ? 0 : e.callArgs.front().paramIndex);
            }
        }
        if (mod.suspends(e, types)) {
            if (cleanup)
                error(e.loc, "suspend call is not allowed inside 'defer'");
            if (expanded && (!fn || !fn->isSuspend))
                error(e.loc, "suspend call is not allowed inside non-suspend function");
        }
        // 清理体可能通过多层内联取得非局部退出。只允许跳到本层 defer 内部的循环或内联块
        if (expanded && cleanup) {
            auto escapes = [](const auto& stack, size_t first, uint32_t target) { return std::find(stack.begin() + static_cast<ptrdiff_t>(first), stack.end(), target) == stack.end(); };
            if (e.kind == E::Return || (e.kind == E::InlineReturn && escapes(blocks, cleanup->firstBlock, e.symbolId)) || (e.kind == E::Propagate && escapes(blocks, cleanup->firstBlock, e.propagateInlineTargetId)) ||
                ((e.kind == E::Break || e.kind == E::Continue) && escapes(loops, cleanup->firstLoop, e.symbolId))) {
                // 模板本身与调用方都可含同一个非法跳转，按源位置只报告一次
                const auto& file = fn && !fn->sourceFile.empty() ? fn->sourceFile : mod.sourceFile;
                if (std::ranges::none_of(diag.items(), [&](const Diagnostic& d) { return d.isError && d.file == file && d.line == e.loc.line && d.column == e.loc.column; }))
                    diag.error(file, e.loc, "cannot jump out of 'defer' through an inlined lambda");
            }
        }
        const auto saved = localFunctions.size();
        if (e.propagateInlineTargetId != INVALID_LIR_ID && std::find(blocks.begin(), blocks.end(), e.propagateInlineTargetId) == blocks.end())
            error(e.loc, "unknown propagation target");
        switch (e.kind) {
        case E::Block:
        case E::InlineBlock:
            if (e.kind == E::InlineBlock) {
                blocks.push_back(e.symbolId);
                if (e.isMutatingCall) {
                    if (e.inlineReceiverLocal == INVALID_LIR_ID || (fn && e.inlineReceiverLocal >= localTypes.size()))
                        error(e.loc, "missing inline receiver binding");
                } else if (e.inlineReceiverLocal != INVALID_LIR_ID) {
                    error(e.loc, "unexpected inline receiver binding");
                }
            }
            for (auto& stmt : e.stmts) {
                if (!stmt)
                    error(e.loc, "missing statement");
                else if (stmt->localFunc)
                    localFunctions.push_back(stmt->localFunc->id);
            }
            break;
        case E::LocalFuncCall:
            if (std::find(localFunctions.begin(), localFunctions.end(), e.symbolId) == localFunctions.end())
                error(e.loc, "unknown local function");
            break;
        case E::IntLit:
            if (!types.isInteger(e.type))
                error(e.loc, "invalid integer literal");
            break;
        case E::StringLit:
            if (e.type != types.stringType())
                error(e.loc, "invalid string literal");
            break;
        case E::FloatLit:
            if (!types.isFloat(e.type))
                error(e.loc, "invalid float literal");
            break;
        case E::ClosureCall:
            if (!e.object)
                error(e.loc, "missing closure");
            break;
        case E::Return:
            if (!fn)
                error(e.loc, "return outside function");
            else if (!e.isNonLocalReturn && !compatible(e.returnValue ? e.returnValue->type : types.unitType(), fn->returnType))
                error(e.loc, "return type mismatch");
            break;
        case E::Call:
        case E::MethodCall:
            call(e);
            break;
        case E::VirtualCall:
            if (!e.object)
                error(e.loc, "missing virtual receiver");
            dispatch(e);
            break;
        case E::ClosureCreate:
            if (e.closureFunc && types.get(e.type).kind == TypeKind::Function && types.get(e.type).isSuspend != e.closureFunc->isSuspend)
                error(e.loc, "inconsistent closure calling contract");
            if (!e.closureFunc || (e.closureEnvType == INVALID_TYPE_ID ? !e.closureCaptureExprs.empty() : !types.isValid(e.closureEnvType) || types.get(e.closureEnvType).fields.size() != e.closureCaptureExprs.size()))
                error(e.loc, "invalid closure captures");
            else if (types.isValid(e.closureEnvType)) {
                auto& fields = types.get(e.closureEnvType).fields;
                for (size_t i = 0; i < fields.size(); ++i)
                    if (!e.closureCaptureExprs[i] || !compatible(e.closureCaptureExprs[i]->type, fields[i].type))
                        error(e.loc, "capture type mismatch");
            }
            break;
        case E::LocalRef:
            if (fn && e.symbolId >= fn->localCount)
                error(e.loc, "local outside function");
            // 安全调用等隐式临时槽没有 VarDecl，只对有声明的槽核对引用类型。
            else if (fn && types.isValid(localTypes[e.symbolId]) && localTypes[e.symbolId] != e.type)
                error(e.loc, "local reference type mismatch");
            break;
        case E::ParamRef: {
            if (!fn) {
                error(e.loc, "parameter outside function");
                break;
            }
            auto param = std::find_if(fn->params.begin(), fn->params.end(), [&](const auto& p) { return p.id == e.symbolId; });
            if (param == fn->params.end())
                error(e.loc, "parameter outside function");
            else if (param->type != e.type)
                error(e.loc, "parameter reference type mismatch");
            break;
        }
        case E::GlobalRef:
            if (e.symbolId >= mod.globals.size())
                error(e.loc, "unknown global");
            break;
        case E::NullLit:
            if (!types.isNullable(e.type))
                error(e.loc, "null in non-null type");
            break;
        case E::BoolLit:
            if (e.type != types.booleanType())
                error(e.loc, "invalid Boolean literal");
            break;
        case E::Binary:
            if (!e.lhs || !e.rhs)
                error(e.loc, "missing binary operand");
            break;
        case E::If:
            if (!e.cond || !e.thenBranch || e.cond->type != types.booleanType())
                error(e.loc, "invalid condition");
            break;
        case E::Break:
        case E::Continue:
            if (std::find(loops.begin(), loops.end(), e.symbolId) == loops.end())
                error(e.loc, "unknown loop");
            break;

        case E::InlineReturn:
            if (std::find(blocks.begin(), blocks.end(), e.symbolId) == blocks.end())
                error(e.loc, "unknown inline block");
            break;
        case E::TypeWitnessConst:
            if (e.type != types.typeWitnessType() || !types.isValid(e.castTargetType))
                error(e.loc, "invalid type witness constant");
            break;
        case E::TypeWitnessDeriveNullable:
            if (e.type != types.typeWitnessType() || !e.operand || e.operand->type != types.typeWitnessType())
                error(e.loc, "invalid nullable type witness derivation");
            break;
        case E::CallbackAlloc:
            if (!e.operand || !compatible(e.operand->type, e.castTargetType) || types.get(e.castTargetType).kind != TypeKind::Function || types.get(e.castTargetType).isSuspend || types.get(e.castTargetType).isReceiverFunc)
                error(e.loc, "invalid native callback allocation");
            break;
        default:
            break;
        }
        children(e);
        localFunctions.resize(saved);
        if (e.kind == E::InlineBlock)
            blocks.pop_back();
    }
};
} // namespace
bool verifyHir(const HirModule& mod, DiagnosticEngine& diag, HirChanges changes, bool expanded) {
    Verifier v{mod, diag, mod.types, expanded};
    if (!changes.declarationsChanged) {
        for (auto id : changes.bodies) {
            if (id >= mod.functions.size())
                v.error({}, "unknown changed function");
            else
                v.check(mod.functions[id]);
        }
        return !diag.hasErrors();
    }
    // 省略挂起依赖与内联清理分析的模块不能由变换暗中引入挂起契约
    if (!mod.usesSuspend) {
        auto hasSuspend = [](const auto& slots) { return std::ranges::any_of(slots, &HirCallContract::isSuspend); };
        if (hasSuspend(mod.localContracts) || std::ranges::any_of(mod.interfaceSlots, [&](const auto& entry) { return hasSuspend(entry.second); }))
            v.error({}, "suspend call contract in ordinary module");
    }
    for (auto& f : mod.functions) {
        if (!mod.usesSuspend && f.isSuspend)
            v.error(f.loc, "suspend declaration in ordinary module");
        if (f.id != &f - mod.functions.data())
            v.error(f.loc, "function id mismatch");

        if (!f.isBuiltin && !f.hasStandaloneEntry() && (!f.isInline || f.isExported || f.isImported || f.isClosureEntry))
            v.error(f.loc, "a template requiring inline expansion cannot be called independently");
        if (f.isImported && (f.importModule.empty() || f.importModule == mod.moduleName))
            v.error(f.loc, "invalid import owner");
        if (f.body)
            v.check(f);
        if (f.unexpandedBody && expanded) {
            v.expanded = false;
            v.exposed = f.templateId < mod.templates.size() && mod.templates[f.templateId].published && !mod.templates[f.templateId].dependency;
            v.check(f, true);
            v.exposed = false;
            v.expanded = true;
        }
    }
    for (auto& g : mod.globals) {
        if (g.id != &g - mod.globals.data() || !mod.types.isValid(g.type))
            v.error(g.loc, "invalid global declaration");
        if (g.initExpr)
            v.check(*g.initExpr);
    }
    for (auto& [id, caps] : mod.localTypeCaptures) {
        const auto& fields = mod.types.get(id).fields;
        for (auto& c : caps)
            if (c.innerParamIndex >= fields.size() || fields[c.innerParamIndex].type != c.type)
                v.error({}, "invalid local type capture");
    }
    for (auto& t : mod.types.allTypes()) {
        if (!mod.usesSuspend && t.isSuspend)
            v.error({}, "suspend function type in ordinary module");
        for (auto id : t.genericDisplayArgs)
            if (!mod.types.isValid(id))
                v.error({}, "invalid generic argument");
        for (auto& table : t.itable) {
            for (uint32_t slot = 0; slot < table.methodFuncIds.size(); ++slot) {
                auto id = table.methodFuncIds[slot];
                if (id == INVALID_LIR_ID)
                    continue;
                const auto* contract = mod.dispatchSlot(table.ifaceTypeHash, slot);
                if (!contract || id >= mod.functions.size() || !mod.functions[id].hasStandaloneEntry())
                    v.error({}, "invalid dispatch target");
                else if (contract->isSuspend != mod.functions[id].isSuspend || (contract->contextType != INVALID_TYPE_ID && contract->argumentCount() != mod.functions[id].params.size()))
                    v.error(mod.functions[id].loc, "inconsistent interface calling contract");
            }
        }
    }
    return !diag.hasErrors();
}
} // namespace yk
