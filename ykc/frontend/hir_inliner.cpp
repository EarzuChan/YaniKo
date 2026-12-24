#include "frontend/hir_visit.hpp"
#include "frontend/hir_inliner.hpp"

#include <algorithm>
#include <array>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace yk {
namespace {

// 把被调声明的形参键 #tp:O<i> / #tp:F<i>（可带 !、~、?、?~ 后缀）改写为调用点实参的键；内层声明的形参（带 @ 层级）与缺少来源的形参在调用方没有身份，按未证处理
std::string rebaseLogicalKey(const std::string& key, const HirInlineOrigin& origin) {
    static constexpr std::string_view PREFIX = "#tp:";
    std::string out;
    size_t pos = 0;
    for (size_t hit = key.find(PREFIX); hit != std::string::npos; hit = key.find(PREFIX, pos)) {
        out.append(key, pos, hit - pos);
        const auto& args = key[hit + PREFIX.size()] == 'O' ? origin.ownerArgs : origin.funcArgs;
        pos = hit + PREFIX.size() + 1u;
        size_t index = 0;
        for (; pos < key.size() && key[pos] >= '0' && key[pos] <= '9'; ++pos) {
            index = index * 10u + static_cast<size_t>(key[pos] - '0');
        }
        const bool isInner = pos < key.size() && key[pos] == '@';
        if (isInner) {
            pos = key.find_first_not_of("0123456789", pos + 1u);
            pos = pos == std::string::npos ? key.size() : pos;
        }
        if (isInner || index >= args.size()) {
            out += "#unknown";
            continue;
        }
        const std::string_view rest = std::string_view(key).substr(pos);
        const auto& arg = args[index];
        const std::array<std::pair<std::string_view, const std::string*>, 5> forms = {{{"!", &arg.nonNull}, {"~", &arg.nullChecked}, {"?~", &arg.nullableChecked}, {"?", &arg.nullable}, {"", &arg.raw}}};
        const auto& form = *std::ranges::find_if(forms, [&](const auto& f) { return rest.starts_with(f.first); });
        out += *form.second;
        pos += form.first.size();
    }
    return out.append(key, pos, std::string::npos);
}

class HirCloner {
protected:
    uint32_t m_nextLoopId = 100000u;
    uint32_t m_nextInlineBlockId = 1u;
    struct RemapCtx {
        uint32_t& nextLocalId;
        uint32_t& nextLoopId;
        uint32_t& nextInlineBlockId;
        uint32_t targetInlineBlockId = INVALID_LIR_ID;
        bool isInliningLambda = false;
        bool keepThisAsHostThis = false;
        bool* hostUnprovenBody = nullptr;
        const std::vector<std::unique_ptr<HirExpr>>* lambdaCaptureExprs = nullptr;
        // 非空表示所克隆的内容出自被内联函数的声明环境；调用方传入的 Lambda 与实参已属于调用方，不得再次改写
        const HirInlineOrigin* keyOrigin = nullptr;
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

public:
    std::unique_ptr<HirExpr> clonePlainExpr(const HirExpr& src) {
        uint32_t dummyLocal = 0;
        uint32_t dummyLoop = 0;
        uint32_t dummyInl = 0;
        RemapCtx noop{dummyLocal, dummyLoop, dummyInl};
        return cloneExprImpl(src, noop, false);
    }

protected:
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
                // 形参作为字段写入的根时也使用 Local，须复用绑定实参时分配的槽
                auto param = ctx.paramToLocal.find(out.rootId);
                out.rootId = param != ctx.paramToLocal.end() ? param->second : ctx.mapLocal(out.rootId);
            } else if (out.rootKind == HirLValue::RootKind::This) {
                auto pit = ctx.paramToLocal.find(0u);
                if (pit != ctx.paramToLocal.end()) {
                    out.rootKind = HirLValue::RootKind::Local;
                    out.rootId = pit->second;
                }
            }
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
            ns.setterResultType = s.setterResultType;
            ns.indexArgs.resize(s.indexArgs.size());
            out.steps.push_back(std::move(ns));
        }
        cloneChildren(src, out, ctx, doRemap);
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
        out->templateId = src.templateId;
        out->instanceRevision = src.instanceRevision;
        out->declarationModule = src.declarationModule;
        out->privateDependency = src.privateDependency;
        out->canonicalArguments = src.canonicalArguments;
        out->runtimeTypeRequired = src.runtimeTypeRequired;
        out->witnessSlots = src.witnessSlots;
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
        out->isFieldAccessor = src.isFieldAccessor;
        out->isFunctionReference = src.isFunctionReference;
        out->isTestEntry = src.isTestEntry;
        out->isExported = src.isExported;
        out->isImported = src.isImported;
        out->hasUnprovenBodyRelation = src.hasUnprovenBodyRelation;
        out->bodyRequirementHash = src.bodyRequirementHash;
        out->ownerNamespace = src.ownerNamespace;
        out->exportSymbolKey = src.exportSymbolKey;
        out->importModule = src.importModule;
        out->sigHash = src.sigHash;
        out->ownerStructType = src.ownerStructType;
        out->captures = src.captures;
        out->captureIdentities = src.captureIdentities;
        out->logicalParamKeys = src.logicalParamKeys;
        out->logicalReturnKey = src.logicalReturnKey;
        out->logicalClosureTypeSigKey = src.logicalClosureTypeSigKey;
        if (outerCtx.keyOrigin != nullptr) {
            auto rebase = [&](std::string& key) { key = rebaseLogicalKey(key, *outerCtx.keyOrigin); };
            for (auto& cid : out->captureIdentities) {
                rebase(cid.logicalSemanticTypeKey);
                rebase(cid.logicalStorageTypeKey);
            }
            std::ranges::for_each(out->logicalParamKeys, rebase);
            rebase(out->logicalReturnKey);
            rebase(out->logicalClosureTypeSigKey);
        }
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
            noop.keyOrigin = outerCtx.keyOrigin;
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

