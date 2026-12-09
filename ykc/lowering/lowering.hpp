#pragma once

#include "frontend/hir.hpp"
#include "lowering/lir.hpp"

#include <vector>

namespace yk {

class Lowering {
public:
    LirModule lower(const HirModule& hir);

private:
    struct LoopTargets {
        uint32_t continueBlock = INVALID_LIR_ID;
        uint32_t breakBlock = INVALID_LIR_ID;
    };

    uint32_t newTemp(TypeId type, const std::string& hint);
    uint32_t newBlock(const std::string& label);
    void switchToBlock(uint32_t blockId);
    bool isCurrentOpen() const;
    void emit(LirInst inst);
    void terminateJump(uint32_t target, const SourceLoc& loc);
    void terminateBranch(uint32_t condLocal, uint32_t trueTarget, uint32_t falseTarget, const SourceLoc& loc);
    void terminateReturn(bool hasValue, uint32_t valueLocal, const SourceLoc& loc);

    void lowerStmt(const HirStmt& stmt);
    uint32_t lowerExpr(const HirExpr& expr);
    uint32_t lowerShortCircuit(const HirExpr& expr);
    uint32_t lowerIf(const HirExpr& expr);
    uint32_t lowerBlock(const HirExpr& expr);

    const HirModule* m_hir = nullptr;
    LirFunction* m_fn = nullptr;
    uint32_t m_curBlock = INVALID_LIR_ID;
    uint32_t m_tempCounter = 0;
    std::vector<uint32_t> m_hirLocalMap;
    std::vector<LoopTargets> m_loopStack;
};

} // namespace yk
