#include "frontend/hir_inliner.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace yk {
namespace {

class HirInliner {
public:
    HirInliner(HirModule& mod, DiagnosticEngine& diag) : m_mod(mod), m_diag(diag) {}

    void run() {
        // 1. 扫描模块内最大 loopId，避免内联副本与宿主循环标签冲突
        for (const auto& fn : m_mod.functions) {
            if (fn.body) {
                scanMaxLoopId(*fn.body);
            }
        }
        for (const auto& g : m_mod.globals) {
            if (g.initExpr) {
                scanMaxLoopId(*g.initExpr);
            }
        }

        // 2. 检测直接或间接 inline 递归
        if (!checkNoInlineRecursion()) {
            return;
        }

        // 3. 先快照所有 inline 函数的原始未展开模板体，避免预展开丢失转发给内层 inline 的 Lambda 实参或冲掉内层非局部返回边界
        m_origInlineBodies.resize(m_mod.functions.size());
        for (size_t i = 0; i < m_mod.functions.size(); ++i) {
            if (m_mod.functions[i].isInline && m_mod.functions[i].body) {
                m_origInlineBodies[i] = clonePlainExpr(*m_mod.functions[i].body);
            }
        }

        // 4. 展开所有函数（以及全局变量初始化）体内的内联调用
        for (size_t i = 0; i < m_mod.functions.size(); ++i) {
            auto& fn = m_mod.functions[i];
            if (!fn.body) {
                continue;
            }
            uint32_t nextLocal = std::max(fn.localCount, static_cast<uint32_t>(fn.params.size()));
            expandExprInPlace(fn.body, nextLocal, 0);
            fn.localCount = nextLocal;
        }
        for (auto& g : m_mod.globals) {
            if (!g.initExpr) {
                continue;
            }
            uint32_t nextLocal = 0;
            expandExprInPlace(g.initExpr, nextLocal, 0);
        }
    }

private:
    struct RemapCtx {
        uint32_t& nextLocalId;
        uint32_t& nextLoopId;
        uint32_t& nextInlineBlockId;
        uint32_t targetInlineBlockId = INVALID_LIR_ID;
        bool isInliningLambda = false;
        bool keepThisAsHostThis = false;
        const std::vector<std::unique_ptr<HirExpr>>* lambdaCaptureExprs = nullptr;
        std::unordered_map<uint32_t, uint32_t> paramToLocal;
        std::unordered_map<uint32_t, uint32_t> localToLocal;
        std::unordered_map<uint32_t, uint32_t> loopToLoop;
        std::unordered_map<uint32_t, uint32_t> inlineBlkToBlk;
        std::unordered_map<uint32_t, const HirExpr*> inlinedLambdaArgs;

        uint32_t mapLocal(uint32_t oldId) {
            auto it = localToLocal.find(oldId);
            if (it != localToLocal.end()) {
                return it->second;
            }
            uint32_t nid = nextLocalId++;
            localToLocal.emplace(oldId, nid);
            return nid;
        }

        uint32_t mapLoop(uint32_t oldLoopId) {
            auto it = loopToLoop.find(oldLoopId);
            if (it != loopToLoop.end()) {
                return it->second;
            }
            uint32_t nid = nextLoopId++;
            loopToLoop.emplace(oldLoopId, nid);
            return nid;
        }

        uint32_t allocInlineBlock(uint32_t oldBlkId) {
            uint32_t nid = nextInlineBlockId++;
            inlineBlkToBlk[oldBlkId] = nid;
            return nid;
        }

        uint32_t lookupInlineBlock(uint32_t oldBlkId) const {
            auto it = inlineBlkToBlk.find(oldBlkId);
            return (it != inlineBlkToBlk.end()) ? it->second : oldBlkId;
        }
    };

    void scanMaxLoopId(const HirExpr& expr) {
        if (expr.object) {
            scanMaxLoopId(*expr.object);
        }
        if (expr.indexExpr) {
            scanMaxLoopId(*expr.indexExpr);
        }
        if (expr.safeAction) {
            scanMaxLoopId(*expr.safeAction);
        }
        if (expr.fallbackExpr) {
            scanMaxLoopId(*expr.fallbackExpr);
        }
        for (const auto& a : expr.enumPayloadArgs) {
            if (a) {
                scanMaxLoopId(*a);
            }
        }
        if (expr.operand) {
            scanMaxLoopId(*expr.operand);
        }
        if (expr.lhs) {
            scanMaxLoopId(*expr.lhs);
        }
        if (expr.rhs) {
            scanMaxLoopId(*expr.rhs);
        }
        for (const auto& ca : expr.callArgs) {
            if (ca.value) {
                scanMaxLoopId(*ca.value);
            }
        }
        if (expr.arrayInitBody) {
            scanMaxLoopId(*expr.arrayInitBody);
        }
        for (const auto& e : expr.arrayElems) {
            if (e) {
                scanMaxLoopId(*e);
            }
        }
        if (expr.closureFunc && expr.closureFunc->body) {
            scanMaxLoopId(*expr.closureFunc->body);
        }
        for (const auto& c : expr.closureCaptureExprs) {
            if (c) {
                scanMaxLoopId(*c);
            }
        }
        if (expr.cond) {
            scanMaxLoopId(*expr.cond);
        }
        if (expr.thenBranch) {
            scanMaxLoopId(*expr.thenBranch);
        }
        if (expr.elseBranch) {
            scanMaxLoopId(*expr.elseBranch);
        }
        if (expr.whenSubject) {
            scanMaxLoopId(*expr.whenSubject);
        }
        for (const auto& e : expr.whenEntries) {
            for (const auto& c : e.conditions) {
                if (c.expr) {
                    scanMaxLoopId(*c.expr);
                }
            }
            if (e.body) {
                scanMaxLoopId(*e.body);
            }
        }
        for (const auto& s : expr.stmts) {
            if (s) {
                scanMaxLoopIdStmt(*s);
            }
        }
        if (expr.tailExpr) {
            scanMaxLoopId(*expr.tailExpr);
        }
        if (expr.returnValue) {
            scanMaxLoopId(*expr.returnValue);
        }
        for (const auto& te : expr.templateExprs) {
            if (te) {
                scanMaxLoopId(*te);
            }
        }
    }

    void scanMaxLoopIdStmt(const HirStmt& stmt) {
        if (stmt.loopId >= m_nextLoopId) {
            m_nextLoopId = stmt.loopId + 1u;
        }
        if (stmt.value) {
            scanMaxLoopId(*stmt.value);
        }
        if (stmt.cond) {
            scanMaxLoopId(*stmt.cond);
        }
        if (stmt.body) {
            scanMaxLoopId(*stmt.body);
        }
        if (stmt.iterable) {
            scanMaxLoopId(*stmt.iterable);
        }
        if (stmt.localFunc && stmt.localFunc->body) {
            scanMaxLoopId(*stmt.localFunc->body);
        }
        if (stmt.expr) {
            scanMaxLoopId(*stmt.expr);
        }
    }

