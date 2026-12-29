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
        out.storeOnly = src.storeOnly;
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
            ns.getterIfaceHash = s.getterIfaceHash;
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
        out->isSuspend = src.isSuspend;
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
        if constexpr (std::is_base_of_v<HirImplicitCaller, N>) {
            if (src.implicitArgs) {
                out.implicitArgs = std::make_unique<std::vector<HirImplicitArg>>();
                for (auto& arg : *src.implicitArgs)
                    out.implicitArgs->push_back({arg.kind, arg.index, arg.slot, nullptr});
            }
        }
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
    std::unique_ptr<HirExpr> inlineLambdaCall(const HirExpr& closureCreate, const std::vector<HirCallArgInit>& callArgs, TypeId callResultType, const SourceLoc& callLoc, RemapCtx& outerCtx, bool remapArgs = true) {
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
            vd->value = cloneExprImpl(*callArgs[ai].value, outerCtx, remapArgs);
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
            nca.defaultOrigin = ca.defaultOrigin;
            nca.isMutPtr = ca.isMutPtr;
            out->callArgs.push_back(std::move(nca));
        }
        out->genericCall = src.genericCall;
        out->inlineOrigin = src.inlineOrigin;
        out->embeddedModules = src.embeddedModules;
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
        out->inlineReceiverLocal = doRemap && src.inlineReceiverLocal != INVALID_LIR_ID ? ctx.mapLocal(src.inlineReceiverLocal) : src.inlineReceiverLocal;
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

    // 按内联调用图的逆拓扑顺序标出会从清理体调用的函数参数
    // 只传播参数的实际调用与转发，实参本身仍在进入被调函数前求值
    struct InlineRegion {
        const HirExpr* closure = nullptr;
        const InlineRegion* outer = nullptr;
        bool cleanup = false;
    };

    void restrictArgument(const HirFunction& host, const HirExpr& value, const InlineRegion& region) {
        using E = HirExpr::Kind;
        if (value.kind == E::CallArgParamRef) {
            if (auto origin = m_defaultSources.find(&value); origin != m_defaultSources.end())
                restrictArgument(host, *origin->second, region);
        } else if (value.closureFunc && value.closureFunc->body && !value.closureFunc->isSuspend) {
            // 默认实参可转交已经检查过的前序实参，按清理限制重新检查一次其实际执行体
            if (m_cleanupLambdas.insert(&value).second)
                checkRegions(host, *value.closureFunc->body, InlineRegion{&value, &region, true});
        } else if (!region.closure) {
            if (host.isInline && value.kind == E::ParamRef && value.symbolId < host.params.size())
                m_cleanupParams[host.id].insert(value.symbolId);
        } else if (value.kind == E::ClassFieldAccess && value.object && value.object->kind == E::ParamRef && value.object->symbolId == 0u && value.fieldIndex < region.closure->closureCaptureExprs.size()) {
            if (const auto& capture = region.closure->closureCaptureExprs[value.fieldIndex])
                restrictArgument(host, *capture, *region.outer);
        }
    }

    template <class N> void checkRegions(const HirFunction& host, const N& node, InlineRegion region) {
        if constexpr (std::is_same_v<N, HirStmt>) {
            if (node.kind == HirStmt::Kind::Defer)
                region.cleanup = true;
        } else if constexpr (std::is_same_v<N, HirExpr>) {
            if (region.cleanup && m_mod.suspends(node, m_mod.types))
                m_diag.error(host.sourceFile, node.loc, "suspend call is not allowed inside 'defer' (inlined lambda)");
            if (region.cleanup && node.kind == HirExpr::Kind::ClosureCall && node.object)
                restrictArgument(host, *node.object, region);
            if (isInlineCall(node)) {
                for (const auto& arg : node.callArgs) {
                    if (!arg.value)
                        continue;
                    if (arg.defaultSlot) {
                        rewriteDefaultRefs(*arg.value, [&](const HirExpr& ref) {
                            if (ref.kind != HirExpr::Kind::CallArgParamRef)
                                return;
                            for (const auto& source : node.callArgs) {
                                if (&source == &arg)
                                    break;
                                if (source.paramIndex == ref.symbolId && source.value)
                                    m_defaultSources[&ref] = source.value.get();
                            }
                        });
                    }
                    auto it = m_cleanupParams.find(node.symbolId);
                    if (region.cleanup || (it != m_cleanupParams.end() && it->second.contains(arg.paramIndex)))
                        restrictArgument(host, *arg.value, region);
                }
            }
            if (node.closureFunc && node.closureFunc->body && !node.closureFunc->isSuspend && !m_cleanupLambdas.contains(&node))
                checkRegions(host, *node.closureFunc->body, InlineRegion{&node, &region, region.cleanup});
        }
        hirChildren(node, [&](const auto& child) {
            if constexpr (requires { child.get(); }) {
                if constexpr (std::is_same_v<std::remove_reference_t<decltype(*child)>, HirFunction>) {
                    if (child && child->body && (!child->isClosureEntry || child->isSuspend))
                        checkRegions(*child, *child->body, {});
                } else if (child)
                    checkRegions(host, *child, region);
            } else {
                checkRegions(host, child, region);
            }
        });
    }

    std::unordered_map<uint32_t, std::unordered_set<uint32_t>> m_cleanupParams;
    std::unordered_set<const HirExpr*> m_cleanupLambdas;
    std::unordered_map<const HirExpr*, const HirExpr*> m_defaultSources;

    bool checkNoInlineRecursion() {
        size_t n = m_mod.functions.size();
        std::vector<std::vector<uint32_t>> adj(n);
        for (size_t i = 0; i < n; ++i) {
            if (m_mod.functions[i].isInline && m_mod.functions[i].body) {
                auto link = [&](uint32_t id) {
                    if (id < n && m_mod.functions[id].isInline)
                        adj[i].push_back(id);
                };
                walkHir(*m_mod.functions[i].body, [&]<class N>(const N& node) {
                    // 隐式调用也会依赖内联体，虚分派没有可静态确定的实现
                    if constexpr (std::is_same_v<N, HirExpr>) {
                        using E = HirExpr::Kind;
                        if (node.kind == E::Call || node.kind == E::MethodCall || (node.kind == E::PropGetCall && !node.isVirtualProp))
                            link(node.symbolId);
                        else
                            link(m_mod.protocolTarget(node));
                    } else if constexpr (std::is_base_of_v<HirImplicitCaller, N>) {
                        visitImplicitCalls(node, m_mod, m_mod.types, [&](const HirImplicitSite& call) {
                            if (!call.ifaceHash)
                                link(call.funcId);
                        });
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
            const auto& fn = m_mod.functions[u];
            if (ok && m_mod.usesSuspend && fn.body)
                checkRegions(fn, *fn.body, {});
        };
        for (size_t i = 0; i < n; ++i) {
            if (m_mod.functions[i].isInline && color[i] == 0) {
                dfs(dfs, static_cast<uint32_t>(i));
            }
        }
        // 默认实参在调用点求值，其内部可自行登记 defer，不能仅凭被调函数体是否使用清理参数剪枝
        if (ok && m_mod.usesSuspend) {
            for (const auto& fn : m_mod.functions)
                if (!fn.isInline && fn.body)
                    checkRegions(fn, *fn.body, {});
            // 顶层初值可以创建挂起闭包，展开前同样要检查其中转交给清理的直接内联实参
            for (const auto& global : m_mod.globals)
                walkHir(global, [&]<class N>(const N& node) {
                    if constexpr (std::is_same_v<N, HirFunction>) {
                        if (node.body)
                            checkRegions(node, *node.body, {});
                        return false;
                    }
                    return true;
                });
        }
        return ok && !m_diag.hasErrors();
    }

    std::unique_ptr<HirExpr> inlineFunctionCall(HirExpr& callExpr, uint32_t& hostNextLocal, int depth, bool syncDefault) {
        const HirFunction& callee = m_mod.functions[callExpr.symbolId];
        const HirExpr* tmplBody = callee.unexpandedBody.get();
        uint32_t blkId = m_nextInlineBlockId++;
        auto blk = std::make_unique<HirExpr>();
        blk->kind = HirExpr::Kind::InlineBlock;
        blk->loc = callExpr.loc;
        blk->type = callExpr.type;
        blk->symbolId = blkId;
        if (!callee.declarationModule.empty() && callee.declarationModule != m_mod.moduleName)
            blk->embeddedModules.push_back(callee.declarationModule);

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

        auto bind = [&](std::unique_ptr<HirExpr> value, TypeId type, const std::string& name) {
            auto vd = std::make_unique<HirStmt>();
            vd->kind = HirStmt::Kind::VarDecl;
            vd->loc = value->loc;
            vd->varId = hostNextLocal++;
            vd->isVal = true;
            vd->varType = type;
            vd->varName = name;
            vd->value = std::move(value);
            blk->stmts.push_back(std::move(vd));
            return blk->stmts.back()->varId;
        };

        // 保留完整左值。内联与普通调用由同一处降级求值，不能为清理再造一次取值或下标访问
        if (callExpr.isMutatingCall && !callee.params.empty()) {
            blk->isMutatingCall = true;
            blk->mutatingLValue = std::move(callExpr.mutatingLValue);
            blk->inlineReceiverLocal = hostNextLocal++;
            ctx.paramToLocal[0u] = blk->inlineReceiverLocal;
        } else if (callExpr.kind == HirExpr::Kind::MethodCall && callExpr.object && !callee.params.empty()) {
            ctx.paramToLocal[0u] = bind(std::move(callExpr.object), callee.params[0].type, callee.params[0].name);
        }

        // 2. 按调用点求值顺序绑定各实参（非 noinline 的 Lambda 字面量不生成闭包，登记供原地展开）
        for (auto& ca : callExpr.callArgs) {
            if (ca.paramIndex >= callee.params.size() || !ca.value) {
                continue;
            }
            // 调用展开后不再有调用参数槽，直接引用按求值顺序绑定好的实参。
            if (ca.defaultSlot) {
                bool forwardsLambda = false;
                rewriteDefaultRefs(*ca.value, [&](HirExpr& ref) {
                    if (ref.kind != HirExpr::Kind::CallArgParamRef)
                        return;
                    if (auto it = ctx.paramToLocal.find(ref.symbolId); it != ctx.paramToLocal.end()) {
                        ref.kind = HirExpr::Kind::LocalRef;
                        ref.symbolId = it->second;
                    } else if (auto arg = ctx.inlinedLambdaArgs.find(ref.symbolId); arg != ctx.inlinedLambdaArgs.end()) {
                        ref = std::move(*clonePlainExpr(*arg->second));
                        forwardsLambda = true;
                    } else {
                        m_diag.error(ref.loc, "unbound default argument in inline call");
                    }
                });
                // 普通函数的默认值可转交 Lambda，但求值本身不能挂起。仅展开已替换实参的求值路径，闭包体等到调用时再判断
                if (forwardsLambda && m_mod.usesSuspend && !callee.isSuspend && !syncDefault)
                    expandExprInPlace(ca.value, hostNextLocal, depth + 1, true);
            }
            bool isNo = (ca.paramIndex < callee.paramIsNoinline.size()) && callee.paramIsNoinline[ca.paramIndex];
            TypeId pt = callee.params[ca.paramIndex].type;
            bool isFuncParam = m_mod.types.isValid(pt) && m_mod.types.get(m_mod.types.unwrapNullable(pt)).kind == TypeKind::Function;
            if (!isNo && isFuncParam && ca.value->kind == HirExpr::Kind::ClosureCreate && ca.value->closureFunc) {
                // 绑定引用在实参位置求值接收者。内联体可零次或多次调用它，后续实参也可改写接收者来源
                if (ca.value->closureFunc->isFunctionReference) {
                    for (auto& capture : ca.value->closureCaptureExprs) {
                        auto local = std::make_unique<HirExpr>();
                        local->kind = HirExpr::Kind::LocalRef;
                        local->loc = capture->loc;
                        local->type = capture->type;
                        local->symType = capture->symType;
                        local->symbolId = bind(std::move(capture), local->type, "$bound");
                        capture = std::move(local);
                    }
                }
                ctx.inlinedLambdaArgs[ca.paramIndex] = ca.value.get();
                continue;
            }
            ctx.paramToLocal[ca.paramIndex] = bind(std::move(ca.value), pt, callee.params[ca.paramIndex].name);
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

    template <class N> void expandChildren(N& node, uint32_t& next, int depth, bool syncDefault) {
        hirChildren(node, [&]<class T>(T& child) {
            if constexpr (std::is_same_v<T, HirLValue>)
                expandChildren(child, next, depth, syncDefault);
            else if (child) {
                if constexpr (std::is_same_v<T, std::unique_ptr<HirExpr>>)
                    expandExprInPlace(child, next, depth, syncDefault);
                else if constexpr (std::is_same_v<T, std::unique_ptr<HirStmt>>)
                    expandChildren(*child, next, depth, syncDefault);
                else if (!syncDefault) {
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
    void expandExprInPlace(std::unique_ptr<HirExpr>& expr, uint32_t& hostNextLocal, int depth, bool syncDefault = false) {
        if (!expr || m_diag.hasErrors())
            return;
        if (syncDefault && m_mod.suspends(*expr, m_mod.types)) {
            m_diag.error(expr->loc, "suspend call is not allowed while evaluating a default argument of a non-suspend function");
            return;
        }
        // 先绑定内联实参，再展开其默认值与函数体，保留嵌套转交的 Lambda 直到实际调用
        const bool directLambda = depth && expr->kind == HirExpr::Kind::ClosureCall && expr->object && expr->object->kind == HirExpr::Kind::ClosureCreate && expr->object->closureFunc && !expr->object->closureFunc->isFunctionReference;
        if (isInlineCall(*expr) || directLambda) {
            if (depth >= 64) {
                m_diag.error(expr->loc, "inline expansion depth limit exceeded");
                return;
            }
            if (directLambda) {
                RemapCtx ctx{hostNextLocal, m_nextLoopId, m_nextInlineBlockId};
                ctx.hostUnprovenBody = m_activeHostFn ? &m_activeHostFn->hasUnprovenBodyRelation : nullptr;
                expr = inlineLambdaCall(*expr->object, expr->callArgs, expr->type, expr->loc, ctx, false);
            } else {
                expr = inlineFunctionCall(*expr, hostNextLocal, depth, syncDefault);
            }
            expandExprInPlace(expr, hostNextLocal, depth + 1, syncDefault);
        } else {
            // 普通局部函数的默认值可引用外层 inline 参数，替换后在求值边界内检查其实际调用
            if (depth && !syncDefault && m_mod.usesSuspend && expr->kind == HirExpr::Kind::LocalFuncCall && !m_mod.suspends(*expr, m_mod.types))
                for (auto& arg : expr->callArgs)
                    if (arg.defaultSlot)
                        expandExprInPlace(arg.value, hostNextLocal, depth, true);
            expandChildren(*expr, hostNextLocal, depth, syncDefault);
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
