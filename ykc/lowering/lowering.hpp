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
            TypeId setterResultType = INVALID_TYPE_ID;
        };
        std::vector<Step> steps;
        bool hasHeapSpan = false;
        size_t heapAnchorStep = 0;
        size_t heapLeafStep = 0;
        uint32_t heapObjLocal = INVALID_LIR_ID;
        uint32_t heapOffLocal = INVALID_LIR_ID;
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
    void computeHeapSpanAddr(ResolvedLValue& rlv, std::vector<uint32_t>& outChainLocals, const SourceLoc& loc);
    uint32_t readLValueChain(ResolvedLValue& rlv, std::vector<uint32_t>& outChainLocals, const SourceLoc& loc);
    void writeLValueChain(const ResolvedLValue& rlv, const std::vector<uint32_t>& chainLocals, uint32_t newLeafLocal, const SourceLoc& loc);
    uint32_t tryLowerHeapOffsetRead(const HirExpr& expr);

    void lowerStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerVarDeclStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerDestructureDeclStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerAssignStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerIncDecStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerWhileStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerDoWhileStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerForStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerForRangeStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType);
    YK_NOINLINE void lowerForArrayStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType);
    YK_NOINLINE void emitRawArrayRangeForLoop(const HirStmt& stmt, uint32_t arrVal, TypeId arrType, uint32_t startIdxVal, uint32_t endIdxVal, const char* bbPrefix);
    YK_NOINLINE void lowerForBuiltinArrayStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType);
    YK_NOINLINE void lowerForIndexedSliceStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType);
    YK_NOINLINE void lowerForArrayListStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType);
    YK_NOINLINE void lowerForStringStmt(const HirStmt& stmt, uint32_t iterVal);
    YK_NOINLINE void lowerForIteratorStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType);
    void lowerDestructure(bool isVal, const std::vector<HirDestructureBinding>& items, uint32_t srcLocal, const SourceLoc& loc);
    void lowerLocalFunc(const HirFunction& lf);
    uint32_t lowerLiftedFunc(const HirFunction& lf);
    uint32_t lowerExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerLiteralExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerStringTemplateExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerNullableWrapExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerNullableUnwrapExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerElvisExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerPropagateExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerTypeCheckExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerTypeCastExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerLateinitCheckExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerSmartCastRefExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerEnumConstructExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerEnumAccessExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerLocalOrThisRefExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerMemberAccessExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerUnaryOrBuiltinExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerEqualityExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerRangeInExpr(const HirExpr& expr, uint32_t l, uint32_t r);
    YK_NOINLINE uint32_t lowerBinaryExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerCallOrConstructExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerVirtualCallExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerMethodCallExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerDataCopyCallExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerLocalFuncCallExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerClosureCreateExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerClosureCallExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerArrayInitLambdaExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerArrayInitListExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerInlineBlockExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerInlineReturnExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerReturnExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerBreakOrContinueExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerShortCircuit(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerIf(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerWhen(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerBlock(const HirExpr& expr, uint32_t loopIdForScope = INVALID_LIR_ID);
    YK_NOINLINE uint32_t lowerEquals(uint32_t lhsLocal, uint32_t rhsLocal, TypeId type, const SourceLoc& loc);
    YK_NOINLINE uint32_t lowerHashCode(uint32_t valLocal, TypeId type, const SourceLoc& loc);
    YK_NOINLINE uint32_t lowerToString(uint32_t valLocal, TypeId type, const SourceLoc& loc);
    YK_NOINLINE uint32_t lowerTypeCheckValue(uint32_t srcLocal, TypeId srcType, TypeId targetType, int32_t enumVarOrd, bool isNegated, const SourceLoc& loc, const HirExpr* witnessExpr = nullptr, bool witnessSiteNullable = false);
    YK_NOINLINE uint32_t lowerIsNullCheck(uint32_t srcLocal, TypeId srcType, const SourceLoc& loc);
    YK_NOINLINE uint32_t lowerSafeMemberOrCall(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerCallArgsAndEmit(uint32_t targetHirFuncId, const std::vector<HirCallArgInit>& callArgs, const std::vector<TypeId>& paramTypes, bool hasMutatingThis, uint32_t mutatingRecvLocal, TypeId retType,
                                              const SourceLoc& loc);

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

    // 局部函数与闭包提升映射
    std::vector<LirFunction> m_liftedFuncs;
    std::unordered_map<const HirFunction*, uint32_t> m_liftedHirToLirId;
    std::unordered_map<uint32_t, uint32_t> m_localFuncToLirId;
    std::unordered_map<uint32_t, std::vector<HirCapture>> m_localFuncCaptures;
    std::vector<ActiveLocalFuncEntry> m_activeLocalFuncStack;
    const std::vector<uint32_t>* m_curCallParamSlots = nullptr;

    // 对象守卫与构造边界（D9、D12）
    uint8_t memberGuardKind(const HirFunction& hf) const;
    bool classObjNeedsFieldGuard(uint32_t local) const;
    void noteGuarded(uint32_t local);
    std::unordered_map<TypeId, bool> m_internalClassTypes;
    // 本帧已在入口核验的接收者参数与正在构造的自身对象：其状态位在本帧存活期间不会改变，可省略后续检查
    uint32_t m_guardedReceiver = INVALID_LIR_ID;
    uint32_t m_ctorSelfLocal = INVALID_LIR_ID;
    bool m_ctorTracked = false;
    bool m_inLiftedFunc = false;
    // 当前基本块内已核验且之后未被改写的对象局部变量
    uint32_t m_guardBlock = INVALID_LIR_ID;
    std::vector<uint32_t> m_blockGuarded;
};

std::string compileWithStdToLirDump(const std::string& src, std::string* outFirstErr = nullptr);

} // namespace yk