    void collectInlineCallsExpr(const HirExpr& expr, std::vector<uint32_t>& out) const {
        if ((expr.kind == HirExpr::Kind::Call || expr.kind == HirExpr::Kind::MethodCall) && expr.symbolId < m_mod.functions.size() && m_mod.functions[expr.symbolId].isInline) {
            out.push_back(expr.symbolId);
        }
        if (expr.object) {
            collectInlineCallsExpr(*expr.object, out);
        }
        if (expr.indexExpr) {
            collectInlineCallsExpr(*expr.indexExpr, out);
        }
        if (expr.safeAction) {
            collectInlineCallsExpr(*expr.safeAction, out);
        }
        if (expr.fallbackExpr) {
            collectInlineCallsExpr(*expr.fallbackExpr, out);
        }
        for (const auto& a : expr.enumPayloadArgs) {
            if (a) {
                collectInlineCallsExpr(*a, out);
            }
        }
        if (expr.operand) {
            collectInlineCallsExpr(*expr.operand, out);
        }
        if (expr.lhs) {
            collectInlineCallsExpr(*expr.lhs, out);
        }
        if (expr.rhs) {
            collectInlineCallsExpr(*expr.rhs, out);
        }
        for (const auto& ca : expr.callArgs) {
            if (ca.value) {
                collectInlineCallsExpr(*ca.value, out);
            }
        }
        if (expr.arrayInitBody) {
            collectInlineCallsExpr(*expr.arrayInitBody, out);
        }
        for (const auto& e : expr.arrayElems) {
            if (e) {
                collectInlineCallsExpr(*e, out);
            }
        }
        if (expr.closureFunc && expr.closureFunc->body) {
            collectInlineCallsExpr(*expr.closureFunc->body, out);
        }
        for (const auto& c : expr.closureCaptureExprs) {
            if (c) {
                collectInlineCallsExpr(*c, out);
            }
        }
        if (expr.cond) {
            collectInlineCallsExpr(*expr.cond, out);
        }
        if (expr.thenBranch) {
            collectInlineCallsExpr(*expr.thenBranch, out);
        }
        if (expr.elseBranch) {
            collectInlineCallsExpr(*expr.elseBranch, out);
        }
        if (expr.whenSubject) {
            collectInlineCallsExpr(*expr.whenSubject, out);
        }
        for (const auto& e : expr.whenEntries) {
            for (const auto& c : e.conditions) {
                if (c.expr) {
                    collectInlineCallsExpr(*c.expr, out);
                }
            }
            if (e.body) {
                collectInlineCallsExpr(*e.body, out);
            }
        }
        for (const auto& s : expr.stmts) {
            if (s) {
                collectInlineCallsStmt(*s, out);
            }
        }
        if (expr.tailExpr) {
            collectInlineCallsExpr(*expr.tailExpr, out);
        }
        if (expr.returnValue) {
            collectInlineCallsExpr(*expr.returnValue, out);
        }
        for (const auto& te : expr.templateExprs) {
            if (te) {
                collectInlineCallsExpr(*te, out);
            }
        }
    }

    void collectInlineCallsStmt(const HirStmt& stmt, std::vector<uint32_t>& out) const {
        if (stmt.value) {
            collectInlineCallsExpr(*stmt.value, out);
        }
        if (stmt.cond) {
            collectInlineCallsExpr(*stmt.cond, out);
        }
        if (stmt.body) {
            collectInlineCallsExpr(*stmt.body, out);
        }
        if (stmt.iterable) {
            collectInlineCallsExpr(*stmt.iterable, out);
        }
        if (stmt.localFunc && stmt.localFunc->body) {
            collectInlineCallsExpr(*stmt.localFunc->body, out);
        }
        if (stmt.expr) {
            collectInlineCallsExpr(*stmt.expr, out);
        }
    }

    bool checkNoInlineRecursion() {
        size_t n = m_mod.functions.size();
        std::vector<std::vector<uint32_t>> adj(n);
        for (size_t i = 0; i < n; ++i) {
            if (m_mod.functions[i].isInline && m_mod.functions[i].body) {
                collectInlineCallsExpr(*m_mod.functions[i].body, adj[i]);
            }
        }
        std::vector<uint8_t> color(n, 0);
        bool ok = true;
        auto dfs = [&](auto& self, uint32_t u) -> void {
            color[u] = 1;
            for (uint32_t v : adj[u]) {
                if (color[v] == 1) {
                    const auto& fn = m_mod.functions[v];
                    m_diag.error(fn.sourceFile.empty() ? m_mod.sourceFile : fn.sourceFile, fn.loc, "inline function '" + fn.name + "' cannot be directly or indirectly recursive");
                    ok = false;
                } else if (color[v] == 0) {
                    self(self, v);
                }
            }
            color[u] = 2;
        };
        for (size_t i = 0; i < n; ++i) {
            if (m_mod.functions[i].isInline && color[i] == 0) {
                dfs(dfs, static_cast<uint32_t>(i));
            }
        }
        return ok;
    }

    // 原样克隆（不做重映射，用于把闭包捕获表达式安全插入多个位置）
    std::unique_ptr<HirExpr> clonePlainExpr(const HirExpr& src) {
        uint32_t dummyLocal = 0;
        uint32_t dummyLoop = 0;
        uint32_t dummyInl = 0;
        RemapCtx noop{dummyLocal, dummyLoop, dummyInl};
        return cloneExprImpl(src, noop, false);
    }

    HirLValue cloneLValue(const HirLValue& src, RemapCtx& ctx, bool doRemap) {
        HirLValue out;
        out.rootKind = src.rootKind;
        out.loc = src.loc;
        out.rootId = src.rootId;
        out.rootType = src.rootType;
        out.delegateGetFuncId = src.delegateGetFuncId;
        out.delegateSetFuncId = src.delegateSetFuncId;
        out.delegateSetIsMutating = src.delegateSetIsMutating;
        if (doRemap) {
            if (out.rootKind == HirLValue::RootKind::Local || out.rootKind == HirLValue::RootKind::DelegatedLocal) {
                out.rootId = ctx.mapLocal(out.rootId);
            } else if (out.rootKind == HirLValue::RootKind::This) {
                auto pit = ctx.paramToLocal.find(0u);
                if (pit != ctx.paramToLocal.end()) {
                    out.rootKind = HirLValue::RootKind::Local;
                    out.rootId = pit->second;
                }
            }
        }
        if (src.rootExpr) {
            out.rootExpr = cloneExprImpl(*src.rootExpr, ctx, doRemap);
        }
        out.steps.reserve(src.steps.size());
        for (const auto& s : src.steps) {
            HirLValueStep ns;
            ns.kind = s.kind;
            ns.loc = s.loc;
            ns.fieldIndex = s.fieldIndex;
            ns.getterFuncId = s.getterFuncId;
            ns.setterFuncId = s.setterFuncId;
            ns.isVirtual = s.isVirtual;
            ns.vcallIfaceHash = s.vcallIfaceHash;
            ns.getterSlotIdx = s.getterSlotIdx;
            ns.setterSlotIdx = s.setterSlotIdx;
            ns.resultType = s.resultType;
            if (s.indexExpr) {
                ns.indexExpr = cloneExprImpl(*s.indexExpr, ctx, doRemap);
            }
            for (const auto& ia : s.indexArgs) {
                if (ia) {
                    ns.indexArgs.push_back(cloneExprImpl(*ia, ctx, doRemap));
                }
            }
            out.steps.push_back(std::move(ns));
        }
        return out;
    }