    void bindExit(HirExpr& node, uint32_t targetBlkId) {
        if (node.kind == HirExpr::Kind::Return && node.isNonLocalReturn) {
            node.kind = HirExpr::Kind::InlineReturn;
            node.symbolId = targetBlkId;
            node.isNonLocalReturn = false;
        } else if (node.kind == HirExpr::Kind::Propagate && node.isNonLocalReturn && node.propagateInlineTargetId == INVALID_LIR_ID) {
            node.propagateInlineTargetId = targetBlkId;
            node.isNonLocalReturn = false;
        }
    }

    void bindInnerLambdaNonLocalExits(HirExpr& node, uint32_t id) {
        transformHir(
            node, [](auto&) {},
            [&]<class N>(N& n) {
                if constexpr (std::is_same_v<N, HirFunction>)
                    return n.isClosureEntry;
                if constexpr (std::is_same_v<N, HirExpr>)
                    bindExit(n, id);
                return true;
            });
    }

    template <class N> void cloneChildren(const N& src, N& out, RemapCtx& ctx, bool remap) {
        hirChildren(
            src,
            [&]<class T>(const T& from, T& to) {
                if constexpr (std::is_same_v<T, HirLValue>)
                    to = cloneLValue(from, ctx, remap);
                else if (from) {
                    if constexpr (std::is_same_v<T, std::unique_ptr<HirExpr>>)
                        to = cloneExprImpl(*from, ctx, remap);
                    else if constexpr (std::is_same_v<T, std::unique_ptr<HirStmt>>)
                        to = cloneStmtImpl(*from, ctx, remap);
                    else
                        to = cloneFunction(*from, ctx, remap);
                }
            },
            out);
    }

