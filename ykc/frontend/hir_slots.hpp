#pragma once
#include "frontend/hir_visit.hpp"

namespace yk {
// 用户参数前依次是分派接收器和扩展接收器。默认值契约与插件插槽都按这两个逻辑槽计数
inline uint32_t receiverSlotCount(const AstFuncDecl& decl, bool member) {
    return static_cast<uint32_t>(member) + static_cast<uint32_t>(decl.hasReceiver);
}

// 插件隐藏参数与泛型上下文共用槽改号。嵌套函数的局部编号独立，只更新指向外层的捕获
inline void shiftFunctionLocalSlots(HirFunction& fn, uint32_t first) {
    using E = HirExpr::Kind;
    using S = HirStmt::Kind;
    auto shift = [&](uint32_t& slot) {
        if (slot != INVALID_LIR_ID && slot >= first)
            ++slot;
    };
    for (auto& p : fn.params)
        shift(p.id);
    for (auto& ws : fn.witnessSlots)
        shift(ws.physicalParamIndex);
    if (fn.localCount < first)
        fn.localCount = first;
    ++fn.localCount;
    for (auto* flags : {&fn.paramIsNoinline, &fn.paramIsCrossinline}) {
        flags->resize(fn.params.size());
        flags->insert(flags->begin() + first, false);
    }
    if (!fn.body)
        return;
    transformHir(
        *fn.body, [](auto&) {},
        [&]<class T>(T& node) {
            if constexpr (std::is_same_v<T, HirFunction>) {
                for (auto& cap : node.captures)
                    shift(cap.outerVarId);
                return false;
            } else if constexpr (std::is_same_v<T, HirExpr>) {
                if (node.kind == E::LocalRef || node.kind == E::ParamRef)
                    shift(node.symbolId);
                if (node.kind == E::SafeCall || node.kind == E::SafeMemberAccess)
                    shift(node.safeTempLocalId);
                if (node.kind == E::ArrayInitLambda)
                    shift(node.arrayIdxLocalId);
                if (node.hasWhenSubjectVal)
                    shift(node.whenSubjectLocalId);
            } else if constexpr (std::is_same_v<T, HirStmt>) {
                if (node.kind == S::VarDecl || node.kind == S::For)
                    shift(node.varId);
                for (auto& item : node.destructureItems)
                    if (!item.isWildcard)
                        shift(item.varId);
            } else if constexpr (std::is_same_v<T, HirLValue>) {
                if (node.rootKind == HirLValue::RootKind::Local || node.rootKind == HirLValue::RootKind::DelegatedLocal)
                    shift(node.rootId);
            }
            return true;
        });
}
} // namespace yk