    std::unique_ptr<HirFunction> cloneFunction(const HirFunction& src, RemapCtx& outerCtx, bool doRemap) {
        auto out = std::make_unique<HirFunction>();
        out->id = src.id;
        out->loc = src.loc;
        out->sourceFile = src.sourceFile;
        out->name = src.name;
        out->params = src.params;
        out->returnType = src.returnType;
        out->isExprBody = src.isExprBody;
        out->isInline = src.isInline;
        out->isPublishedApi = src.isPublishedApi;
        out->paramIsNoinline = src.paramIsNoinline;
        out->paramIsCrossinline = src.paramIsCrossinline;
        out->isPrelude = src.isPrelude;
        out->isBuiltin = src.isBuiltin;
        out->isNative = src.isNative;
        out->nativeName = src.nativeName;
        out->isExternal = src.isExternal;
        out->externalDll = src.externalDll;
        out->externalSymbol = src.externalSymbol;
        out->externalParamModes = src.externalParamModes;
        out->isStructMethod = src.isStructMethod;
        out->isClassMethod = src.isClassMethod;
        out->isMutating = src.isMutating;
        out->isCtor = src.isCtor;
        out->isSingletonInit = src.isSingletonInit;
        out->isClosureEntry = src.isClosureEntry;
        out->ownerStructType = src.ownerStructType;
        out->captures = src.captures;
        if (doRemap) {
            for (auto& cap : out->captures) {
                if (cap.outerIsParam) {
                    auto pit = outerCtx.paramToLocal.find(cap.outerVarId);
                    if (pit != outerCtx.paramToLocal.end()) {
                        cap.outerIsParam = false;
                        cap.outerVarId = pit->second;
                    }
                } else {
                    auto lit = outerCtx.localToLocal.find(cap.outerVarId);
                    if (lit != outerCtx.localToLocal.end()) {
                        cap.outerVarId = lit->second;
                    }
                }
            }
        }
        out->annotations = src.annotations;
        out->localCount = src.localCount;
        if (src.body) {
            uint32_t dummyLocal = out->localCount;
            uint32_t dummyLoop = m_nextLoopId;
            uint32_t dummyInl = m_nextInlineBlockId;
            RemapCtx noop{dummyLocal, dummyLoop, dummyInl};
            out->body = cloneExprImpl(*src.body, noop, false);
            m_nextLoopId = dummyLoop;
            m_nextInlineBlockId = dummyInl;
            // 若当前正在展开一个被调 inline 函数体（而非展开调用方传入的 Lambda），该 inline 函数体内部自己书写的 Lambda 中的非局部 return / ? 退出目标是该被调 inline 函数本身，而非外层调用方
            if (doRemap && src.isClosureEntry && !outerCtx.isInliningLambda && outerCtx.targetInlineBlockId != INVALID_LIR_ID) {
                bindInnerLambdaNonLocalExits(*out->body, outerCtx.targetInlineBlockId);
            }
        }
        return out;
    }

    void bindInnerLambdaNonLocalExits(HirExpr& node, uint32_t targetBlkId) {
        if (node.kind == HirExpr::Kind::Return && node.isNonLocalReturn) {
            node.kind = HirExpr::Kind::InlineReturn;
            node.symbolId = targetBlkId;
            node.isNonLocalReturn = false;
        } else if (node.kind == HirExpr::Kind::Propagate && node.isNonLocalReturn && node.propagateInlineTargetId == INVALID_LIR_ID) {
            node.propagateInlineTargetId = targetBlkId;
            node.isNonLocalReturn = false;
        }
        if (node.object) {
            bindInnerLambdaNonLocalExits(*node.object, targetBlkId);
        }
        if (node.indexExpr) {
            bindInnerLambdaNonLocalExits(*node.indexExpr, targetBlkId);
        }
        if (node.safeAction) {
            bindInnerLambdaNonLocalExits(*node.safeAction, targetBlkId);
        }
        if (node.fallbackExpr) {
            bindInnerLambdaNonLocalExits(*node.fallbackExpr, targetBlkId);
        }
        for (auto& a : node.enumPayloadArgs) {
            if (a) {
                bindInnerLambdaNonLocalExits(*a, targetBlkId);
            }
        }
        if (node.operand) {
            bindInnerLambdaNonLocalExits(*node.operand, targetBlkId);
        }
        if (node.lhs) {
            bindInnerLambdaNonLocalExits(*node.lhs, targetBlkId);
        }
        if (node.rhs) {
            bindInnerLambdaNonLocalExits(*node.rhs, targetBlkId);
        }
        for (auto& ca : node.callArgs) {
            if (ca.value) {
                bindInnerLambdaNonLocalExits(*ca.value, targetBlkId);
            }
        }
        if (node.arrayInitBody) {
            bindInnerLambdaNonLocalExits(*node.arrayInitBody, targetBlkId);
        }
        for (auto& e : node.arrayElems) {
            if (e) {
                bindInnerLambdaNonLocalExits(*e, targetBlkId);
            }
        }
        if (node.closureFunc && node.closureFunc->body) {
            bindInnerLambdaNonLocalExits(*node.closureFunc->body, targetBlkId);
        }
        for (auto& c : node.closureCaptureExprs) {
            if (c) {
                bindInnerLambdaNonLocalExits(*c, targetBlkId);
            }
        }
        if (node.cond) {
            bindInnerLambdaNonLocalExits(*node.cond, targetBlkId);
        }
        if (node.thenBranch) {
            bindInnerLambdaNonLocalExits(*node.thenBranch, targetBlkId);
        }
        if (node.elseBranch) {
            bindInnerLambdaNonLocalExits(*node.elseBranch, targetBlkId);
        }
        if (node.whenSubject) {
            bindInnerLambdaNonLocalExits(*node.whenSubject, targetBlkId);
        }
        for (auto& e : node.whenEntries) {
            for (auto& c : e.conditions) {
                if (c.expr) {
                    bindInnerLambdaNonLocalExits(*c.expr, targetBlkId);
                }
            }
            if (e.body) {
                bindInnerLambdaNonLocalExits(*e.body, targetBlkId);
            }
        }
        for (auto& s : node.stmts) {
            if (!s) {
                continue;
            }
            if (s->value) {
                bindInnerLambdaNonLocalExits(*s->value, targetBlkId);
            }
            if (s->cond) {
                bindInnerLambdaNonLocalExits(*s->cond, targetBlkId);
            }
            if (s->body) {
                bindInnerLambdaNonLocalExits(*s->body, targetBlkId);
            }
            if (s->iterable) {
                bindInnerLambdaNonLocalExits(*s->iterable, targetBlkId);
            }
            if (s->expr) {
                bindInnerLambdaNonLocalExits(*s->expr, targetBlkId);
            }
            // 注意：不递归进入 s->localFunc，因为局部函数拥有独立的非局部返回边界
        }
        if (node.tailExpr) {
            bindInnerLambdaNonLocalExits(*node.tailExpr, targetBlkId);
        }
        if (node.returnValue) {
            bindInnerLambdaNonLocalExits(*node.returnValue, targetBlkId);
        }
        for (auto& te : node.templateExprs) {
            if (te) {
                bindInnerLambdaNonLocalExits(*te, targetBlkId);
            }
        }
    }