    std::unique_ptr<HirStmt> cloneStmtImpl(const HirStmt& src, RemapCtx& ctx, bool doRemap) {
        auto out = std::make_unique<HirStmt>();
        out->kind = src.kind;
        out->loc = src.loc;
        out->varId = doRemap && (src.kind == HirStmt::Kind::VarDecl || src.kind == HirStmt::Kind::For) ? ctx.mapLocal(src.varId) : src.varId;
        out->isVal = src.isVal;
        out->isLateinit = src.isLateinit;
        out->isCtorSelf = src.isCtorSelf;
        out->varType = src.varType;
        out->varName = src.varName;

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
        out->operatorFuncId = src.operatorFuncId;
        out->operatorIsVirtual = src.operatorIsVirtual;
        out->operatorIfaceHash = src.operatorIfaceHash;
        out->operatorSlotIdx = src.operatorSlotIdx;
        out->loopId = (doRemap && (src.kind == HirStmt::Kind::While || src.kind == HirStmt::Kind::DoWhile || src.kind == HirStmt::Kind::For)) ? ctx.mapLoop(src.loopId) : src.loopId;

        out->forIsDestructure = src.forIsDestructure;
        out->forElemType = src.forElemType;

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
        cloneChildren(src, *out, ctx, doRemap);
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
        lamCtx.hostUnprovenBody = outerCtx.hostUnprovenBody;
        lamCtx.lambdaCaptureExprs = &closureCreate.closureCaptureExprs;
        if (lamFn.hasUnprovenBodyRelation && outerCtx.hostUnprovenBody != nullptr) {
            *outerCtx.hostUnprovenBody = true;
        }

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
        out->templateExprs.resize(src.templateExprs.size());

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
        out->witnessTypeParamIndex = src.witnessTypeParamIndex;
        out->witnessSiteNullable = src.witnessSiteNullable;

        out->enumPayloadArgs.resize(src.enumPayloadArgs.size());
        out->lateinitPropName = src.lateinitPropName;

        out->unaryOp = src.unaryOp;

        out->binaryOp = src.binaryOp;

        for (const auto& ca : src.callArgs) {
            HirCallArgInit nca;
            nca.paramIndex = ca.paramIndex;
            nca.defaultSlot = ca.defaultSlot;
            nca.isMutPtr = ca.isMutPtr;
            out->callArgs.push_back(std::move(nca));
        }
        out->genericCall = src.genericCall;
        out->inlineOrigin = src.inlineOrigin;
        if (src.inlineOrigin && ctx.keyOrigin != nullptr) {
            auto rebased = std::make_shared<HirInlineOrigin>(*src.inlineOrigin);
            for (auto* args : {&rebased->ownerArgs, &rebased->funcArgs}) {
                for (auto& arg : *args) {
                    for (std::string* form : {&arg.raw, &arg.nonNull, &arg.nullChecked, &arg.nullable, &arg.nullableChecked}) {
                        *form = rebaseLogicalKey(*form, *ctx.keyOrigin);
                    }
                }
            }
            out->inlineOrigin = std::move(rebased);
        }
        out->isMutatingCall = src.isMutatingCall;
        out->arrayIdxLocalId = (doRemap && src.kind == HirExpr::Kind::ArrayInitLambda) ? ctx.mapLocal(src.arrayIdxLocalId) : src.arrayIdxLocalId;

        out->arrayElems.resize(src.arrayElems.size());

        out->closureEnvType = src.closureEnvType;
        out->closureCaptureExprs.resize(src.closureCaptureExprs.size());

        out->hasWhenSubject = src.hasWhenSubject;
        out->hasWhenSubjectVal = src.hasWhenSubjectVal;
        out->whenSubjectLocalId = (doRemap && src.hasWhenSubject) ? ctx.mapLocal(src.whenSubjectLocalId) : src.whenSubjectLocalId;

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
                nc.witnessTypeParamIndex = c.witnessTypeParamIndex;
                nc.witnessSiteNullable = c.witnessSiteNullable;
                ne.conditions.push_back(std::move(nc));
            }
            out->whenEntries.push_back(std::move(ne));
        }

        out->isNonLocalReturn = src.isNonLocalReturn;
        out->propagateInlineTargetId = src.propagateInlineTargetId;
        out->stmts.resize(src.stmts.size());
        cloneChildren(src, *out, ctx, doRemap);
        if (doRemap && out->propagateInlineTargetId != INVALID_LIR_ID) {
            out->propagateInlineTargetId = ctx.lookupInlineBlock(out->propagateInlineTargetId);
        }
        if (doRemap && src.kind == HirExpr::Kind::Propagate && !src.isNonLocalReturn && ctx.targetInlineBlockId != INVALID_LIR_ID && out->propagateInlineTargetId == INVALID_LIR_ID) {
            out->propagateInlineTargetId = ctx.targetInlineBlockId;
        }

        return out;
    }
};

class HirInliner : private HirCloner {
public:
    HirInliner(HirModule& mod, DiagnosticEngine& diag) : m_mod(mod), m_diag(diag) {}

