#pragma once

#include "frontend/hir.hpp"
#include "lowering/lir.hpp"

#include <unordered_map>
#include <vector>

namespace yk {

class Lowering {
public:
    LirModule lower(const HirModule& hir);

private:
    struct LoopTargets {
        uint32_t loopId = 0;
        uint32_t continueBlock = INVALID_LIR_ID;
        uint32_t breakBlock = INVALID_LIR_ID;
        bool isDoWhile = false;
        const HirExpr* doWhileCond = nullptr;
        uint32_t doWhileBodyBB = INVALID_LIR_ID;
        size_t deferScopeIndex = 0;
    };

    struct DeferScope {
        uint32_t loopId = INVALID_LIR_ID;
        std::vector<const HirExpr*> activeDefers;
    };

    struct InlineBlockTarget {
        uint32_t blockId = 0;
        uint32_t resultLocal = INVALID_LIR_ID;
        uint32_t exitBlock = INVALID_LIR_ID;
        size_t deferScopeIndex = 0;
        TypeId resultType = INVALID_TYPE_ID;
        bool reachedExit = false;
    };

    struct ResolvedLValue {
        HirLValue::RootKind rootKind = HirLValue::RootKind::Local;
        uint32_t rootId = 0;
        TypeId rootType = INVALID_TYPE_ID;
        bool rootIsMutatingThis = false;
        uint32_t rootExprLocal = INVALID_LIR_ID;
        uint32_t delegateGetFuncId = INVALID_LIR_ID;
        uint32_t delegateSetFuncId = INVALID_LIR_ID;
        bool delegateSetIsMutating = false;
        struct Step {
            HirLValueStep::Kind kind = HirLValueStep::Kind::Field;
            SourceLoc loc;
            uint32_t fieldIndex = 0;
            uint32_t getterFuncId = INVALID_LIR_ID;
            uint32_t setterFuncId = INVALID_LIR_ID;
            bool isVirtual = false;
            uint64_t vcallIfaceHash = 0;
            uint32_t getterSlotIdx = 0;
            uint32_t setterSlotIdx = 0;
            uint32_t indexLocal = INVALID_LIR_ID;
            std::vector<uint32_t> indexArgLocals;
            TypeId containerType = INVALID_TYPE_ID;
            TypeId resultType = INVALID_TYPE_ID;
        };
        std::vector<Step> steps;
    };

    struct ActiveLocalFuncEntry {
        uint32_t localFuncId = 0;
        std::vector<uint32_t> captureLirLocals;
    };

    uint32_t newTemp(TypeId type, const std::string& hint);
    uint32_t newBlock(const std::string& label);
    void switchToBlock(uint32_t blockId);
    bool isCurrentOpen() const;
    void emit(LirInst inst);
    void emitCopy(uint32_t dst, uint32_t src, TypeId type, const SourceLoc& loc);
    uint32_t ensureUnitLocal(uint32_t val, TypeId type, const SourceLoc& loc);
    void terminateJump(uint32_t target, const SourceLoc& loc);
    void terminateBranch(uint32_t condLocal, uint32_t trueTarget, uint32_t falseTarget, const SourceLoc& loc);
    void terminateReturn(bool hasValue, uint32_t valueLocal, const SourceLoc& loc);
    void terminateUnreachable(const SourceLoc& loc);

    void runDefersDownTo(size_t targetScopeInclusive);
    void runSingleScopeDefers(size_t scopeIndex);

    ResolvedLValue resolveLValueOnce(const HirLValue& lv);
    uint32_t readLValueChain(const ResolvedLValue& rlv, std::vector<uint32_t>& outChainLocals, const SourceLoc& loc);
    void writeLValueChain(const ResolvedLValue& rlv, const std::vector<uint32_t>& chainLocals, uint32_t newLeafLocal, const SourceLoc& loc);

    void lowerStmt(const HirStmt& stmt);
    void lowerDestructure(bool isVal, const std::vector<HirDestructureBinding>& items, uint32_t srcLocal, const SourceLoc& loc);
    void lowerLocalFunc(const HirFunction& lf);
    uint32_t lowerLiftedFunc(const HirFunction& lf);
    uint32_t lowerExpr(const HirExpr& expr);
    uint32_t lowerShortCircuit(const HirExpr& expr);
    uint32_t lowerIf(const HirExpr& expr);
    uint32_t lowerWhen(const HirExpr& expr);
    uint32_t lowerBlock(const HirExpr& expr, uint32_t loopIdForScope = INVALID_LIR_ID);
    uint32_t lowerEquals(uint32_t lhsLocal, uint32_t rhsLocal, TypeId type, const SourceLoc& loc);
    uint32_t lowerHashCode(uint32_t valLocal, TypeId type, const SourceLoc& loc);
    uint32_t lowerToString(uint32_t valLocal, TypeId type, const SourceLoc& loc);
    uint32_t lowerTypeCheckValue(uint32_t srcLocal, TypeId srcType, TypeId targetType, int32_t enumVarOrd, bool isNegated, const SourceLoc& loc);
    uint32_t lowerIsNullCheck(uint32_t srcLocal, TypeId srcType, const SourceLoc& loc);
    uint32_t lowerSafeMemberOrCall(const HirExpr& expr);
    uint32_t lowerCallArgsAndEmit(uint32_t targetHirFuncId, const std::vector<HirCallArgInit>& callArgs, const std::vector<TypeId>& paramTypes, bool hasMutatingThis, uint32_t mutatingRecvLocal, TypeId retType, const SourceLoc& loc);

    const HirModule* m_hir = nullptr;
    const HirFunction* m_curHirFunc = nullptr;
    LirModule* m_mod = nullptr;
    LirFunction* m_fn = nullptr;
    uint32_t m_curBlock = INVALID_LIR_ID;
    uint32_t m_tempCounter = 0;
    std::vector<uint32_t> m_hirLocalMap;
    std::vector<uint32_t> m_hirFuncToLirId;
    uint32_t m_numBaseLirFuncs = 0;
    std::vector<LoopTargets> m_loopStack;
    std::vector<DeferScope> m_deferStack;
    std::vector<InlineBlockTarget> m_inlineBlockStack;

    // 局部函数提升映射
    std::vector<LirFunction> m_liftedFuncs;
    std::unordered_map<uint32_t, uint32_t> m_localFuncToLirId;
    std::unordered_map<uint32_t, std::vector<HirCapture>> m_localFuncCaptures;
    std::vector<ActiveLocalFuncEntry> m_activeLocalFuncStack;
    const std::vector<uint32_t>* m_curCallParamSlots = nullptr;
};

} // namespace yk