    std::unique_ptr<HirStmt> cloneStmtImpl(const HirStmt& src, RemapCtx& ctx, bool doRemap) {
        auto out = std::make_unique<HirStmt>();
        out->kind = src.kind;
        out->loc = src.loc;
        out->varId = doRemap && (src.kind == HirStmt::Kind::VarDecl || src.kind == HirStmt::Kind::For) ? ctx.mapLocal(src.varId) : src.varId;
        out->isVal = src.isVal;
        out->isLateinit = src.isLateinit;
        out->varType = src.varType;
        out->varName = src.varName;
        if (src.value) {
            out->value = cloneExprImpl(*src.value, ctx, doRemap);
        }
        out->destructureItems = src.destructureItems;
        if (doRemap) {
            for (auto& d : out->destructureItems) {
                if (!d.isWildcard) {
                    d.varId = ctx.mapLocal(d.varId);
                }
            }
        }
        out->assignOp = src.assignOp;
        out->isIncrement = src.isIncrement;
        if (src.kind == HirStmt::Kind::Assign || src.kind == HirStmt::Kind::IncDec) {
            out->lvalue = cloneLValue(src.lvalue, ctx, doRemap);
        }
        out->operatorFuncId = src.operatorFuncId;
        out->operatorIsVirtual = src.operatorIsVirtual;
        out->operatorIfaceHash = src.operatorIfaceHash;
        out->operatorSlotIdx = src.operatorSlotIdx;
        out->loopId = (doRemap && (src.kind == HirStmt::Kind::While || src.kind == HirStmt::Kind::DoWhile || src.kind == HirStmt::Kind::For)) ? ctx.mapLoop(src.loopId) : src.loopId;
        if (src.cond) {
            out->cond = cloneExprImpl(*src.cond, ctx, doRemap);
        }
        if (src.body) {
            out->body = cloneExprImpl(*src.body, ctx, doRemap);
        }
        out->forIsDestructure = src.forIsDestructure;
        out->forElemType = src.forElemType;
        if (src.iterable) {
            out->iterable = cloneExprImpl(*src.iterable, ctx, doRemap);
        }
        out->forIsIndexedArray = src.forIsIndexedArray;
        out->forIsIndexedSlice = src.forIsIndexedSlice;
        out->forIsIndexedList = src.forIsIndexedList;
        out->forListSizeGetterFn = src.forListSizeGetterFn;
        out->forListGetFn = src.forListGetFn;
        out->forIsIterator = src.forIsIterator;
        out->forIterObjType = src.forIterObjType;
        out->forIteratorFn = src.forIteratorFn;
        out->forIteratorVirtual = src.forIteratorVirtual;
        out->forIteratorIfaceHash = src.forIteratorIfaceHash;
        out->forIteratorSlotIdx = src.forIteratorSlotIdx;
        out->forHasNextFn = src.forHasNextFn;
        out->forHasNextVirtual = src.forHasNextVirtual;
        out->forHasNextIfaceHash = src.forHasNextIfaceHash;
        out->forHasNextSlotIdx = src.forHasNextSlotIdx;
        out->forNextFn = src.forNextFn;
        out->forNextVirtual = src.forNextVirtual;
        out->forNextIfaceHash = src.forNextIfaceHash;
        out->forNextSlotIdx = src.forNextSlotIdx;
        out->forNextIsMutating = src.forNextIsMutating;
        if (src.localFunc) {
            out->localFunc = cloneFunction(*src.localFunc, ctx, doRemap);
        }
        if (src.expr) {
            out->expr = cloneExprImpl(*src.expr, ctx, doRemap);
        }
        return out;
    }

    // 展开内联 Lambda 调用：将 lambdaExpr（ClosureCreate）原地展开为一个 InlineBlock
    std::unique_ptr<HirExpr> inlineLambdaCall(const HirExpr& closureCreate, const std::vector<HirCallArgInit>& callArgs, TypeId callResultType, const SourceLoc& callLoc, RemapCtx& outerCtx) {
        const HirFunction& lamFn = *closureCreate.closureFunc;
        uint32_t blkId = outerCtx.nextInlineBlockId++;
        auto blk = std::make_unique<HirExpr>();
        blk->kind = HirExpr::Kind::InlineBlock;
        blk->loc = callLoc;
        blk->type = callResultType;
        blk->symbolId = blkId;

        RemapCtx lamCtx{outerCtx.nextLocalId, outerCtx.nextLoopId, outerCtx.nextInlineBlockId};
        lamCtx.targetInlineBlockId = blkId;
        lamCtx.isInliningLambda = true;
        lamCtx.lambdaCaptureExprs = &closureCreate.closureCaptureExprs;

        // 绑定 Lambda 实参（lamFn.params[0] 是 __env，用户参数从索引 1 开始）
        for (size_t ai = 0; ai < callArgs.size(); ++ai) {
            uint32_t lamParamId = callArgs[ai].paramIndex + 1u;
            if (lamParamId >= lamFn.params.size()) {
                continue;
            }
            TypeId pt = lamFn.params[lamParamId].type;
            uint32_t freshLocal = outerCtx.nextLocalId++;
            lamCtx.paramToLocal[lamParamId] = freshLocal;
            auto vd = std::make_unique<HirStmt>();
            vd->kind = HirStmt::Kind::VarDecl;
            vd->loc = callLoc;
            vd->varId = freshLocal;
            vd->isVal = true;
            vd->varType = pt;
            vd->varName = lamFn.params[lamParamId].name;
            vd->value = cloneExprImpl(*callArgs[ai].value, outerCtx, true);
            blk->stmts.push_back(std::move(vd));
        }

        if (lamFn.body) {
            blk->tailExpr = cloneExprImpl(*lamFn.body, lamCtx, true);
        }
        return blk;
    }