    void run() {
        // 1. 扫描模块内最大 loopId，避免内联副本与宿主循环标签冲突
        walkHir(m_mod, [&]<class N>(const N& node) {
            if constexpr (std::is_same_v<N, HirStmt>) {
                if (node.loopId >= m_nextLoopId)
                    m_nextLoopId = node.loopId + 1;
            }
            return true;
        });

        // 2. 检测直接或间接 inline 递归
        if (!checkNoInlineRecursion()) {
            return;
        }

        // 3. 先快照所有 inline 函数的原始未展开模板体，避免预展开丢失转发给内层 inline 的 Lambda 实参或冲掉内层非局部返回边界

        for (size_t i = 0; i < m_mod.functions.size(); ++i) {
            if (m_mod.functions[i].isInline && m_mod.functions[i].body) {
                auto& f = m_mod.functions[i];
                if (!f.unexpandedBody)
                    f.unexpandedBody = clonePlainExpr(*f.body);
            }
        }

        // 4. 展开所有函数（以及全局变量初始化）体内的内联调用
        for (size_t i = 0; i < m_mod.functions.size(); ++i) {
            auto& fn = m_mod.functions[i];
            if (!fn.body) {
                continue;
            }
            uint32_t nextLocal = std::max(fn.localCount, static_cast<uint32_t>(fn.params.size()));
            m_activeHostFn = &fn;
            expandExprInPlace(fn.body, nextLocal, 0);
            m_activeHostFn = nullptr;
            fn.localCount = nextLocal;
        }
        for (auto& g : m_mod.globals) {
            if (!g.initExpr) {
                continue;
            }
            uint32_t nextLocal = 0;
            m_activeHostFn = nullptr;
            expandExprInPlace(g.initExpr, nextLocal, 0);
        }
    }

private:
    bool isInlineCall(const HirExpr& e) const {
        return (e.kind == HirExpr::Kind::Call || e.kind == HirExpr::Kind::MethodCall) && e.symbolId < m_mod.functions.size() && m_mod.functions[e.symbolId].isInline;
    }

