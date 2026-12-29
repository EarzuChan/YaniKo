#pragma once
#include "frontend/hir.hpp"
#include <type_traits>

namespace yk {
std::unique_ptr<HirExpr> cloneHir(const HirExpr& src);

// 与普通 Call / VirtualCall 共用绑定结果，枚举时不改动求值顺序和左值的读写位置
struct HirImplicitSite {
    HirImplicitCall kind;
    size_t index;
    SourceLoc loc;
    uint32_t funcId;
    size_t arity;
    uint64_t ifaceHash;
    uint32_t slot;
};

template <class N, class F> void visitImplicitCalls(const N& node, const HirModule& mod, const TypeTable& types, F&& visit) {
    using K = HirImplicitCall;
    auto add = [&](K kind, size_t index, SourceLoc loc, uint32_t id, size_t arity, uint64_t hash = 0, uint32_t slot = 0) {
        if (id != INVALID_LIR_ID || (hash && slot != INVALID_LIR_ID))
            visit(HirImplicitSite{kind, index, loc, id, arity, hash, slot});
    };
    if constexpr (std::is_same_v<N, HirStmt>) {
        add(K::Operator, 0, node.loc, node.operatorFuncId, node.kind == HirStmt::Kind::IncDec ? 1u : 2u, node.operatorIfaceHash, node.operatorSlotIdx);
        add(K::ListSize, 0, node.loc, node.forListSizeGetterFn, 1);
        add(K::ListGet, 0, node.loc, node.forListGetFn, 2);
        add(K::Iterator, 0, node.loc, node.forIteratorFn, 1, node.forIteratorIfaceHash, node.forIteratorSlotIdx);
        add(K::HasNext, 0, node.loc, node.forHasNextFn, 1, node.forHasNextIfaceHash, node.forHasNextSlotIdx);
        add(K::Next, 0, node.loc, node.forNextFn, 1, node.forNextIfaceHash, node.forNextSlotIdx);
        for (size_t i = 0; i < node.destructureItems.size(); ++i) {
            const auto& part = node.destructureItems[i];
            if (!part.isWildcard)
                add(K::Component, i, part.loc, part.componentFuncId, 1);
        }
    } else {
        static_assert(std::is_same_v<N, HirLValue>);
        auto receiver = node.rootKind == HirLValue::RootKind::DelegatedLocal ? 1u : 0u;
        if (!node.storeOnly || !node.steps.empty())
            add(K::DelegateGet, 0, node.loc, node.delegateGetFuncId, receiver);
        size_t stop = 0;
        if (node.steps.size() > 1 || node.delegateSetFuncId != INVALID_LIR_ID) {
            for (size_t i = node.steps.size(); i > 0; --i) {
                if (mod.stopsWriteback(node, i - 1, types)) {
                    stop = i;
                    break;
                }
            }
        }
        if (!stop)
            add(K::DelegateSet, 0, node.loc, node.delegateSetFuncId, receiver + 1u);
        for (size_t i = 0; i < node.steps.size(); ++i) {
            const auto& step = node.steps[i];
            if (!node.storeOnly || i + 1 != node.steps.size())
                add(K::Get, i, step.loc, step.getterFuncId, 1 + step.indexArgs.size(), step.getterIfaceHash, step.getterSlotIdx);
            if (i + 1 >= stop)
                add(K::Set, i, step.loc, step.setterFuncId, 2 + step.indexArgs.size(), step.vcallIfaceHash, step.setterSlotIdx);
        }
    }
}

// 只枚举所有权边。克隆时额外传入已按原形状分配的目标，成对访问槽位。
// 这是结构顺序；有求值语义的操作由调用方指定访问策略。
template <bool skipNestedDefaults = false, class N, class F, class... D> void hirChildren(N& n, F&& visit, D&... dst) {
    using T = std::remove_const_t<N>;
    if constexpr (std::is_base_of_v<HirImplicitCaller, T>) {
        if (n.implicitArgs)
            for (size_t i = 0; i < n.implicitArgs->size(); ++i)
                visit((*n.implicitArgs)[i].value, (*dst.implicitArgs)[i].value...);
    }
    if constexpr (std::is_same_v<T, HirExpr>) {
        visit(n.object, dst.object...);
        visit(n.indexExpr, dst.indexExpr...);
        visit(n.safeAction, dst.safeAction...);
        visit(n.fallbackExpr, dst.fallbackExpr...);
        for (size_t i = 0; i < n.enumPayloadArgs.size(); ++i)
            visit(n.enumPayloadArgs[i], dst.enumPayloadArgs[i]...);
        visit(n.operand, dst.operand...);
        visit(n.lhs, dst.lhs...);
        visit(n.rhs, dst.rhs...);
        if (n.isMutatingCall)
            visit(n.mutatingLValue, dst.mutatingLValue...);
        for (size_t i = 0; i < n.callArgs.size(); ++i) {
            if constexpr (skipNestedDefaults) {
                if (n.callArgs[i].defaultSlot)
                    continue;
            }
            visit(n.callArgs[i].value, dst.callArgs[i].value...);
            if (n.callArgs[i].isMutPtr)
                visit(n.callArgs[i].mutPtrLValue, dst.callArgs[i].mutPtrLValue...);
        }
        visit(n.arrayInitBody, dst.arrayInitBody...);
        for (size_t i = 0; i < n.arrayElems.size(); ++i)
            visit(n.arrayElems[i], dst.arrayElems[i]...);
        visit(n.closureFunc, dst.closureFunc...);
        for (size_t i = 0; i < n.closureCaptureExprs.size(); ++i)
            visit(n.closureCaptureExprs[i], dst.closureCaptureExprs[i]...);
        visit(n.cond, dst.cond...);
        visit(n.thenBranch, dst.thenBranch...);
        visit(n.elseBranch, dst.elseBranch...);
        visit(n.whenSubject, dst.whenSubject...);
        for (size_t i = 0; i < n.whenEntries.size(); ++i) {
            for (size_t j = 0; j < n.whenEntries[i].conditions.size(); ++j)
                visit(n.whenEntries[i].conditions[j].expr, dst.whenEntries[i].conditions[j].expr...);
            visit(n.whenEntries[i].body, dst.whenEntries[i].body...);
        }
        for (size_t i = 0; i < n.stmts.size(); ++i)
            visit(n.stmts[i], dst.stmts[i]...);
        visit(n.tailExpr, dst.tailExpr...);
        visit(n.returnValue, dst.returnValue...);
        for (size_t i = 0; i < n.templateExprs.size(); ++i)
            visit(n.templateExprs[i], dst.templateExprs[i]...);
    } else if constexpr (std::is_same_v<T, HirStmt>) {
        if (n.kind == HirStmt::Kind::Assign || n.kind == HirStmt::Kind::IncDec)
            visit(n.lvalue, dst.lvalue...);
        visit(n.value, dst.value...);
        visit(n.iterable, dst.iterable...);
        visit(n.cond, dst.cond...);
        visit(n.body, dst.body...);
        visit(n.localFunc, dst.localFunc...);
        visit(n.expr, dst.expr...);
    } else if constexpr (std::is_same_v<T, HirLValue>) {
        visit(n.rootExpr, dst.rootExpr...);
        for (size_t i = 0; i < n.steps.size(); ++i) {
            visit(n.steps[i].indexExpr, dst.steps[i].indexExpr...);
            for (size_t j = 0; j < n.steps[i].indexArgs.size(); ++j)
                visit(n.steps[i].indexArgs[j], dst.steps[i].indexArgs[j]...);
        }
    } else if constexpr (std::is_same_v<T, HirFunction>) {
        for (size_t i = 0; i < n.captures.size(); ++i)
            visit(n.captures[i], dst.captures[i]...);
        visit(n.body, dst.body...);
    } else if constexpr (std::is_same_v<T, HirGlobalVar>) {
        visit(n.initExpr, dst.initExpr...);
    } else if constexpr (std::is_same_v<T, HirModule>) {
        for (auto& fn : n.functions)
            visit(fn);
        for (auto& g : n.globals)
            visit(g);
        for (auto& [id, caps] : n.localTypeCaptures)
            for (auto& c : caps)
                visit(c);
    } else
        static_assert(std::is_same_v<T, HirCapture>);
}

// 默认实参中的嵌套调用有自己的默认参数槽。只改写当前作用域，包含捕获表达式，跳过嵌套函数体。
template <class N, class F> void rewriteDefaultRefs(N& node, F&& rewrite) {
    if constexpr (std::is_same_v<N, HirExpr>) {
        if (node.kind == HirExpr::Kind::ParamRef || node.kind == HirExpr::Kind::ThisRef || node.kind == HirExpr::Kind::CallArgParamRef) {
            rewrite(node);
            return;
        }
    }
    hirChildren<true>(node, [&](auto& child) {
        if constexpr (requires { child.get(); }) {
            if constexpr (!std::is_same_v<std::remove_reference_t<decltype(*child)>, HirFunction>) {
                if (child)
                    rewriteDefaultRefs(*child, rewrite);
            }
        } else
            rewriteDefaultRefs(child, rewrite);
    });
}

template <class N, class F> void walkHir(const N& node, F&& enter) {
    if (!enter(node))
        return;
    hirChildren(node, [&](const auto& child) {
        if constexpr (requires { child.get(); }) {
            if (child)
                walkHir(*child, enter);
        } else
            walkHir(child, enter);
    });
}

// 后序变换，替换后的节点不重复访问。函数边界可剪枝。
template <class N, class F, class P> void transformHir(N& node, F&& replace, P&& descend) {
    if (!descend(node))
        return;
    hirChildren(node, [&](auto& child) {
        if constexpr (requires { child.get(); }) {
            if (child) {
                transformHir(*child, replace, descend);
                replace(child);
            }
        } else
            transformHir(child, replace, descend);
    });
}
} // namespace yk