    std::unique_ptr<HirExpr> cloneExprImpl(const HirExpr& src, RemapCtx& ctx, bool doRemap) {
        // 1. 内联 Lambda 中读取闭包环境字段 -> 直接克隆外层捕获表达式，零闭包分配
        if (doRemap && ctx.isInliningLambda && ctx.lambdaCaptureExprs != nullptr && src.kind == HirExpr::Kind::ClassFieldAccess && src.object && src.object->kind == HirExpr::Kind::ParamRef && src.object->symbolId == 0u) {
            if (src.fieldIndex < ctx.lambdaCaptureExprs->size() && (*ctx.lambdaCaptureExprs)[src.fieldIndex]) {
                return clonePlainExpr(*(*ctx.lambdaCaptureExprs)[src.fieldIndex]);
            }
        }

        // 2. 在被内联函数体中调用了一个已被内联的 Lambda 参数 -> 直接展开该 Lambda！
        if (doRemap && src.kind == HirExpr::Kind::ClosureCall && src.object && src.object->kind == HirExpr::Kind::ParamRef) {
            auto lit = ctx.inlinedLambdaArgs.find(src.object->symbolId);
            if (lit != ctx.inlinedLambdaArgs.end() && lit->second != nullptr && lit->second->kind == HirExpr::Kind::ClosureCreate && lit->second->closureFunc) {
                return inlineLambdaCall(*lit->second, src.callArgs, src.type, src.loc, ctx);
            }
        }

        // 3. 参数引用 / 局部引用 / ThisRef 重映射（若该参数是被转发给内层 inline 函数或 crossinline 捕获的 Lambda，直接替换为原 ClosureCreate 克隆）
        if (doRemap && src.kind == HirExpr::Kind::ParamRef) {
            auto lit = ctx.inlinedLambdaArgs.find(src.symbolId);
            if (lit != ctx.inlinedLambdaArgs.end() && lit->second != nullptr) {
                return clonePlainExpr(*lit->second);
            }
            if (src.symbolId == 0u && ctx.keepThisAsHostThis) {
                auto tr = std::make_unique<HirExpr>();
                tr->kind = HirExpr::Kind::ThisRef;
                tr->loc = src.loc;
                tr->type = src.type;
                return tr;
            }
            auto pit = ctx.paramToLocal.find(src.symbolId);
            if (pit != ctx.paramToLocal.end()) {
                auto lr = std::make_unique<HirExpr>();
                lr->kind = HirExpr::Kind::LocalRef;
                lr->loc = src.loc;
                lr->type = src.type;
                lr->symbolId = pit->second;
                return lr;
            }
        }
        if (doRemap && src.kind == HirExpr::Kind::ThisRef) {
            if (ctx.keepThisAsHostThis) {
                auto tr = std::make_unique<HirExpr>();
                tr->kind = HirExpr::Kind::ThisRef;
                tr->loc = src.loc;
                tr->type = src.type;
                return tr;
            }
            auto pit = ctx.paramToLocal.find(0u);
            if (pit != ctx.paramToLocal.end()) {
                auto lr = std::make_unique<HirExpr>();
                lr->kind = HirExpr::Kind::LocalRef;
                lr->loc = src.loc;
                lr->type = src.type;
                lr->symbolId = pit->second;
                return lr;
            }
        }

        // 4. Return 重写：局部 return 转为 InlineReturn；非局部 return 原样保留为宿主函数的 Return
        if (doRemap && src.kind == HirExpr::Kind::Return && !src.isNonLocalReturn && ctx.targetInlineBlockId != INVALID_LIR_ID) {
            auto ir = std::make_unique<HirExpr>();
            ir->kind = HirExpr::Kind::InlineReturn;
            ir->loc = src.loc;
            ir->type = src.type;
            ir->symbolId = ctx.targetInlineBlockId;
            if (src.returnValue) {
                ir->returnValue = cloneExprImpl(*src.returnValue, ctx, doRemap);
            }
            return ir;
        }

        auto out = std::make_unique<HirExpr>();
        out->kind = src.kind;
        out->type = src.type;
        out->loc = src.loc;
        out->rawIntBits = src.rawIntBits;
        out->floatValue = src.floatValue;
        out->isFloat32 = src.isFloat32;
        out->boolValue = src.boolValue;
        out->charValue = src.charValue;
        out->stringValue = src.stringValue;
        out->templateParts = src.templateParts;
        for (const auto& te : src.templateExprs) {
            out->templateExprs.push_back(te ? cloneExprImpl(*te, ctx, doRemap) : nullptr);
        }

        out->symbolId = src.symbolId;
        if (doRemap) {
            if (src.kind == HirExpr::Kind::LocalRef) {
                out->symbolId = ctx.mapLocal(src.symbolId);
            } else if (src.kind == HirExpr::Kind::Break || src.kind == HirExpr::Kind::Continue) {
                out->symbolId = ctx.mapLoop(src.symbolId);
            } else if (src.kind == HirExpr::Kind::InlineBlock) {
                out->symbolId = ctx.allocInlineBlock(src.symbolId);
            } else if (src.kind == HirExpr::Kind::InlineReturn) {
                out->symbolId = ctx.lookupInlineBlock(src.symbolId);
            }
        }

        if (src.object) {
            out->object = cloneExprImpl(*src.object, ctx, doRemap);
        }
        if (src.indexExpr) {
            out->indexExpr = cloneExprImpl(*src.indexExpr, ctx, doRemap);
        }
        out->fieldIndex = src.fieldIndex;
        out->vcallIfaceHash = src.vcallIfaceHash;
        out->vcallSlotIdx = src.vcallSlotIdx;
        out->isVirtualProp = src.isVirtualProp;

        out->isNegatedCheck = src.isNegatedCheck;
        out->isSafeCast = src.isSafeCast;
        out->safeIsMutatingCall = src.safeIsMutatingCall;
        out->safeTempLocalId = (doRemap && (src.kind == HirExpr::Kind::SafeCall || src.kind == HirExpr::Kind::SafeMemberAccess)) ? ctx.mapLocal(src.safeTempLocalId) : src.safeTempLocalId;
        out->enumVariantIndex = src.enumVariantIndex;
        out->checkEnumVariantOrdinal = src.checkEnumVariantOrdinal;
        out->castTargetType = src.castTargetType;
        if (src.safeAction) {
            out->safeAction = cloneExprImpl(*src.safeAction, ctx, doRemap);
        }
        if (src.fallbackExpr) {
            out->fallbackExpr = cloneExprImpl(*src.fallbackExpr, ctx, doRemap);
        }
        for (const auto& a : src.enumPayloadArgs) {
            out->enumPayloadArgs.push_back(a ? cloneExprImpl(*a, ctx, doRemap) : nullptr);
        }
        out->lateinitPropName = src.lateinitPropName;

        out->unaryOp = src.unaryOp;
        if (src.operand) {
            out->operand = cloneExprImpl(*src.operand, ctx, doRemap);
        }
        out->binaryOp = src.binaryOp;
        if (src.lhs) {
            out->lhs = cloneExprImpl(*src.lhs, ctx, doRemap);
        }
        if (src.rhs) {
            out->rhs = cloneExprImpl(*src.rhs, ctx, doRemap);
        }

        for (const auto& ca : src.callArgs) {
            HirCallArgInit nca;
            nca.paramIndex = ca.paramIndex;
            nca.isDefault = ca.isDefault;
            nca.isMutPtr = ca.isMutPtr;
            if (ca.value) {
                nca.value = cloneExprImpl(*ca.value, ctx, doRemap);
            }
            if (ca.isMutPtr) {
                nca.mutPtrLValue = cloneLValue(ca.mutPtrLValue, ctx, doRemap);
            }
            out->callArgs.push_back(std::move(nca));
        }
        out->isMutatingCall = src.isMutatingCall;
        if (src.isMutatingCall) {
            out->mutatingLValue = cloneLValue(src.mutatingLValue, ctx, doRemap);
        }

        out->arrayIdxLocalId = (doRemap && src.kind == HirExpr::Kind::ArrayInitLambda) ? ctx.mapLocal(src.arrayIdxLocalId) : src.arrayIdxLocalId;
        if (src.arrayInitBody) {
            out->arrayInitBody = cloneExprImpl(*src.arrayInitBody, ctx, doRemap);
        }
        for (const auto& e : src.arrayElems) {
            out->arrayElems.push_back(e ? cloneExprImpl(*e, ctx, doRemap) : nullptr);
        }

        if (src.closureFunc) {
            out->closureFunc = cloneFunction(*src.closureFunc, ctx, doRemap);
        }
        out->closureEnvType = src.closureEnvType;
        for (const auto& c : src.closureCaptureExprs) {
            out->closureCaptureExprs.push_back(c ? cloneExprImpl(*c, ctx, doRemap) : nullptr);
        }

        if (src.cond) {
            out->cond = cloneExprImpl(*src.cond, ctx, doRemap);
        }
        if (src.thenBranch) {
            out->thenBranch = cloneExprImpl(*src.thenBranch, ctx, doRemap);
        }
        if (src.elseBranch) {
            out->elseBranch = cloneExprImpl(*src.elseBranch, ctx, doRemap);
        }

        out->hasWhenSubject = src.hasWhenSubject;
        out->hasWhenSubjectVal = src.hasWhenSubjectVal;
        out->whenSubjectLocalId = (doRemap && src.hasWhenSubject) ? ctx.mapLocal(src.whenSubjectLocalId) : src.whenSubjectLocalId;
        if (src.whenSubject) {
            out->whenSubject = cloneExprImpl(*src.whenSubject, ctx, doRemap);
        }
        for (const auto& e : src.whenEntries) {
            HirWhenEntry ne;
            ne.loc = e.loc;
            ne.isElse = e.isElse;
            for (const auto& c : e.conditions) {
                HirWhenCondition nc;
                nc.kind = c.kind;
                nc.loc = c.loc;
                nc.targetType = c.targetType;
                nc.enumVariantOrdinal = c.enumVariantOrdinal;
                if (c.expr) {
                    nc.expr = cloneExprImpl(*c.expr, ctx, doRemap);
                }
                ne.conditions.push_back(std::move(nc));
            }
            if (e.body) {
                ne.body = cloneExprImpl(*e.body, ctx, doRemap);
            }
            out->whenEntries.push_back(std::move(ne));
        }

        for (const auto& s : src.stmts) {
            out->stmts.push_back(s ? cloneStmtImpl(*s, ctx, doRemap) : nullptr);
        }
        if (src.tailExpr) {
            out->tailExpr = cloneExprImpl(*src.tailExpr, ctx, doRemap);
        }

        out->isNonLocalReturn = src.isNonLocalReturn;
        out->propagateInlineTargetId = src.propagateInlineTargetId;
        if (doRemap && out->propagateInlineTargetId != INVALID_LIR_ID) {
            out->propagateInlineTargetId = ctx.lookupInlineBlock(out->propagateInlineTargetId);
        }
        if (doRemap && src.kind == HirExpr::Kind::Propagate && !src.isNonLocalReturn && ctx.targetInlineBlockId != INVALID_LIR_ID && out->propagateInlineTargetId == INVALID_LIR_ID) {
            out->propagateInlineTargetId = ctx.targetInlineBlockId;
        }
        if (src.returnValue) {
            out->returnValue = cloneExprImpl(*src.returnValue, ctx, doRemap);
        }
        return out;
    }

