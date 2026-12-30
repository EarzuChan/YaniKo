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
    struct DoWhileEntry {
        size_t deferCount;
        uint32_t block;
    };

    struct LoopTargets {
        uint32_t loopId = 0;
        uint32_t continueBlock = INVALID_LIR_ID;
        uint32_t breakBlock = INVALID_LIR_ID;
        bool inDoWhileCondition = false;
        size_t deferScopeIndex = 0;
        std::vector<DoWhileEntry>* doWhileEntries = nullptr;
    };

    struct InlineBlockTarget {
        uint32_t blockId = 0;
        uint32_t resultLocal = INVALID_LIR_ID;
        uint32_t exitBlock = INVALID_LIR_ID;
        size_t deferScopeIndex = 0;
        TypeId resultType = INVALID_TYPE_ID;
        bool reachedExit = false;
    };

    enum class LValueAccess {
        ReadModify,
        Store,
        Zero
    };

    // 编译期固定的左值位置，运行期仅以普通 LIR 局部值保留对象、索引和偏移
    struct ResolvedLValue {
        const HirLValue* path = nullptr;
        uint32_t rootId = INVALID_LIR_ID;
        struct Projection {
            uint32_t container = INVALID_LIR_ID;
            uint32_t index = INVALID_LIR_ID;
            std::vector<uint32_t> arguments;
        };
        std::vector<Projection> projections;
        uint32_t leaf = INVALID_LIR_ID;
        size_t writebackStop = 0;
        size_t heapLeaf = SIZE_MAX;
        uint32_t heapObject = INVALID_LIR_ID;
        uint32_t heapOffset = INVALID_LIR_ID;
    };

    struct ReceiverBinding {
        enum class Storage {
            Direct,
            Copy,
            Nullable,
            ResultOk
        };
        const ResolvedLValue& target;
        uint32_t local;
        Storage storage;
    };

    // 降级时按登记点绑定默认实参和内联接收者，退出语句和取消边共用同一个登记表
    struct ActiveDefer {
        const HirExpr* body;
        const std::vector<uint32_t>* callParamSlots;
        const ReceiverBinding* inlineWriteback = nullptr;
        uint32_t cancelBlock = INVALID_LIR_ID;
    };

    struct DeferScope {
        uint32_t loopId = INVALID_LIR_ID;
        std::vector<ActiveDefer> activeDefers;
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

    void runCleanup(const ActiveDefer& cleanup);
    uint32_t snapshotLocal(uint32_t local, const SourceLoc& loc);
    void addImplicitArg(LirInst& call, uint32_t slot, const HirExpr& arg);
    void addImplicitArg(LirInst& call, const HirImplicitArg* arg) {
        if (arg)
            addImplicitArg(call, arg->slot, *arg->value);
    }
    void lowerOperatorCall(const HirStmt& stmt, uint32_t lhs, uint32_t dst);
    ResolvedLValue resolveLValueOnce(const HirLValue& lv, LValueAccess access = LValueAccess::ReadModify);
    uint32_t readProjection(const HirLValue& lv, size_t index, const ResolvedLValue::Projection& projection, uint32_t value = INVALID_LIR_ID);
    void writeLValueChain(const ResolvedLValue& target, uint32_t leaf, const SourceLoc& loc);
    void writeReceiver(const ReceiverBinding& receiver, const SourceLoc& loc);
    YK_NOINLINE uint32_t lowerMutatingCall(const HirExpr& expr, const ResolvedLValue* prepared = nullptr, uint32_t okValue = INVALID_LIR_ID);
    uint32_t tryLowerHeapOffsetRead(const HirExpr& expr);

    void lowerStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerVarDeclStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerDestructureDeclStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerAssignStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerIncDecStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerWhileStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerDoWhileStmt(const HirStmt& stmt);
    void jumpToDoWhileCondition(const LoopTargets& loop, const SourceLoc& loc);
    YK_NOINLINE void lowerForStmt(const HirStmt& stmt);
    YK_NOINLINE void lowerForRangeStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType);
    YK_NOINLINE void lowerForArrayStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType);
    YK_NOINLINE void emitRawArrayRangeForLoop(const HirStmt& stmt, uint32_t arrVal, TypeId arrType, uint32_t startIdxVal, uint32_t endIdxVal, const char* bbPrefix);
    YK_NOINLINE void lowerForBuiltinArrayStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType);
    YK_NOINLINE void lowerForIndexedSliceStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType);
    YK_NOINLINE void lowerForArrayListStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType);
    YK_NOINLINE void lowerForStringStmt(const HirStmt& stmt, uint32_t iterVal);
    YK_NOINLINE void lowerForIteratorStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType);
    void lowerDestructure(const HirStmt& stmt, uint32_t srcLocal);
    void lowerLocalFunc(const HirFunction& lf);
    uint32_t lowerLiftedFunc(const HirFunction& lf);
    uint32_t lowerExpr(const HirExpr& expr);
    uint32_t lowerExprImpl(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerLiteralExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerStringTemplateExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerNullableWrapExpr(const HirExpr& expr);
    uint32_t refineLocal(uint32_t src, TypeId type, const SourceLoc& loc);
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
    YK_NOINLINE uint32_t lowerMethodCallExpr(const HirExpr& expr, uint32_t receiver = INVALID_LIR_ID);
    YK_NOINLINE uint32_t lowerDataCopyCallExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerLocalFuncCallExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerClosureCreateExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerClosureCallExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerArrayInitLambdaExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerArrayInitListExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerInlineBlockExpr(const HirExpr& expr, const ReceiverBinding* receiver = nullptr);
    YK_NOINLINE uint32_t lowerInlineReturnExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerReturnExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerBreakOrContinueExpr(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerShortCircuit(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerIf(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerWhen(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerBlock(const HirExpr& expr, uint32_t loopIdForScope = INVALID_LIR_ID);
    bool emitObjectProtocol(const HirExpr& site, const SourceLoc& loc, HirObjectProtocol protocol, TypeId type, uint32_t dst, uint32_t receiver, uint32_t other = INVALID_LIR_ID);
    YK_NOINLINE uint32_t lowerEquals(const HirExpr& site, uint32_t lhsLocal, uint32_t rhsLocal, TypeId type, const SourceLoc& loc);
    YK_NOINLINE uint32_t lowerHashCode(const HirExpr& site, uint32_t valLocal, TypeId type, const SourceLoc& loc);
    YK_NOINLINE uint32_t lowerToString(const HirExpr& site, uint32_t valLocal, TypeId type, const SourceLoc& loc);
    YK_NOINLINE uint32_t lowerTypeCheckValue(uint32_t srcLocal, TypeId srcType, TypeId targetType, int32_t enumVarOrd, bool isNegated, const SourceLoc& loc, const HirExpr* witnessExpr = nullptr, bool witnessSiteNullable = false);
    YK_NOINLINE uint32_t lowerIsNullCheck(uint32_t srcLocal, TypeId srcType, const SourceLoc& loc);
    YK_NOINLINE uint32_t lowerSafeMemberOrCall(const HirExpr& expr);
    YK_NOINLINE uint32_t lowerCallArgsAndEmit(const HirExpr& expr, const std::vector<TypeId>& paramTypes, bool hasMutatingThis, uint32_t mutatingRecvLocal);
    void emitCall(LirInst inst, const HirExpr& expr);
    uint32_t cancelPath(const SourceLoc& loc);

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
    uint32_t m_cancelExit = INVALID_LIR_ID;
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