    bool checkNoInlineRecursion() {
        size_t n = m_mod.functions.size();
        std::vector<std::vector<uint32_t>> adj(n);
        for (size_t i = 0; i < n; ++i) {
            if (m_mod.functions[i].isInline && m_mod.functions[i].body) {
                walkHir(*m_mod.functions[i].body, [&]<class N>(const N& node) {
                    if constexpr (std::is_same_v<N, HirExpr>) {
                        if (isInlineCall(node))
                            adj[i].push_back(node.symbolId);
                    }
                    return true;
                });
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

    std::unique_ptr<HirExpr> inlineFunctionCall(HirExpr& callExpr, uint32_t& hostNextLocal) {
        const HirFunction& callee = m_mod.functions[callExpr.symbolId];
        const HirExpr* tmplBody = callee.unexpandedBody.get();
        uint32_t blkId = m_nextInlineBlockId++;
        auto blk = std::make_unique<HirExpr>();
        blk->kind = HirExpr::Kind::InlineBlock;
        blk->loc = callExpr.loc;
        blk->type = callExpr.type;
        blk->symbolId = blkId;

        RemapCtx ctx{hostNextLocal, m_nextLoopId, m_nextInlineBlockId};
        ctx.targetInlineBlockId = blkId;
        ctx.hostUnprovenBody = (m_activeHostFn != nullptr) ? &m_activeHostFn->hasUnprovenBodyRelation : nullptr;
        static const HirInlineOrigin NO_ORIGIN;
        ctx.keyOrigin = callExpr.inlineOrigin ? callExpr.inlineOrigin.get() : &NO_ORIGIN;
        // 同模块多层展开沿用宿主收敛后的传递证明，开放实参本身不代表仍有未证条件
        const bool proven = m_activeHostFn && m_activeHostFn->bodyRequirementsProven && !callee.isImported && callee.bodyRequirementHash != 0 && callee.bodyRequirementHash != UINT64_MAX;
        if (callee.hasUnprovenBodyRelation && !proven && m_activeHostFn != nullptr && inlineOriginHasOpenTypeArg(callExpr.inlineOrigin.get())) {
            m_activeHostFn->hasUnprovenBodyRelation = true;
        }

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
                hirChildren(pinnedLv, pinExprToLocal);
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
        for (auto& ca : callExpr.callArgs) {
            if (ca.paramIndex >= callee.params.size() || !ca.value) {
                continue;
            }
            // 调用展开后不再有调用参数槽，直接引用按求值顺序绑定好的实参。
            if (ca.defaultSlot) {
                rewriteDefaultRefs(*ca.value, [&](HirExpr& ref) {
                    if (ref.kind != HirExpr::Kind::CallArgParamRef)
                        return;
                    if (auto it = ctx.paramToLocal.find(ref.symbolId); it != ctx.paramToLocal.end()) {
                        ref.kind = HirExpr::Kind::LocalRef;
                        ref.symbolId = it->second;
                    } else if (ref.symbolId == 0u && ctx.keepThisAsHostThis) {
                        ref.kind = HirExpr::Kind::ThisRef;
                    } else if (auto arg = ctx.inlinedLambdaArgs.find(ref.symbolId); arg != ctx.inlinedLambdaArgs.end()) {
                        ref = std::move(*clonePlainExpr(*arg->second));
                    } else {
                        m_diag.error(ref.loc, "unbound default argument in inline call");
                    }
                });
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

        // 成员调用的执行资格守卫随展开保留（D9）：与普通调用的成员入口一样，位于接收者与实参求值之后、函数体之前
        if (callee.isClassMethod && !callee.isCtor && !callee.isSingletonInit && !callee.isFieldAccessor && !callee.params.empty()) {
            const TypeInfo& rti = m_mod.types.get(m_mod.types.canonicalOf(callee.params[0].type));
            if ((rti.kind == TypeKind::Class && !rti.isBuiltinArray) || rti.kind == TypeKind::Interface) {
                auto recv = std::make_unique<HirExpr>();
                recv->loc = callExpr.loc;
                recv->type = callee.params[0].type;
                if (auto it = ctx.paramToLocal.find(0u); it != ctx.paramToLocal.end()) {
                    recv->kind = HirExpr::Kind::LocalRef;
                    recv->symbolId = it->second;
                } else {
                    recv->kind = HirExpr::Kind::ThisRef;
                }
                auto guard = std::make_unique<HirExpr>();
                guard->kind = HirExpr::Kind::ObjGuard;
                guard->loc = callExpr.loc;
                guard->type = m_mod.types.unitType();
                guard->object = std::move(recv);
                guard->stringValue = callee.name;
                auto gs = std::make_unique<HirStmt>();
                gs->kind = HirStmt::Kind::Expr;
                gs->loc = callExpr.loc;
                gs->expr = std::move(guard);
                blk->stmts.push_back(std::move(gs));
            }
        }

        // 3. 克隆被调函数原始模板体
        if (!tmplBody) {
            m_diag.error(callExpr.loc, "internal error: missing inline template for '" + callee.name + "'");
            return blk;
        }
        blk->tailExpr = cloneExprImpl(*tmplBody, ctx, true);
        return blk;
    }

    template <class N> void expandChildren(N& node, uint32_t& next, int depth) {
        hirChildren(node, [&]<class T>(T& child) {
            if constexpr (std::is_same_v<T, HirLValue>)
                expandChildren(child, next, depth);
            else if (child) {
                if constexpr (std::is_same_v<T, std::unique_ptr<HirExpr>>)
                    expandExprInPlace(child, next, depth);
                else if constexpr (std::is_same_v<T, std::unique_ptr<HirStmt>>)
                    expandChildren(*child, next, depth);
                else {
                    HirFunction* savedHost = m_activeHostFn;
                    m_activeHostFn = child.get();
                    expandExprInPlace(child->body, child->localCount, depth);
                    m_activeHostFn = savedHost;
                }
            }
        });
    }
    static bool inlineOriginHasOpenTypeArg(const HirInlineOrigin* origin) {
        if (origin == nullptr) {
            return true;
        }
        auto hasOpen = [](const std::string& key) { return key.find("#tp:") != std::string::npos || key.find("#unknown") != std::string::npos || key.find("#inst-dep") != std::string::npos || key.find("#invalid") != std::string::npos; };
        for (const auto& arg : origin->ownerArgs) {
            if (hasOpen(arg.raw)) {
                return true;
            }
        }
        for (const auto& arg : origin->funcArgs) {
            if (hasOpen(arg.raw)) {
                return true;
            }
        }
        return false;
    }
    void expandExprInPlace(std::unique_ptr<HirExpr>& expr, uint32_t& hostNextLocal, int depth) {
        if (!expr || m_diag.hasErrors())
            return;
        expandChildren(*expr, hostNextLocal, depth);
        // 若当前节点是对 inline 函数的调用，原地展开并递归展开结果内部可能引入的新 inline 调用
        if (isInlineCall(*expr)) {
            if (depth >= 64) {
                m_diag.error(expr->loc, "inline expansion depth limit exceeded");
                return;
            }
            expr = inlineFunctionCall(*expr, hostNextLocal);
            expandExprInPlace(expr, hostNextLocal, depth + 1);
        }
    }

    HirModule& m_mod;
    DiagnosticEngine& m_diag;
    HirFunction* m_activeHostFn = nullptr;
};

} // namespace

std::unique_ptr<HirExpr> cloneHir(const HirExpr& src) {
    return HirCloner{}.clonePlainExpr(src);
}

void inlineHirModule(HirModule& mod, DiagnosticEngine& diag) {
    HirInliner inliner(mod, diag);
    inliner.run();
}

} // namespace yk