    std::unique_ptr<HirExpr> buildLValueReadExpr(const HirLValue& lv) {
        std::unique_ptr<HirExpr> cur;
        switch (lv.rootKind) {
        case HirLValue::RootKind::Local: {
            cur = std::make_unique<HirExpr>();
            cur->kind = HirExpr::Kind::LocalRef;
            cur->loc = lv.loc;
            cur->symbolId = lv.rootId;
            cur->type = lv.rootType;
            break;
        }
        case HirLValue::RootKind::This: {
            cur = std::make_unique<HirExpr>();
            cur->kind = HirExpr::Kind::ThisRef;
            cur->loc = lv.loc;
            cur->type = lv.rootType;
            break;
        }
        case HirLValue::RootKind::Global: {
            cur = std::make_unique<HirExpr>();
            cur->kind = HirExpr::Kind::GlobalRef;
            cur->loc = lv.loc;
            cur->symbolId = lv.rootId;
            cur->type = lv.rootType;
            break;
        }
        case HirLValue::RootKind::DelegatedGlobal: {
            cur = std::make_unique<HirExpr>();
            cur->kind = HirExpr::Kind::Call;
            cur->loc = lv.loc;
            cur->symbolId = lv.delegateGetFuncId;
            cur->type = lv.rootType;
            break;
        }
        case HirLValue::RootKind::DelegatedLocal: {
            cur = std::make_unique<HirExpr>();
            cur->kind = HirExpr::Kind::Call;
            cur->loc = lv.loc;
            cur->symbolId = lv.delegateGetFuncId;
            cur->type = lv.rootType;
            std::unique_ptr<HirExpr> delObj;
            if (lv.rootExpr) {
                delObj = clonePlainExpr(*lv.rootExpr);
            } else {
                delObj = std::make_unique<HirExpr>();
                delObj->kind = HirExpr::Kind::LocalRef;
                delObj->loc = lv.loc;
                delObj->symbolId = lv.rootId;
                delObj->type = (lv.delegateGetFuncId < m_mod.functions.size() && !m_mod.functions[lv.delegateGetFuncId].params.empty()) ? m_mod.functions[lv.delegateGetFuncId].params[0].type : lv.rootType;
            }
            cur->callArgs.push_back(HirCallArgInit{0u, std::move(delObj)});
            break;
        }
        case HirLValue::RootKind::Expr:
            cur = lv.rootExpr ? clonePlainExpr(*lv.rootExpr) : nullptr;
            break;
        }
        for (const auto& st : lv.steps) {
            if (!cur) {
                break;
            }
            auto next = std::make_unique<HirExpr>();
            next->loc = st.loc;
            next->type = st.resultType;
            switch (st.kind) {
            case HirLValueStep::Kind::Field:
                next->kind = HirExpr::Kind::FieldAccess;
                next->object = std::move(cur);
                next->fieldIndex = st.fieldIndex;
                break;
            case HirLValueStep::Kind::ClassField:
                next->kind = HirExpr::Kind::ClassFieldAccess;
                next->object = std::move(cur);
                next->fieldIndex = st.fieldIndex;
                break;
            case HirLValueStep::Kind::PropAccessor:
                next->kind = HirExpr::Kind::PropGetCall;
                next->object = std::move(cur);
                next->isVirtualProp = st.isVirtual;
                next->vcallIfaceHash = st.vcallIfaceHash;
                next->vcallSlotIdx = st.getterSlotIdx;
                next->symbolId = st.getterFuncId;
                break;
            case HirLValueStep::Kind::Index:
                next->kind = HirExpr::Kind::IndexAccess;
                next->object = std::move(cur);
                next->indexExpr = st.indexExpr ? clonePlainExpr(*st.indexExpr) : nullptr;
                break;
            case HirLValueStep::Kind::RawArrayIndex:
                next->kind = HirExpr::Kind::RawArrayGet;
                next->object = std::move(cur);
                next->indexExpr = st.indexExpr ? clonePlainExpr(*st.indexExpr) : nullptr;
                break;
            case HirLValueStep::Kind::OperatorIndex:
                next->kind = st.isVirtual ? HirExpr::Kind::VirtualCall : HirExpr::Kind::MethodCall;
                next->object = std::move(cur);
                next->vcallIfaceHash = st.vcallIfaceHash;
                next->vcallSlotIdx = st.getterSlotIdx;
                next->symbolId = st.getterFuncId;
                for (size_t i = 0; i < st.indexArgs.size(); ++i) {
                    uint32_t pIdx = static_cast<uint32_t>((st.isVirtual ? 0u : 1u) + i);
                    next->callArgs.push_back(HirCallArgInit{pIdx, clonePlainExpr(*st.indexArgs[i])});
                }
                break;
            }
            cur = std::move(next);
        }
        return cur;
    }

    std::unique_ptr<HirExpr> inlineFunctionCall(const HirExpr& callExpr, uint32_t& hostNextLocal) {
        const HirFunction& callee = m_mod.functions[callExpr.symbolId];
        const HirExpr* tmplBody = (callExpr.symbolId < m_origInlineBodies.size() && m_origInlineBodies[callExpr.symbolId]) ? m_origInlineBodies[callExpr.symbolId].get() : callee.body.get();
        uint32_t blkId = m_nextInlineBlockId++;
        auto blk = std::make_unique<HirExpr>();
        blk->kind = HirExpr::Kind::InlineBlock;
        blk->loc = callExpr.loc;
        blk->type = callExpr.type;
        blk->symbolId = blkId;

        RemapCtx ctx{hostNextLocal, m_nextLoopId, m_nextInlineBlockId};
        ctx.targetInlineBlockId = blkId;

        // 1. 绑定接收者（含 mutating inline 值类型原地别名或单次求值 + defer 写回）
        if (callExpr.isMutatingCall && !callee.params.empty()) {
            const auto& mlv = callExpr.mutatingLValue;
            bool isNullableValLeaf = m_mod.types.isNullableValue(mlv.steps.empty() ? mlv.rootType : mlv.steps.back().resultType);
            if (mlv.steps.empty() && mlv.rootKind == HirLValue::RootKind::Local && !isNullableValLeaf) {
                ctx.paramToLocal[0u] = mlv.rootId;
            } else if (mlv.steps.empty() && mlv.rootKind == HirLValue::RootKind::This && !isNullableValLeaf) {
                ctx.keepThisAsHostThis = true;
            } else {
                // 单次固定左值中的根表达式与下标表达式，再用 defer 保证任意返回路径都写回修改后的副本
                uint32_t dummyLo = 0;
                uint32_t dummyInl = 0;
                RemapCtx nop{hostNextLocal, dummyLo, dummyInl};
                HirLValue pinnedLv = cloneLValue(mlv, nop, false);
                auto pinExprToLocal = [&](std::unique_ptr<HirExpr>& e) {
                    if (!e) {
                        return;
                    }
                    TypeId et = e->type;
                    uint32_t tmpId = hostNextLocal++;
                    auto vd = std::make_unique<HirStmt>();
                    vd->kind = HirStmt::Kind::VarDecl;
                    vd->loc = e->loc;
                    vd->varId = tmpId;
                    vd->isVal = true;
                    vd->varType = et;
                    vd->varName = "$inl_pin";
                    vd->value = std::move(e);
                    blk->stmts.push_back(std::move(vd));
                    auto ref = std::make_unique<HirExpr>();
                    ref->kind = HirExpr::Kind::LocalRef;
                    ref->loc = callExpr.loc;
                    ref->symbolId = tmpId;
                    ref->type = et;
                    e = std::move(ref);
                };
                if (pinnedLv.rootKind == HirLValue::RootKind::Expr || pinnedLv.rootExpr) {
                    pinExprToLocal(pinnedLv.rootExpr);
                }
                for (auto& st : pinnedLv.steps) {
                    pinExprToLocal(st.indexExpr);
                    for (auto& ia : st.indexArgs) {
                        pinExprToLocal(ia);
                    }
                }
                TypeId recvType = callee.params[0].type;
                uint32_t recvLocal = hostNextLocal++;
                ctx.paramToLocal[0u] = recvLocal;
                auto initRead = buildLValueReadExpr(pinnedLv);
                if (isNullableValLeaf && initRead) {
                    auto unwr = std::make_unique<HirExpr>();
                    unwr->kind = HirExpr::Kind::NullableUnwrap;
                    unwr->loc = callExpr.loc;
                    unwr->type = recvType;
                    unwr->object = std::move(initRead);
                    initRead = std::move(unwr);
                }
                auto vd = std::make_unique<HirStmt>();
                vd->kind = HirStmt::Kind::VarDecl;
                vd->loc = callExpr.loc;
                vd->varId = recvLocal;
                vd->isVal = false;
                vd->varType = recvType;
                vd->varName = callee.params[0].name;
                vd->value = std::move(initRead);
                blk->stmts.push_back(std::move(vd));

                TypeId leafType = pinnedLv.steps.empty() ? pinnedLv.rootType : pinnedLv.steps.back().resultType;
                std::unique_ptr<HirExpr> wbVal = std::make_unique<HirExpr>();
                wbVal->kind = HirExpr::Kind::LocalRef;
                wbVal->loc = callExpr.loc;
                wbVal->symbolId = recvLocal;
                wbVal->type = recvType;
                if (isNullableValLeaf) {
                    auto wr = std::make_unique<HirExpr>();
                    wr->kind = HirExpr::Kind::NullableWrap;
                    wr->loc = callExpr.loc;
                    wr->type = leafType;
                    wr->object = std::move(wbVal);
                    wbVal = std::move(wr);
                }
                auto wbAssign = std::make_unique<HirStmt>();
                wbAssign->kind = HirStmt::Kind::Assign;
                wbAssign->loc = callExpr.loc;
                wbAssign->assignOp = AssignOp::Assign;
                wbAssign->varType = leafType;
                wbAssign->lvalue = std::move(pinnedLv);
                wbAssign->value = std::move(wbVal);
                auto deferBlk = std::make_unique<HirExpr>();
                deferBlk->kind = HirExpr::Kind::Block;
                deferBlk->loc = callExpr.loc;
                deferBlk->type = m_mod.types.unitType();
                deferBlk->stmts.push_back(std::move(wbAssign));
                auto deferStmt = std::make_unique<HirStmt>();
                deferStmt->kind = HirStmt::Kind::Defer;
                deferStmt->loc = callExpr.loc;
                deferStmt->body = std::move(deferBlk);
                blk->stmts.push_back(std::move(deferStmt));
            }
        } else if (callExpr.kind == HirExpr::Kind::MethodCall && callExpr.object && !callee.params.empty()) {
            uint32_t recvLocal = hostNextLocal++;
            ctx.paramToLocal[0u] = recvLocal;
            auto vd = std::make_unique<HirStmt>();
            vd->kind = HirStmt::Kind::VarDecl;
            vd->loc = callExpr.loc;
            vd->varId = recvLocal;
            vd->isVal = true;
            vd->varType = callee.params[0].type;
            vd->varName = callee.params[0].name;
            vd->value = clonePlainExpr(*callExpr.object);
            blk->stmts.push_back(std::move(vd));
        }

        // 2. 按调用点求值顺序绑定各实参（非 noinline 的 Lambda 字面量不生成闭包，登记供原地展开）
        for (const auto& ca : callExpr.callArgs) {
            if (ca.paramIndex >= callee.params.size() || !ca.value) {
                continue;
            }
            bool isNo = (ca.paramIndex < callee.paramIsNoinline.size()) && callee.paramIsNoinline[ca.paramIndex];
            TypeId pt = callee.params[ca.paramIndex].type;
            bool isFuncParam = m_mod.types.isValid(pt) && m_mod.types.get(m_mod.types.unwrapNullable(pt)).kind == TypeKind::Function;
            if (!isNo && isFuncParam && ca.value->kind == HirExpr::Kind::ClosureCreate && ca.value->closureFunc) {
                ctx.inlinedLambdaArgs[ca.paramIndex] = ca.value.get();
                continue;
            }
            uint32_t argLocal = hostNextLocal++;
            ctx.paramToLocal[ca.paramIndex] = argLocal;
            auto vd = std::make_unique<HirStmt>();
            vd->kind = HirStmt::Kind::VarDecl;
            vd->loc = ca.value->loc;
            vd->varId = argLocal;
            vd->isVal = true;
            vd->varType = pt;
            vd->varName = callee.params[ca.paramIndex].name;
            vd->value = clonePlainExpr(*ca.value);
            blk->stmts.push_back(std::move(vd));
        }

        // 3. 克隆被调函数原始模板体
        if (tmplBody) {
            blk->tailExpr = cloneExprImpl(*tmplBody, ctx, true);
        }
        return blk;
    }

    void expandLValue(HirLValue& lv, uint32_t& hostNextLocal, int depth) {
        if (lv.rootExpr) {
            expandExprInPlace(lv.rootExpr, hostNextLocal, depth);
        }
        for (auto& s : lv.steps) {
            if (s.indexExpr) {
                expandExprInPlace(s.indexExpr, hostNextLocal, depth);
            }
            for (auto& ia : s.indexArgs) {
                if (ia) {
                    expandExprInPlace(ia, hostNextLocal, depth);
                }
            }
        }
    }

    void expandStmtInPlace(std::unique_ptr<HirStmt>& stmt, uint32_t& hostNextLocal, int depth) {
        if (!stmt) {
            return;
        }
        if (stmt->value) {
            expandExprInPlace(stmt->value, hostNextLocal, depth);
        }
        if (stmt->kind == HirStmt::Kind::Assign || stmt->kind == HirStmt::Kind::IncDec) {
            expandLValue(stmt->lvalue, hostNextLocal, depth);
        }
        if (stmt->cond) {
            expandExprInPlace(stmt->cond, hostNextLocal, depth);
        }
        if (stmt->body) {
            expandExprInPlace(stmt->body, hostNextLocal, depth);
        }
        if (stmt->iterable) {
            expandExprInPlace(stmt->iterable, hostNextLocal, depth);
        }
        if (stmt->localFunc && stmt->localFunc->body) {
            uint32_t lfNext = std::max(stmt->localFunc->localCount, static_cast<uint32_t>(stmt->localFunc->params.size()));
            expandExprInPlace(stmt->localFunc->body, lfNext, depth);
            stmt->localFunc->localCount = lfNext;
        }
        if (stmt->expr) {
            expandExprInPlace(stmt->expr, hostNextLocal, depth);
        }
    }

    void expandExprInPlace(std::unique_ptr<HirExpr>& expr, uint32_t& hostNextLocal, int depth) {
        if (!expr || depth > 64) {
            return;
        }
        // 先自底向上展开子表达式
        if (expr->object) {
            expandExprInPlace(expr->object, hostNextLocal, depth);
        }
        if (expr->indexExpr) {
            expandExprInPlace(expr->indexExpr, hostNextLocal, depth);
        }
        if (expr->safeAction) {
            expandExprInPlace(expr->safeAction, hostNextLocal, depth);
        }
        if (expr->fallbackExpr) {
            expandExprInPlace(expr->fallbackExpr, hostNextLocal, depth);
        }
        for (auto& a : expr->enumPayloadArgs) {
            expandExprInPlace(a, hostNextLocal, depth);
        }
        if (expr->operand) {
            expandExprInPlace(expr->operand, hostNextLocal, depth);
        }
        if (expr->lhs) {
            expandExprInPlace(expr->lhs, hostNextLocal, depth);
        }
        if (expr->rhs) {
            expandExprInPlace(expr->rhs, hostNextLocal, depth);
        }
        for (auto& ca : expr->callArgs) {
            if (ca.value) {
                expandExprInPlace(ca.value, hostNextLocal, depth);
            }
            if (ca.isMutPtr) {
                expandLValue(ca.mutPtrLValue, hostNextLocal, depth);
            }
        }
        if (expr->isMutatingCall) {
            expandLValue(expr->mutatingLValue, hostNextLocal, depth);
        }
        if (expr->arrayInitBody) {
            expandExprInPlace(expr->arrayInitBody, hostNextLocal, depth);
        }
        for (auto& e : expr->arrayElems) {
            expandExprInPlace(e, hostNextLocal, depth);
        }
        if (expr->closureFunc && expr->closureFunc->body) {
            uint32_t cNext = std::max(expr->closureFunc->localCount, static_cast<uint32_t>(expr->closureFunc->params.size()));
            expandExprInPlace(expr->closureFunc->body, cNext, depth);
            expr->closureFunc->localCount = cNext;
        }
        for (auto& c : expr->closureCaptureExprs) {
            expandExprInPlace(c, hostNextLocal, depth);
        }
        if (expr->cond) {
            expandExprInPlace(expr->cond, hostNextLocal, depth);
        }
        if (expr->thenBranch) {
            expandExprInPlace(expr->thenBranch, hostNextLocal, depth);
        }
        if (expr->elseBranch) {
            expandExprInPlace(expr->elseBranch, hostNextLocal, depth);
        }
        if (expr->whenSubject) {
            expandExprInPlace(expr->whenSubject, hostNextLocal, depth);
        }
        for (auto& e : expr->whenEntries) {
            for (auto& c : e.conditions) {
                if (c.expr) {
                    expandExprInPlace(c.expr, hostNextLocal, depth);
                }
            }
            if (e.body) {
                expandExprInPlace(e.body, hostNextLocal, depth);
            }
        }
        for (auto& s : expr->stmts) {
            expandStmtInPlace(s, hostNextLocal, depth);
        }
        if (expr->tailExpr) {
            expandExprInPlace(expr->tailExpr, hostNextLocal, depth);
        }
        if (expr->returnValue) {
            expandExprInPlace(expr->returnValue, hostNextLocal, depth);
        }
        for (auto& te : expr->templateExprs) {
            expandExprInPlace(te, hostNextLocal, depth);
        }

        // 若当前节点是对 inline 函数的调用，原地展开并递归展开结果内部可能引入的新 inline 调用
        if ((expr->kind == HirExpr::Kind::Call || expr->kind == HirExpr::Kind::MethodCall) && expr->symbolId < m_mod.functions.size() && m_mod.functions[expr->symbolId].isInline) {
            expr = inlineFunctionCall(*expr, hostNextLocal);
            expandExprInPlace(expr, hostNextLocal, depth + 1);
        }
    }

    HirModule& m_mod;
    DiagnosticEngine& m_diag;
    std::vector<std::unique_ptr<HirExpr>> m_origInlineBodies;
    uint32_t m_nextLoopId = 100000u;
    uint32_t m_nextInlineBlockId = 1u;
};

} // namespace

void inlineHirModule(HirModule& mod, DiagnosticEngine& diag) {
    HirInliner inliner(mod, diag);
    inliner.run();
}

} // namespace yk
