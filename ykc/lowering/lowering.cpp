#include "lowering/lowering.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <sstream>
#include <unordered_set>

namespace yk {

namespace {

/* 守卫诊断中的成员显示名：去掉访问器与合成桥接的内部标记 */
std::string memberDisplayName(std::string s) {
    static const char* const kMarkers[] = {".<get-", ".<set-", ".<iface_get_", ".<iface_set_", ".<mext_get-", ".<mext_set-"};
    for (const char* m : kMarkers) {
        size_t p = s.find(m);
        if (p != std::string::npos) {
            size_t close = s.find('>', p);
            if (close != std::string::npos) {
                size_t start = p + std::strlen(m);
                s = s.substr(0, p + 1u) + s.substr(start, close - start) + s.substr(close + 1u);
            }
        }
    }
    size_t mext = s.find(".<mext>");
    if (mext != std::string::npos) {
        s.erase(mext + 1u, 6u);
    }
    size_t def = s.rfind("$default");
    if (def != std::string::npos && def + 8u == s.size()) {
        s.erase(def);
    }
    return s;
}

const char* opName(LirOp op) {
    switch (op) {
    case LirOp::ConstInt:
        return "const.int";
    case LirOp::ConstFloat:
        return "const.float";
    case LirOp::ConstBool:
        return "const.bool";
    case LirOp::ConstChar:
        return "const.char";
    case LirOp::ConstString:
        return "const.str";
    case LirOp::ZeroInit:
        return "zero.init";
    case LirOp::Copy:
        return "copy";
    case LirOp::LoadGlobal:
        return "load.global";
    case LirOp::StoreGlobal:
        return "store.global";
    case LirOp::Neg:
        return "neg";
    case LirOp::Not:
        return "not";
    case LirOp::Inv:
        return "inv";
    case LirOp::Add:
        return "add";
    case LirOp::Sub:
        return "sub";
    case LirOp::Mul:
        return "mul";
    case LirOp::Div:
        return "div";
    case LirOp::Rem:
        return "rem";
    case LirOp::BitAnd:
        return "band";
    case LirOp::BitOr:
        return "bor";
    case LirOp::BitXor:
        return "bxor";
    case LirOp::Shl:
        return "shl";
    case LirOp::Shr:
        return "shr";
    case LirOp::Ushr:
        return "ushr";
    case LirOp::Eq:
        return "eq";
    case LirOp::Ne:
        return "ne";
    case LirOp::Lt:
        return "lt";
    case LirOp::Le:
        return "le";
    case LirOp::Gt:
        return "gt";
    case LirOp::Ge:
        return "ge";
    case LirOp::NumCast:
        return "cast";
    case LirOp::CharFromInt:
        return "char.from_i32";
    case LirOp::CharCode:
        return "char.code";
    case LirOp::FloatToBits:
        return "float.to_bits";
    case LirOp::FloatFromBits:
        return "float.from_bits";
    case LirOp::CharAddInt:
        return "char.add_i32";
    case LirOp::CharSubInt:
        return "char.sub_i32";
    case LirOp::CharSubChar:
        return "char.sub_char";
    case LirOp::StrLen:
        return "str.len";
    case LirOp::StrConcat:
        return "str.concat";
    case LirOp::StrEq:
        return "str.eq";
    case LirOp::StrHash:
        return "str.hash";
    case LirOp::StrTrimIndent:
        return "str.trim_indent";
    case LirOp::StrDecodeNext:
        return "str.decode_next";
    case LirOp::FmtScalar:
        return "fmt.scalar";
    case LirOp::HashScalar:
        return "hash.scalar";
    case LirOp::FieldGet:
        return "field.get";
    case LirOp::FieldSet:
        return "field.set";
    case LirOp::ClassAlloc:
        return "class.alloc";
    case LirOp::ClassFieldGet:
        return "class.field.get";
    case LirOp::ClassFieldSet:
        return "class.field.set";
    case LirOp::GetSingleton:
        return "singleton.get";
    case LirOp::RefEq:
        return "ref.eq";
    case LirOp::RefNe:
        return "ref.ne";
    case LirOp::DefaultToString:
        return "obj.default_to_string";
    case LirOp::ObjIdentityHash:
        return "obj.identity_hash";
    case LirOp::AnyToString:
        return "any.to_string";
    case LirOp::AnyHash:
        return "any.hash";
    case LirOp::AnyEq:
        return "any.eq";
    case LirOp::VCall:
        return "vcall";
    case LirOp::BoundsCheck:
        return "bounds.check";
    case LirOp::ArrayGet:
        return "array.get";
    case LirOp::ArraySet:
        return "array.set";
    case LirOp::RangeMake:
        return "range.make";
    case LirOp::RangeSetStep:
        return "range.step";
    case LirOp::RangeContains:
        return "range.contains";
    case LirOp::RangeStart:
        return "range.start";
    case LirOp::RangeEnd:
        return "range.end";
    case LirOp::RangeStepVal:
        return "range.step_val";
    case LirOp::RangeIsDown:
        return "range.is_down";
    case LirOp::RangeIsEmpty:
        return "range.is_empty";
    case LirOp::Panic:
        return "panic";
    case LirOp::Call:
        return "call";
    case LirOp::CallImport:
        return "call.import";
    case LirOp::IsInstance:
        return "is.instance";
    case LirOp::CastRef:
        return "cast.ref";
    case LirOp::MakeWitness:
        return "witness.make";
    case LirOp::DeriveWitnessNullable:
        return "witness.derive_nullable";
    case LirOp::IsInstanceWitness:
        return "is.instance.witness";
    case LirOp::CastRefWitness:
        return "cast.ref.witness";
    case LirOp::NullableGetHas:
        return "nullable.get_has";
    case LirOp::NullableGetVal:
        return "nullable.get_val";
    case LirOp::NullableSetVal:
        return "nullable.set_val";
    case LirOp::NullableSetNull:
        return "nullable.set_null";
    case LirOp::EnumGetTag:
        return "enum.get_tag";
    case LirOp::EnumSetTag:
        return "enum.set_tag";
    case LirOp::EnumFieldGet:
        return "enum.field.get";
    case LirOp::EnumFieldSet:
        return "enum.field.set";
    case LirOp::PanicNullAssert:
        return "panic.null_assert";
    case LirOp::PanicCastNull:
        return "panic.cast_null";
    case LirOp::PanicLateinit:
        return "panic.lateinit";
    case LirOp::ClosureNew:
        return "closure.new";
    case LirOp::CallClosure:
        return "closure.call";
    case LirOp::RawArrayNew:
        return "raw_array.new";
    case LirOp::RawArrayLen:
        return "raw_array.len";
    case LirOp::RawArrayGet:
        return "raw_array.get";
    case LirOp::RawArraySet:
        return "raw_array.set";
    case LirOp::RawArrayCopy:
        return "raw_array.copy";
    case LirOp::RawArrayClear:
        return "raw_array.clear";
    case LirOp::HeapOffField:
        return "heap.off_field";
    case LirOp::HeapOffIndex:
        return "heap.off_index";
    case LirOp::HeapOffRawElem:
        return "heap.off_raw_elem";
    case LirOp::HeapOffGet:
        return "heap.off_get";
    case LirOp::HeapOffSet:
        return "heap.off_set";
    case LirOp::HeapOffZero:
        return "heap.off_zero";
    case LirOp::GlobalBeginInit:
        return "global.begin_init";
    case LirOp::GlobalFinishInit:
        return "global.finish_init";
    case LirOp::CallbackAlloc:
        return "callback.alloc";
    case LirOp::GlobalIsReady:
        return "global.is_ready";
    case LirOp::ObjGuard:
        return "obj.guard";
    case LirOp::CtorEnter:
        return "ctor.enter";
    case LirOp::CtorLeave:
        return "ctor.leave";
    }
    return "?";
}

} // namespace

uint32_t Lowering::newTemp(TypeId type, const std::string& hint) {
    uint32_t id = static_cast<uint32_t>(m_fn->locals.size());
    std::string name = hint.empty() ? ("_t" + std::to_string(m_tempCounter++)) : hint;
    m_fn->locals.push_back(LirLocal{id, type, std::move(name), false, false});
    return id;
}

uint32_t Lowering::newBlock(const std::string& label) {
    uint32_t id = static_cast<uint32_t>(m_fn->blocks.size());
    LirBlock bb;
    bb.id = id;
    bb.label = label + "_" + std::to_string(id);
    m_fn->blocks.push_back(std::move(bb));
    return id;
}

void Lowering::switchToBlock(uint32_t blockId) {
    m_curBlock = blockId;
}

bool Lowering::isCurrentOpen() const {
    return m_curBlock != INVALID_LIR_ID;
}

/*
 * 对象守卫的检查义务由这里统一落实：类对象的字段读写（含经堆内偏移的原地访问）先核验构造状态（D12）；
 * 只有能证明状态不可能改变时才省略：本帧入口已核验的接收者、构造中的自身对象、本基本块内已核验且未被改写的局部，
 * 以及从不经构造调用分配的编译器内部类（闭包环境、可变捕获盒、SAM 包装）
 */
void Lowering::emit(LirInst inst) {
    if (!isCurrentOpen()) {
        return;
    }
    if (m_guardBlock != m_curBlock) {
        m_guardBlock = m_curBlock;
        m_blockGuarded.clear();
    }
    switch (inst.op) {
    case LirOp::ClassFieldGet:
    case LirOp::ClassFieldSet:
    case LirOp::HeapOffGet:
    case LirOp::HeapOffSet:
    case LirOp::HeapOffZero:
        if (classObjNeedsFieldGuard(inst.lhs)) {
            LirInst g{LirOp::ObjGuard, inst.loc, m_hir->types.unitType(), INVALID_TYPE_ID, INVALID_LIR_ID, inst.lhs};
            g.immSubKind = 2u;
            noteGuarded(inst.lhs);
            m_fn->blocks[m_curBlock].insts.push_back(std::move(g));
        }
        break;
    case LirOp::ObjGuard:
        noteGuarded(inst.lhs);
        break;
    default:
        break;
    }
    if (inst.dst != INVALID_LIR_ID) {
        for (size_t i = 0; i < m_blockGuarded.size(); ++i) {
            if (m_blockGuarded[i] == inst.dst) {
                m_blockGuarded[i] = m_blockGuarded.back();
                m_blockGuarded.pop_back();
                break;
            }
        }
    }
    m_fn->blocks[m_curBlock].insts.push_back(std::move(inst));
}

void Lowering::noteGuarded(uint32_t local) {
    if (local != INVALID_LIR_ID && std::find(m_blockGuarded.begin(), m_blockGuarded.end(), local) == m_blockGuarded.end()) {
        m_blockGuarded.push_back(local);
    }
}

bool Lowering::classObjNeedsFieldGuard(uint32_t local) const {
    if (local == INVALID_LIR_ID || local >= m_fn->locals.size() || local == m_guardedReceiver || local == m_ctorSelfLocal) {
        return false;
    }
    TypeId t = m_hir->types.canonicalOf(m_fn->locals[local].type);
    const TypeInfo& ti = m_hir->types.get(t);
    if (ti.kind != TypeKind::Class || ti.isBuiltinArray || m_internalClassTypes.count(t) != 0u) {
        return false;
    }
    return std::find(m_blockGuarded.begin(), m_blockGuarded.end(), local) == m_blockGuarded.end();
}

/* 成员入口的守卫种类：引用接收者的成员（含自定义访问器、成员扩展、接口默认方法与 data class 生成成员）核验构造与来源，默认访问器只按字段访问核验构造 */
uint8_t Lowering::memberGuardKind(const HirFunction& hf) const {
    if (!hf.isClassMethod || hf.isCtor || hf.isSingletonInit || hf.isClosureEntry || hf.isNative || hf.isExternal || hf.isImported || hf.params.empty()) {
        return 0u;
    }
    const TypeInfo& ti = m_hir->types.get(m_hir->types.canonicalOf(hf.params[0].type));
    if ((ti.kind != TypeKind::Class || ti.isBuiltinArray) && ti.kind != TypeKind::Interface) {
        return 0u;
    }
    return hf.isFieldAccessor ? 2u : 1u;
}

void Lowering::emitCopy(uint32_t dst, uint32_t src, TypeId type, const SourceLoc& loc) {
    if (!isCurrentOpen() || type == m_hir->types.nothingType()) {
        return;
    }
    if (src == INVALID_LIR_ID) {
        if (type == m_hir->types.unitType() && dst != INVALID_LIR_ID) {
            emit(LirInst{LirOp::ZeroInit, loc, type, INVALID_TYPE_ID, dst});
        }
        return;
    }
    if (dst == src) {
        return;
    }
    LirInst inst;
    inst.op = LirOp::Copy;
    inst.loc = loc;
    inst.type = type;
    inst.dst = dst;
    inst.lhs = src;
    emit(std::move(inst));
}

uint32_t Lowering::ensureUnitLocal(uint32_t val, TypeId type, const SourceLoc& loc) {
    if (val != INVALID_LIR_ID || !isCurrentOpen() || type != m_hir->types.unitType()) {
        return val;
    }
    uint32_t tmp = newTemp(type, "");
    emit(LirInst{LirOp::ZeroInit, loc, type, INVALID_TYPE_ID, tmp});
    return tmp;
}

void Lowering::terminateJump(uint32_t target, const SourceLoc& loc) {
    if (!isCurrentOpen()) {
        return;
    }
    LirTerm& t = m_fn->blocks[m_curBlock].term;
    t.kind = LirTerm::Kind::Jump;
    t.loc = loc;
    t.targetTrue = target;
    m_curBlock = INVALID_LIR_ID;
}

void Lowering::terminateBranch(uint32_t condLocal, uint32_t trueTarget, uint32_t falseTarget, const SourceLoc& loc) {
    if (!isCurrentOpen()) {
        return;
    }
    LirTerm& t = m_fn->blocks[m_curBlock].term;
    t.kind = LirTerm::Kind::Branch;
    t.loc = loc;
    t.valueLocal = condLocal;
    t.targetTrue = trueTarget;
    t.targetFalse = falseTarget;
    m_curBlock = INVALID_LIR_ID;
}

void Lowering::terminateReturn(bool hasValue, uint32_t valueLocal, const SourceLoc& loc) {
    if (!isCurrentOpen()) {
        return;
    }
    if (m_ctorTracked && !m_inLiftedFunc) {
        // 构造函数正常返回：撤下本次构造登记（委托链中的外层构造在委托返回后重新登记）
        emit(LirInst{LirOp::CtorLeave, loc, m_hir->types.unitType(), INVALID_TYPE_ID, INVALID_LIR_ID});
    }
    LirTerm& t = m_fn->blocks[m_curBlock].term;
    t.kind = LirTerm::Kind::Return;
    t.loc = loc;
    t.hasReturnValue = hasValue;
    t.valueLocal = valueLocal;
    m_curBlock = INVALID_LIR_ID;
}

void Lowering::terminateUnreachable(const SourceLoc& loc) {
    if (!isCurrentOpen()) {
        return;
    }
    LirTerm& t = m_fn->blocks[m_curBlock].term;
    t.kind = LirTerm::Kind::Unreachable;
    t.loc = loc;
    m_curBlock = INVALID_LIR_ID;
}

void Lowering::runSingleScopeDefers(size_t scopeIndex) {
    if (scopeIndex >= m_deferStack.size()) {
        return;
    }
    auto defersCopy = m_deferStack[scopeIndex].activeDefers;
    for (auto it = defersCopy.rbegin(); it != defersCopy.rend(); ++it) {
        if (!isCurrentOpen()) {
            break;
        }
        lowerExpr(**it);
    }
}

void Lowering::runDefersDownTo(size_t targetScopeInclusive) {
    if (m_deferStack.empty()) {
        return;
    }
    for (size_t idx = m_deferStack.size(); idx > targetScopeInclusive; --idx) {
        if (!isCurrentOpen()) {
            break;
        }
        runSingleScopeDefers(idx - 1);
    }
}

Lowering::ResolvedLValue Lowering::resolveLValueOnce(const HirLValue& lv) {
    ResolvedLValue out;
    out.rootKind = lv.rootKind;
    out.rootType = lv.rootType;
    out.rootIsMutatingThis = (lv.rootKind == HirLValue::RootKind::This);
    out.delegateGetFuncId = lv.delegateGetFuncId;
    out.delegateSetFuncId = lv.delegateSetFuncId;
    out.delegateSetIsMutating = lv.delegateSetIsMutating;

    if (lv.rootKind == HirLValue::RootKind::DelegatedLocal && lv.rootExpr) {
        out.rootId = lowerExpr(*lv.rootExpr);
    } else if (lv.rootKind == HirLValue::RootKind::Local || lv.rootKind == HirLValue::RootKind::DelegatedLocal) {
        out.rootId = (lv.rootId < m_hirLocalMap.size()) ? m_hirLocalMap[lv.rootId] : INVALID_LIR_ID;
    } else if (lv.rootKind == HirLValue::RootKind::This) {
        out.rootId = !m_hirLocalMap.empty() ? m_hirLocalMap[0] : INVALID_LIR_ID;
    } else if (lv.rootKind == HirLValue::RootKind::Expr && lv.rootExpr) {
        out.rootExprLocal = lowerExpr(*lv.rootExpr);
    } else {
        out.rootId = lv.rootId;
    }

    TypeId curContainer = lv.rootType;
    for (const auto& step : lv.steps) {
        ResolvedLValue::Step rs;
        rs.kind = step.kind;
        rs.loc = step.loc;
        rs.fieldIndex = step.fieldIndex;
        rs.getterFuncId = step.getterFuncId;
        rs.setterFuncId = step.setterFuncId;
        rs.isVirtual = step.isVirtual;
        rs.vcallIfaceHash = step.vcallIfaceHash;
        rs.getterSlotIdx = step.getterSlotIdx;
        rs.setterSlotIdx = step.setterSlotIdx;
        rs.containerType = curContainer;
        rs.resultType = step.resultType;
        rs.setterResultType = step.setterResultType;
        if (step.kind == HirLValueStep::Kind::Index && step.indexExpr) {
            uint32_t idxLocal = lowerExpr(*step.indexExpr);
            uint32_t arrLen = m_hir->types.get(curContainer).arrayLen;
            LirInst bc;
            bc.op = LirOp::BoundsCheck;
            bc.loc = step.loc;
            bc.lhs = idxLocal;
            bc.immU64 = arrLen;
            emit(std::move(bc));
            rs.indexLocal = idxLocal;
        } else if (step.kind == HirLValueStep::Kind::RawArrayIndex && step.indexExpr) {
            rs.indexLocal = lowerExpr(*step.indexExpr);
        } else if (step.kind == HirLValueStep::Kind::OperatorIndex) {
            for (const auto& idxArg : step.indexArgs) {
                uint32_t aLoc = lowerExpr(*idxArg);
                rs.indexArgLocals.push_back(ensureUnitLocal(aLoc, idxArg->type, idxArg->loc));
            }
        }
        out.steps.push_back(rs);
        curContainer = step.resultType;
    }

    // 检测堆内嵌偏移链：查找最后一个 ClassField 或 RawArrayIndex 作为堆锚点，向后延伸 Field / Index
    for (size_t i = out.steps.size(); i > 0; --i) {
        size_t m = i - 1;
        if (out.steps[m].kind == HirLValueStep::Kind::ClassField || out.steps[m].kind == HirLValueStep::Kind::RawArrayIndex) {
            size_t t = m;
            while (t + 1 < out.steps.size() && (out.steps[t + 1].kind == HirLValueStep::Kind::Field || out.steps[t + 1].kind == HirLValueStep::Kind::Index)) {
                ++t;
            }
            if (t > m) {
                out.hasHeapSpan = true;
                out.heapAnchorStep = m;
                out.heapLeafStep = t;
            }
            break;
        }
    }
    return out;
}

void Lowering::computeHeapSpanAddr(ResolvedLValue& rlv, std::vector<uint32_t>& outChainLocals, const SourceLoc& loc) {
    outChainLocals.clear();
    uint32_t rootLocal = INVALID_LIR_ID;
    if (rlv.rootKind == HirLValue::RootKind::Global) {
        rootLocal = newTemp(rlv.rootType, "");
        LirInst ld;
        ld.op = LirOp::LoadGlobal;
        ld.loc = loc;
        ld.type = rlv.rootType;
        ld.dst = rootLocal;
        ld.targetId = rlv.rootId;
        emit(std::move(ld));
    } else if (rlv.rootKind == HirLValue::RootKind::DelegatedGlobal) {
        bool hasVal = (rlv.rootType != m_hir->types.unitType() && rlv.rootType != m_hir->types.nothingType());
        rootLocal = newTemp(rlv.rootType, "");
        LirInst call;
        call.op = LirOp::Call;
        call.loc = loc;
        call.type = rlv.rootType;
        call.dst = hasVal ? rootLocal : INVALID_LIR_ID;
        call.targetId = m_hirFuncToLirId[rlv.delegateGetFuncId];
        emit(std::move(call));
        if (!hasVal && rlv.rootType == m_hir->types.unitType()) {
            emit(LirInst{LirOp::ZeroInit, loc, rlv.rootType, INVALID_TYPE_ID, rootLocal});
        }
    } else if (rlv.rootKind == HirLValue::RootKind::DelegatedLocal) {
        bool hasVal = (rlv.rootType != m_hir->types.unitType() && rlv.rootType != m_hir->types.nothingType());
        rootLocal = newTemp(rlv.rootType, "");
        LirInst call;
        call.op = LirOp::Call;
        call.loc = loc;
        call.type = rlv.rootType;
        call.dst = hasVal ? rootLocal : INVALID_LIR_ID;
        call.targetId = m_hirFuncToLirId[rlv.delegateGetFuncId];
        call.args.push_back(rlv.rootId);
        emit(std::move(call));
        if (!hasVal && rlv.rootType == m_hir->types.unitType()) {
            emit(LirInst{LirOp::ZeroInit, loc, rlv.rootType, INVALID_TYPE_ID, rootLocal});
        }
    } else if (rlv.rootKind == HirLValue::RootKind::Expr) {
        rootLocal = rlv.rootExprLocal;
    } else {
        rootLocal = rlv.rootId;
    }
    outChainLocals.push_back(rootLocal);

    size_t m = rlv.heapAnchorStep;
    for (size_t i = 0; i < m; ++i) {
        const auto& s = rlv.steps[i];
        uint32_t nextLocal = newTemp(s.resultType, "");
        if (s.kind == HirLValueStep::Kind::Field) {
            LirInst fg{LirOp::FieldGet, s.loc, s.resultType, s.containerType, nextLocal, outChainLocals[i]};
            fg.targetId = s.fieldIndex;
            emit(std::move(fg));
        } else if (s.kind == HirLValueStep::Kind::ClassField) {
            LirInst fg{LirOp::ClassFieldGet, s.loc, s.resultType, s.containerType, nextLocal, outChainLocals[i]};
            fg.targetId = s.fieldIndex;
            emit(std::move(fg));
        } else if (s.kind == HirLValueStep::Kind::PropAccessor) {
            bool hasPropVal = (s.resultType != m_hir->types.unitType() && s.resultType != m_hir->types.nothingType());
            if (s.isVirtual) {
                LirInst vc{LirOp::VCall, s.loc, s.resultType, s.containerType, hasPropVal ? nextLocal : INVALID_LIR_ID, outChainLocals[i]};
                vc.immU64 = s.vcallIfaceHash;
                vc.targetId = s.getterSlotIdx;
                vc.args.push_back(outChainLocals[i]);
                emit(std::move(vc));
                if (!hasPropVal && s.resultType == m_hir->types.unitType()) {
                    emit(LirInst{LirOp::ZeroInit, s.loc, s.resultType, INVALID_TYPE_ID, nextLocal});
                }
            } else if (s.getterFuncId != INVALID_LIR_ID) {
                LirInst call{LirOp::Call, s.loc, s.resultType, INVALID_TYPE_ID, hasPropVal ? nextLocal : INVALID_LIR_ID};
                call.targetId = m_hirFuncToLirId[s.getterFuncId];
                call.args.push_back(outChainLocals[i]);
                emit(std::move(call));
                if (!hasPropVal && s.resultType == m_hir->types.unitType()) {
                    emit(LirInst{LirOp::ZeroInit, s.loc, s.resultType, INVALID_TYPE_ID, nextLocal});
                }
            } else {
                bool isCls = (m_hir->types.get(s.containerType).kind == TypeKind::Class);
                LirInst fg{isCls ? LirOp::ClassFieldGet : LirOp::FieldGet, s.loc, s.resultType, s.containerType, nextLocal, outChainLocals[i]};
                fg.targetId = s.fieldIndex;
                emit(std::move(fg));
            }
        } else if (s.kind == HirLValueStep::Kind::OperatorIndex) {
            bool hasElemVal = (s.resultType != m_hir->types.unitType() && s.resultType != m_hir->types.nothingType());
            if (s.isVirtual) {
                LirInst vc{LirOp::VCall, s.loc, s.resultType, s.containerType, hasElemVal ? nextLocal : INVALID_LIR_ID, outChainLocals[i]};
                vc.immU64 = s.vcallIfaceHash;
                vc.targetId = s.getterSlotIdx;
                vc.args.push_back(outChainLocals[i]);
                for (uint32_t al : s.indexArgLocals) {
                    vc.args.push_back(al);
                }
                emit(std::move(vc));
            } else {
                LirInst call{LirOp::Call, s.loc, s.resultType, INVALID_TYPE_ID, hasElemVal ? nextLocal : INVALID_LIR_ID};
                call.targetId = m_hirFuncToLirId[s.getterFuncId];
                call.args.push_back(outChainLocals[i]);
                for (uint32_t al : s.indexArgLocals) {
                    call.args.push_back(al);
                }
                emit(std::move(call));
            }
            if (!hasElemVal && s.resultType == m_hir->types.unitType()) {
                emit(LirInst{LirOp::ZeroInit, s.loc, s.resultType, INVALID_TYPE_ID, nextLocal});
            }
        } else if (s.kind == HirLValueStep::Kind::RawArrayIndex) {
            LirInst ag{LirOp::RawArrayGet, s.loc, s.resultType, s.containerType, nextLocal, outChainLocals[i], s.indexLocal};
            emit(std::move(ag));
        } else {
            LirInst ag{LirOp::ArrayGet, s.loc, s.resultType, s.containerType, nextLocal, outChainLocals[i], s.indexLocal};
            emit(std::move(ag));
        }
        outChainLocals.push_back(nextLocal);
    }

    const auto& anchor = rlv.steps[m];
    uint32_t snapObj = newTemp(anchor.containerType, "_hobj");
    emitCopy(snapObj, outChainLocals[m], anchor.containerType, loc);
    rlv.heapObjLocal = snapObj;

    uint32_t off = newTemp(m_hir->types.ulongType(), "_hoff");
    if (anchor.kind == HirLValueStep::Kind::ClassField) {
        LirInst hf{LirOp::HeapOffField, anchor.loc, m_hir->types.ulongType(), anchor.containerType, off};
        hf.immSubKind = 1u;
        hf.targetId = anchor.fieldIndex;
        emit(std::move(hf));
    } else {
        LirInst hr{LirOp::HeapOffRawElem, anchor.loc, m_hir->types.ulongType(), anchor.containerType, off, snapObj, anchor.indexLocal};
        emit(std::move(hr));
    }
    for (size_t p = m + 1; p <= rlv.heapLeafStep; ++p) {
        const auto& sp = rlv.steps[p];
        if (sp.kind == HirLValueStep::Kind::Field) {
            LirInst hf{LirOp::HeapOffField, sp.loc, m_hir->types.ulongType(), sp.containerType, off};
            hf.immSubKind = 0u;
            hf.targetId = sp.fieldIndex;
            emit(std::move(hf));
        } else {
            LirInst hi{LirOp::HeapOffIndex, sp.loc, m_hir->types.ulongType(), sp.containerType, off, sp.indexLocal};
            emit(std::move(hi));
        }
    }
    rlv.heapOffLocal = off;
    outChainLocals.resize(rlv.heapLeafStep + 2u, INVALID_LIR_ID);
}

uint32_t Lowering::readLValueChain(ResolvedLValue& rlv, std::vector<uint32_t>& outChainLocals, const SourceLoc& loc) {
    if (rlv.hasHeapSpan) {
        computeHeapSpanAddr(rlv, outChainLocals, loc);
        const auto& leafStep = rlv.steps[rlv.heapLeafStep];
        uint32_t leafLocal = newTemp(leafStep.resultType, "");
        emit(LirInst{LirOp::HeapOffGet, leafStep.loc, leafStep.resultType, INVALID_TYPE_ID, leafLocal, rlv.heapObjLocal, rlv.heapOffLocal});
        outChainLocals[rlv.heapLeafStep + 1u] = leafLocal;
        for (size_t i = rlv.heapLeafStep + 1u; i < rlv.steps.size(); ++i) {
            const auto& s = rlv.steps[i];
            uint32_t nextLocal = newTemp(s.resultType, "");
            if (s.kind == HirLValueStep::Kind::Field) {
                LirInst fg{LirOp::FieldGet, s.loc, s.resultType, s.containerType, nextLocal, outChainLocals[i]};
                fg.targetId = s.fieldIndex;
                emit(std::move(fg));
            } else if (s.kind == HirLValueStep::Kind::PropAccessor) {
                bool hasPropVal = (s.resultType != m_hir->types.unitType() && s.resultType != m_hir->types.nothingType());
                if (s.isVirtual) {
                    LirInst vc{LirOp::VCall, s.loc, s.resultType, s.containerType, hasPropVal ? nextLocal : INVALID_LIR_ID, outChainLocals[i]};
                    vc.immU64 = s.vcallIfaceHash;
                    vc.targetId = s.getterSlotIdx;
                    vc.args.push_back(outChainLocals[i]);
                    emit(std::move(vc));
                    if (!hasPropVal && s.resultType == m_hir->types.unitType()) {
                        emit(LirInst{LirOp::ZeroInit, s.loc, s.resultType, INVALID_TYPE_ID, nextLocal});
                    }
                } else if (s.getterFuncId != INVALID_LIR_ID) {
                    LirInst call{LirOp::Call, s.loc, s.resultType, INVALID_TYPE_ID, hasPropVal ? nextLocal : INVALID_LIR_ID};
                    call.targetId = m_hirFuncToLirId[s.getterFuncId];
                    call.args.push_back(outChainLocals[i]);
                    emit(std::move(call));
                    if (!hasPropVal && s.resultType == m_hir->types.unitType()) {
                        emit(LirInst{LirOp::ZeroInit, s.loc, s.resultType, INVALID_TYPE_ID, nextLocal});
                    }
                } else {
                    bool isCls = (m_hir->types.get(s.containerType).kind == TypeKind::Class);
                    LirInst fg{isCls ? LirOp::ClassFieldGet : LirOp::FieldGet, s.loc, s.resultType, s.containerType, nextLocal, outChainLocals[i]};
                    fg.targetId = s.fieldIndex;
                    emit(std::move(fg));
                }
            } else if (s.kind == HirLValueStep::Kind::OperatorIndex) {
                bool hasElemVal = (s.resultType != m_hir->types.unitType() && s.resultType != m_hir->types.nothingType());
                if (s.isVirtual) {
                    LirInst vc{LirOp::VCall, s.loc, s.resultType, s.containerType, hasElemVal ? nextLocal : INVALID_LIR_ID, outChainLocals[i]};
                    vc.immU64 = s.vcallIfaceHash;
                    vc.targetId = s.getterSlotIdx;
                    vc.args.push_back(outChainLocals[i]);
                    for (uint32_t al : s.indexArgLocals) {
                        vc.args.push_back(al);
                    }
                    emit(std::move(vc));
                } else {
                    LirInst call{LirOp::Call, s.loc, s.resultType, INVALID_TYPE_ID, hasElemVal ? nextLocal : INVALID_LIR_ID};
                    call.targetId = m_hirFuncToLirId[s.getterFuncId];
                    call.args.push_back(outChainLocals[i]);
                    for (uint32_t al : s.indexArgLocals) {
                        call.args.push_back(al);
                    }
                    emit(std::move(call));
                }
                if (!hasElemVal && s.resultType == m_hir->types.unitType()) {
                    emit(LirInst{LirOp::ZeroInit, s.loc, s.resultType, INVALID_TYPE_ID, nextLocal});
                }
            }
            outChainLocals.push_back(nextLocal);
        }
        return outChainLocals.back();
    }
    outChainLocals.clear();
    uint32_t rootLocal = INVALID_LIR_ID;
    if (rlv.rootKind == HirLValue::RootKind::Global) {
        rootLocal = newTemp(rlv.rootType, "");
        LirInst ld;
        ld.op = LirOp::LoadGlobal;
        ld.loc = loc;
        ld.type = rlv.rootType;
        ld.dst = rootLocal;
        ld.targetId = rlv.rootId;
        emit(std::move(ld));
    } else if (rlv.rootKind == HirLValue::RootKind::DelegatedGlobal) {
        bool hasVal = (rlv.rootType != m_hir->types.unitType() && rlv.rootType != m_hir->types.nothingType());
        rootLocal = newTemp(rlv.rootType, "");
        LirInst call;
        call.op = LirOp::Call;
        call.loc = loc;
        call.type = rlv.rootType;
        call.dst = hasVal ? rootLocal : INVALID_LIR_ID;
        call.targetId = m_hirFuncToLirId[rlv.delegateGetFuncId];
        emit(std::move(call));
        if (!hasVal && rlv.rootType == m_hir->types.unitType()) {
            emit(LirInst{LirOp::ZeroInit, loc, rlv.rootType, INVALID_TYPE_ID, rootLocal});
        }
    } else if (rlv.rootKind == HirLValue::RootKind::DelegatedLocal) {
        bool hasVal = (rlv.rootType != m_hir->types.unitType() && rlv.rootType != m_hir->types.nothingType());
        rootLocal = newTemp(rlv.rootType, "");
        LirInst call;
        call.op = LirOp::Call;
        call.loc = loc;
        call.type = rlv.rootType;
        call.dst = hasVal ? rootLocal : INVALID_LIR_ID;
        call.targetId = m_hirFuncToLirId[rlv.delegateGetFuncId];
        call.args.push_back(rlv.rootId);
        emit(std::move(call));
        if (!hasVal && rlv.rootType == m_hir->types.unitType()) {
            emit(LirInst{LirOp::ZeroInit, loc, rlv.rootType, INVALID_TYPE_ID, rootLocal});
        }
    } else if (rlv.rootKind == HirLValue::RootKind::Expr) {
        rootLocal = rlv.rootExprLocal;
    } else if (rlv.rootKind == HirLValue::RootKind::This && rlv.steps.empty()) {
        rootLocal = rlv.rootId;
    } else {
        rootLocal = rlv.rootId;
    }
    outChainLocals.push_back(rootLocal);

    for (size_t i = 0; i < rlv.steps.size(); ++i) {
        const auto& s = rlv.steps[i];
        uint32_t nextLocal = newTemp(s.resultType, "");
        if (s.kind == HirLValueStep::Kind::Field) {
            LirInst fg;
            fg.op = LirOp::FieldGet;
            fg.loc = s.loc;
            fg.srcType = s.containerType;
            fg.type = s.resultType;
            fg.dst = nextLocal;
            fg.lhs = outChainLocals[i];
            fg.targetId = s.fieldIndex;
            emit(std::move(fg));
        } else if (s.kind == HirLValueStep::Kind::ClassField) {
            LirInst fg;
            fg.op = LirOp::ClassFieldGet;
            fg.loc = s.loc;
            fg.srcType = s.containerType;
            fg.type = s.resultType;
            fg.dst = nextLocal;
            fg.lhs = outChainLocals[i];
            fg.targetId = s.fieldIndex;
            emit(std::move(fg));
        } else if (s.kind == HirLValueStep::Kind::PropAccessor) {
            bool hasPropVal = (s.resultType != m_hir->types.unitType() && s.resultType != m_hir->types.nothingType());
            if (s.isVirtual) {
                LirInst vc;
                vc.op = LirOp::VCall;
                vc.loc = s.loc;
                vc.type = s.resultType;
                vc.srcType = s.containerType;
                vc.dst = hasPropVal ? nextLocal : INVALID_LIR_ID;
                vc.lhs = outChainLocals[i];
                vc.immU64 = s.vcallIfaceHash;
                vc.targetId = s.getterSlotIdx;
                vc.args.push_back(outChainLocals[i]);
                emit(std::move(vc));
                if (!hasPropVal && s.resultType == m_hir->types.unitType()) {
                    emit(LirInst{LirOp::ZeroInit, s.loc, s.resultType, INVALID_TYPE_ID, nextLocal});
                }
            } else if (s.getterFuncId != INVALID_LIR_ID) {
                LirInst call;
                call.op = LirOp::Call;
                call.loc = s.loc;
                call.type = s.resultType;
                call.dst = hasPropVal ? nextLocal : INVALID_LIR_ID;
                call.targetId = m_hirFuncToLirId[s.getterFuncId];
                call.args.push_back(outChainLocals[i]);
                emit(std::move(call));
                if (!hasPropVal && s.resultType == m_hir->types.unitType()) {
                    emit(LirInst{LirOp::ZeroInit, s.loc, s.resultType, INVALID_TYPE_ID, nextLocal});
                }
            } else {
                // 带自定义 setter 但使用默认 getter（有 backing field）
                bool isCls = (m_hir->types.get(s.containerType).kind == TypeKind::Class);
                LirInst fg;
                fg.op = isCls ? LirOp::ClassFieldGet : LirOp::FieldGet;
                fg.loc = s.loc;
                fg.srcType = s.containerType;
                fg.type = s.resultType;
                fg.dst = nextLocal;
                fg.lhs = outChainLocals[i];
                fg.targetId = s.fieldIndex;
                emit(std::move(fg));
            }
        } else if (s.kind == HirLValueStep::Kind::OperatorIndex) {
            bool hasElemVal = (s.resultType != m_hir->types.unitType() && s.resultType != m_hir->types.nothingType());
            if (s.isVirtual) {
                LirInst vc;
                vc.op = LirOp::VCall;
                vc.loc = s.loc;
                vc.type = s.resultType;
                vc.srcType = s.containerType;
                vc.dst = hasElemVal ? nextLocal : INVALID_LIR_ID;
                vc.lhs = outChainLocals[i];
                vc.immU64 = s.vcallIfaceHash;
                vc.targetId = s.getterSlotIdx;
                vc.args.push_back(outChainLocals[i]);
                for (uint32_t al : s.indexArgLocals) {
                    vc.args.push_back(al);
                }
                emit(std::move(vc));
            } else {
                LirInst call;
                call.op = LirOp::Call;
                call.loc = s.loc;
                call.type = s.resultType;
                call.dst = hasElemVal ? nextLocal : INVALID_LIR_ID;
                call.targetId = m_hirFuncToLirId[s.getterFuncId];
                call.args.push_back(outChainLocals[i]);
                for (uint32_t al : s.indexArgLocals) {
                    call.args.push_back(al);
                }
                emit(std::move(call));
            }
            if (!hasElemVal && s.resultType == m_hir->types.unitType()) {
                emit(LirInst{LirOp::ZeroInit, s.loc, s.resultType, INVALID_TYPE_ID, nextLocal});
            }
        } else if (s.kind == HirLValueStep::Kind::RawArrayIndex) {
            LirInst ag;
            ag.op = LirOp::RawArrayGet;
            ag.loc = s.loc;
            ag.srcType = s.containerType;
            ag.type = s.resultType;
            ag.dst = nextLocal;
            ag.lhs = outChainLocals[i];
            ag.rhs = s.indexLocal;
            emit(std::move(ag));
        } else {
            LirInst ag;
            ag.op = LirOp::ArrayGet;
            ag.loc = s.loc;
            ag.srcType = s.containerType;
            ag.type = s.resultType;
            ag.dst = nextLocal;
            ag.lhs = outChainLocals[i];
            ag.rhs = s.indexLocal;
            emit(std::move(ag));
        }
        outChainLocals.push_back(nextLocal);
    }
    return outChainLocals.back();
}

void Lowering::writeLValueChain(const ResolvedLValue& rlv, const std::vector<uint32_t>& chainLocals, uint32_t newLeafLocal, const SourceLoc& loc) {
    if (!isCurrentOpen()) {
        return;
    }
    if (rlv.steps.empty()) {
        if (rlv.rootKind == HirLValue::RootKind::Global) {
            LirInst st;
            st.op = LirOp::StoreGlobal;
            st.loc = loc;
            st.type = rlv.rootType;
            st.targetId = rlv.rootId;
            st.lhs = newLeafLocal;
            emit(std::move(st));
        } else if (rlv.rootKind == HirLValue::RootKind::Local) {
            emitCopy(rlv.rootId, newLeafLocal, rlv.rootType, loc);
        } else if (rlv.rootKind == HirLValue::RootKind::DelegatedGlobal) {
            uint32_t setArg = ensureUnitLocal(newLeafLocal, rlv.rootType, loc);
            LirInst call;
            call.op = LirOp::Call;
            call.loc = loc;
            call.type = m_hir->types.unitType();
            call.dst = INVALID_LIR_ID;
            call.targetId = m_hirFuncToLirId[rlv.delegateSetFuncId];
            call.args.push_back(setArg);
            emit(std::move(call));
        } else if (rlv.rootKind == HirLValue::RootKind::DelegatedLocal) {
            uint32_t setArg = ensureUnitLocal(newLeafLocal, rlv.rootType, loc);
            LirInst call;
            call.op = LirOp::Call;
            call.loc = loc;
            call.type = m_hir->types.unitType();
            call.dst = INVALID_LIR_ID;
            call.targetId = m_hirFuncToLirId[rlv.delegateSetFuncId];
            call.firstArgMutatingRef = rlv.delegateSetIsMutating;
            call.args.push_back(rlv.rootId);
            call.args.push_back(setArg);
            emit(std::move(call));
        }
        return;
    }

    uint32_t curVal = newLeafLocal;
    bool stoppedAtRef = false;
    for (size_t idx = rlv.steps.size(); idx > 0; --idx) {
        size_t i = idx - 1;
        const auto& s = rlv.steps[i];
        if (rlv.hasHeapSpan && i == rlv.heapLeafStep) {
            LirInst ws{LirOp::HeapOffSet, loc, m_hir->types.unitType(), s.resultType, INVALID_LIR_ID, rlv.heapObjLocal, rlv.heapOffLocal};
            ws.args.push_back(curVal);
            emit(std::move(ws));
            stoppedAtRef = true;
            break;
        }
        uint32_t containerLocal = chainLocals[i];
        if (s.kind == HirLValueStep::Kind::Field) {
            LirInst fs;
            fs.op = LirOp::FieldSet;
            fs.loc = s.loc;
            fs.type = s.containerType;
            fs.srcType = s.resultType;
            fs.lhs = containerLocal;
            fs.rhs = curVal;
            fs.targetId = s.fieldIndex;
            emit(std::move(fs));
        } else if (s.kind == HirLValueStep::Kind::ClassField) {
            LirInst fs;
            fs.op = LirOp::ClassFieldSet;
            fs.loc = s.loc;
            fs.type = s.containerType;
            fs.srcType = s.resultType;
            fs.lhs = containerLocal;
            fs.rhs = curVal;
            fs.targetId = s.fieldIndex;
            emit(std::move(fs));
            stoppedAtRef = true;
            break;
        } else if (s.kind == HirLValueStep::Kind::PropAccessor) {
            uint32_t setArg = ensureUnitLocal(curVal, s.resultType, s.loc);
            if (s.isVirtual) {
                LirInst vc;
                vc.op = LirOp::VCall;
                vc.loc = s.loc;
                vc.type = m_hir->types.unitType();
                vc.srcType = s.containerType;
                vc.dst = INVALID_LIR_ID;
                vc.lhs = containerLocal;
                vc.immU64 = s.vcallIfaceHash;
                vc.targetId = s.setterSlotIdx;
                vc.args.push_back(containerLocal);
                vc.args.push_back(setArg);
                emit(std::move(vc));
                stoppedAtRef = true;
                break;
            } else if (s.setterFuncId != INVALID_LIR_ID) {
                bool isMut = m_hir->functions[s.setterFuncId].isMutating;
                LirInst call;
                call.op = LirOp::Call;
                call.loc = s.loc;
                call.type = m_hir->types.unitType();
                call.dst = INVALID_LIR_ID;
                call.targetId = m_hirFuncToLirId[s.setterFuncId];
                call.firstArgMutatingRef = isMut;
                call.args.push_back(containerLocal);
                call.args.push_back(setArg);
                emit(std::move(call));
                if (m_hir->types.get(s.containerType).kind != TypeKind::Struct) {
                    stoppedAtRef = true;
                    break;
                }
            } else {
                // 带自定义 getter 但使用默认 setter（有 backing field）
                bool isCls = (m_hir->types.get(s.containerType).kind == TypeKind::Class);
                LirInst fs;
                fs.op = isCls ? LirOp::ClassFieldSet : LirOp::FieldSet;
                fs.loc = s.loc;
                fs.type = s.containerType;
                fs.srcType = s.resultType;
                fs.lhs = containerLocal;
                fs.rhs = curVal;
                fs.targetId = s.fieldIndex;
                emit(std::move(fs));
                if (isCls) {
                    stoppedAtRef = true;
                    break;
                }
            }
        } else if (s.kind == HirLValueStep::Kind::OperatorIndex) {
            TypeId setValType = m_hir->types.isValid(s.setterResultType) ? s.setterResultType : s.resultType;
            uint32_t setArg = ensureUnitLocal(curVal, setValType, s.loc);
            if (s.isVirtual) {
                LirInst vc;
                vc.op = LirOp::VCall;
                vc.loc = s.loc;
                vc.type = m_hir->types.unitType();
                vc.srcType = s.containerType;
                vc.dst = INVALID_LIR_ID;
                vc.lhs = containerLocal;
                vc.immU64 = s.vcallIfaceHash;
                vc.targetId = s.setterSlotIdx;
                vc.args.push_back(containerLocal);
                for (uint32_t al : s.indexArgLocals) {
                    vc.args.push_back(al);
                }
                vc.args.push_back(setArg);
                emit(std::move(vc));
                stoppedAtRef = true;
                break;
            } else {
                bool isMut = m_hir->functions[s.setterFuncId].isMutating;
                LirInst call;
                call.op = LirOp::Call;
                call.loc = s.loc;
                call.type = m_hir->types.unitType();
                call.dst = INVALID_LIR_ID;
                call.targetId = m_hirFuncToLirId[s.setterFuncId];
                call.firstArgMutatingRef = isMut;
                call.args.push_back(containerLocal);
                for (uint32_t al : s.indexArgLocals) {
                    call.args.push_back(al);
                }
                call.args.push_back(setArg);
                emit(std::move(call));
                if (m_hir->types.get(s.containerType).kind != TypeKind::Struct) {
                    stoppedAtRef = true;
                    break;
                }
            }
        } else if (s.kind == HirLValueStep::Kind::RawArrayIndex) {
            LirInst as;
            as.op = LirOp::RawArraySet;
            as.loc = s.loc;
            as.type = s.containerType;
            as.srcType = s.resultType;
            as.lhs = containerLocal;
            as.rhs = s.indexLocal;
            as.args.push_back(curVal);
            emit(std::move(as));
            stoppedAtRef = true;
            break;
        } else {
            LirInst as;
            as.op = LirOp::ArraySet;
            as.loc = s.loc;
            as.type = s.containerType;
            as.srcType = s.resultType;
            as.lhs = containerLocal;
            as.rhs = s.indexLocal;
            as.args.push_back(curVal);
            emit(std::move(as));
        }
        curVal = containerLocal;
    }

    if (!stoppedAtRef && rlv.rootKind == HirLValue::RootKind::Global) {
        LirInst st;
        st.op = LirOp::StoreGlobal;
        st.loc = loc;
        st.type = rlv.rootType;
        st.targetId = rlv.rootId;
        st.lhs = curVal;
        emit(std::move(st));
    } else if (!stoppedAtRef && rlv.rootKind == HirLValue::RootKind::DelegatedGlobal) {
        uint32_t setArg = ensureUnitLocal(curVal, rlv.rootType, loc);
        LirInst call;
        call.op = LirOp::Call;
        call.loc = loc;
        call.type = m_hir->types.unitType();
        call.dst = INVALID_LIR_ID;
        call.targetId = m_hirFuncToLirId[rlv.delegateSetFuncId];
        call.args.push_back(setArg);
        emit(std::move(call));
    } else if (!stoppedAtRef && rlv.rootKind == HirLValue::RootKind::DelegatedLocal) {
        uint32_t setArg = ensureUnitLocal(curVal, rlv.rootType, loc);
        LirInst call;
        call.op = LirOp::Call;
        call.loc = loc;
        call.type = m_hir->types.unitType();
        call.dst = INVALID_LIR_ID;
        call.targetId = m_hirFuncToLirId[rlv.delegateSetFuncId];
        call.firstArgMutatingRef = rlv.delegateSetIsMutating;
        call.args.push_back(rlv.rootId);
        call.args.push_back(setArg);
        emit(std::move(call));
    }
}

void Lowering::lowerDestructure(bool isVal, const std::vector<HirDestructureBinding>& items, uint32_t srcLocal, const SourceLoc& loc) {
    (void)isVal;
    for (const auto& item : items) {
        if (!isCurrentOpen()) {
            return;
        }
        if (item.componentFuncId == INVALID_LIR_ID) {
            continue;
        }
        bool hasCompRes = (item.varType != m_hir->types.unitType() && item.varType != m_hir->types.nothingType());
        uint32_t compDst = hasCompRes ? newTemp(item.varType, "") : INVALID_LIR_ID;
        LirInst call;
        call.op = LirOp::Call;
        call.loc = item.loc;
        call.type = item.varType;
        call.dst = compDst;
        call.targetId = m_hirFuncToLirId[item.componentFuncId];
        call.args.push_back(srcLocal);
        emit(std::move(call));

        if (!item.isWildcard) {
            uint32_t varLirId = newTemp(item.varType, item.varName);
            if (item.varId >= m_hirLocalMap.size()) {
                m_hirLocalMap.resize(item.varId + 1, INVALID_LIR_ID);
            }
            m_hirLocalMap[item.varId] = varLirId;
            emitCopy(varLirId, compDst, item.varType, loc);
        }
    }
}

uint32_t Lowering::lowerLiftedFunc(const HirFunction& lf) {
    uint32_t liftedId = m_numBaseLirFuncs + static_cast<uint32_t>(m_liftedFuncs.size());

    LirFunction* savedFn = m_fn;
    bool savedIsLifted = (!m_liftedFuncs.empty() && savedFn >= m_liftedFuncs.data() && savedFn < m_liftedFuncs.data() + m_liftedFuncs.size());
    size_t savedLiftedIdx = savedIsLifted ? static_cast<size_t>(savedFn - m_liftedFuncs.data()) : 0u;
    uint32_t savedBlock = m_curBlock;
    uint32_t savedTemp = m_tempCounter;
    auto savedMap = m_hirLocalMap;
    auto savedLoops = std::move(m_loopStack);
    auto savedDefers = std::move(m_deferStack);
    auto savedInlineBlocks = std::move(m_inlineBlockStack);
    uint32_t savedGuardedReceiver = m_guardedReceiver;
    uint32_t savedCtorSelf = m_ctorSelfLocal;
    bool savedInLifted = m_inLiftedFunc;
    uint32_t savedGuardBlock = m_guardBlock;
    auto savedBlockGuarded = std::move(m_blockGuarded);
    m_guardedReceiver = INVALID_LIR_ID;
    m_ctorSelfLocal = INVALID_LIR_ID;
    m_inLiftedFunc = true;
    m_guardBlock = INVALID_LIR_ID;
    m_blockGuarded.clear();

    LirFunction outFn;
    outFn.id = liftedId;
    outFn.name = lf.isClosureEntry ? (savedFn->name + "$" + lf.name) : (savedFn->name + "$" + lf.name + "$" + std::to_string(lf.id));
    outFn.sourceFile = lf.sourceFile;
    outFn.returnType = lf.returnType;
    outFn.isClosureEntry = lf.isClosureEntry;
    outFn.declLine = lf.loc.line;

    m_liftedFuncs.push_back(std::move(outFn));
    m_liftedHirToLirId[&lf] = liftedId;
    size_t liftedVecIdx = m_liftedFuncs.size() - 1;

    m_fn = &m_liftedFuncs[liftedVecIdx];
    m_tempCounter = 0;
    m_hirLocalMap.assign(lf.localCount + 16, INVALID_LIR_ID);
    m_loopStack.clear();
    m_deferStack.clear();
    m_inlineBlockStack.clear();

    std::vector<uint32_t> capLirLocals;
    size_t userParamCount = lf.params.size() - lf.captures.size();
    for (size_t pi = 0; pi < lf.params.size(); ++pi) {
        m_fn->paramTypes.push_back(lf.params[pi].type);
        uint32_t lid = static_cast<uint32_t>(m_fn->locals.size());
        m_fn->locals.push_back(LirLocal{lid, lf.params[pi].type, lf.params[pi].name, true, false});
        if (lf.params[pi].id >= m_hirLocalMap.size()) {
            m_hirLocalMap.resize(lf.params[pi].id + 1, INVALID_LIR_ID);
        }
        m_hirLocalMap[lf.params[pi].id] = lid;
        if (pi >= userParamCount) {
            capLirLocals.push_back(lid);
        }
    }
    if (!lf.isClosureEntry) {
        // 先注册局部函数映射与捕获信息，支持局部函数直接递归或被内层 Lambda 引用
        m_localFuncToLirId[lf.id] = liftedId;
        m_localFuncCaptures[lf.id] = lf.captures;
        m_activeLocalFuncStack.push_back(ActiveLocalFuncEntry{lf.id, std::move(capLirLocals)});
    }

    uint32_t entryBB = newBlock("entry");
    switchToBlock(entryBB);
    if (lf.isExprBody && lf.body) {
        uint32_t v = lowerExpr(*lf.body);
        if (isCurrentOpen()) {
            bool hasVal = lf.returnType != m_hir->types.unitType() && lf.returnType != m_hir->types.nothingType() && v != INVALID_LIR_ID;
            terminateReturn(hasVal, v, lf.loc);
        }
    } else if (lf.body) {
        lowerExpr(*lf.body);
        if (isCurrentOpen()) {
            terminateReturn(false, INVALID_LIR_ID, lf.loc);
        }
    }

    if (!lf.isClosureEntry) {
        m_activeLocalFuncStack.pop_back();
    }
    m_fn = savedIsLifted ? &m_liftedFuncs[savedLiftedIdx] : savedFn;
    m_curBlock = savedBlock;
    m_tempCounter = savedTemp;
    m_hirLocalMap = std::move(savedMap);
    m_loopStack = std::move(savedLoops);
    m_deferStack = std::move(savedDefers);
    m_inlineBlockStack = std::move(savedInlineBlocks);
    m_guardedReceiver = savedGuardedReceiver;
    m_ctorSelfLocal = savedCtorSelf;
    m_inLiftedFunc = savedInLifted;
    m_guardBlock = savedGuardBlock;
    m_blockGuarded = std::move(savedBlockGuarded);
    return liftedId;
}

void Lowering::lowerLocalFunc(const HirFunction& lf) {
    lowerLiftedFunc(lf);
}

void Lowering::lowerVarDeclStmt(const HirStmt& stmt) {
    uint32_t localId = newTemp(stmt.varType, stmt.varName);
    if (stmt.varId >= m_hirLocalMap.size()) {
        m_hirLocalMap.resize(stmt.varId + 1, INVALID_LIR_ID);
    }
    m_hirLocalMap[stmt.varId] = localId;
    if (stmt.value) {
        uint32_t val = lowerExpr(*stmt.value);
        if (!isCurrentOpen()) {
            return;
        }
        val = ensureUnitLocal(val, stmt.varType, stmt.loc);
        if (val == INVALID_LIR_ID) {
            return;
        }
        emitCopy(localId, val, stmt.varType, stmt.loc);
        // 类构造函数的自身对象：分配后或委托构造返回后登记为未完成的构造调用，直到本构造函数正常返回（D12）
        if (!m_inLiftedFunc && m_curHirFunc != nullptr && m_curHirFunc->isCtor && stmt.isCtorSelf) {
            const TypeInfo& sti = m_hir->types.get(m_hir->types.canonicalOf(stmt.varType));
            if (sti.kind == TypeKind::Class && !sti.isBuiltinArray) {
                emit(LirInst{LirOp::CtorEnter, stmt.loc, m_hir->types.unitType(), INVALID_TYPE_ID, INVALID_LIR_ID, localId});
                m_ctorSelfLocal = localId;
                m_ctorTracked = true;
            }
        }
    } else {
        LirInst z;
        if (stmt.isLateinit) {
            z.op = LirOp::ZeroInit;
            z.type = m_hir->types.anyRefType();
        } else if (m_hir->types.isNullableValue(stmt.varType)) {
            z.op = LirOp::NullableSetNull;
            z.type = stmt.varType;
        } else {
            z.op = LirOp::ZeroInit;
            z.type = stmt.varType;
        }
        z.loc = stmt.loc;
        z.dst = localId;
        emit(std::move(z));
    }
}

void Lowering::lowerDestructureDeclStmt(const HirStmt& stmt) {
    uint32_t srcVal = lowerExpr(*stmt.value);
    if (!isCurrentOpen() || srcVal == INVALID_LIR_ID) {
        return;
    }
    lowerDestructure(stmt.isVal, stmt.destructureItems, srcVal, stmt.loc);
}

void Lowering::lowerAssignStmt(const HirStmt& stmt) {
    ResolvedLValue rlv = resolveLValueOnce(stmt.lvalue);
    if (!isCurrentOpen()) {
        return;
    }
    if (stmt.assignOp == AssignOp::Assign) {
        std::vector<uint32_t> chain;
        if (rlv.hasHeapSpan && rlv.heapLeafStep + 1u == rlv.steps.size()) {
            // 堆偏移链原地写入：先固定堆对象根与字节偏移，避免将大 struct / InlineArray 搬到 agg_stack
            computeHeapSpanAddr(rlv, chain, stmt.loc);
            if (stmt.value->kind == HirExpr::Kind::ZeroInit) {
                LirInst hz{LirOp::HeapOffZero, stmt.loc, m_hir->types.unitType(), stmt.varType, INVALID_LIR_ID, rlv.heapObjLocal, rlv.heapOffLocal};
                emit(std::move(hz));
                return;
            }
            uint32_t rhsVal = lowerExpr(*stmt.value);
            if (!isCurrentOpen()) {
                return;
            }
            rhsVal = ensureUnitLocal(rhsVal, stmt.varType, stmt.loc);
            if (rhsVal == INVALID_LIR_ID) {
                return;
            }
            writeLValueChain(rlv, chain, rhsVal, stmt.loc);
            return;
        }
        if (rlv.steps.size() == 1u && (rlv.steps[0].kind == HirLValueStep::Kind::ClassField || rlv.steps[0].kind == HirLValueStep::Kind::RawArrayIndex) && stmt.value->kind == HirExpr::Kind::ZeroInit) {
            rlv.heapAnchorStep = 0u;
            rlv.heapLeafStep = 0u;
            computeHeapSpanAddr(rlv, chain, stmt.loc);
            LirInst hz{LirOp::HeapOffZero, stmt.loc, m_hir->types.unitType(), stmt.varType, INVALID_LIR_ID, rlv.heapObjLocal, rlv.heapOffLocal};
            emit(std::move(hz));
            return;
        }
        if (!rlv.steps.empty()) {
            // 先读父路径以固定中间副本链，再求值右侧（保证左到右求值顺序）
            ResolvedLValue parentRlv = rlv;
            auto lastStep = parentRlv.steps.back();
            parentRlv.steps.pop_back();
            parentRlv.hasHeapSpan = false;
            readLValueChain(parentRlv, chain, stmt.loc);
            chain.push_back(INVALID_LIR_ID);
        }
        uint32_t rhsVal = lowerExpr(*stmt.value);
        if (!isCurrentOpen()) {
            return;
        }
        rhsVal = ensureUnitLocal(rhsVal, stmt.varType, stmt.loc);
        if (rhsVal == INVALID_LIR_ID) {
            return;
        }
        writeLValueChain(rlv, chain, rhsVal, stmt.loc);
    } else {
        std::vector<uint32_t> chain;
        uint32_t lhsCopy = newTemp(stmt.varType, "");
        uint32_t leafVal = readLValueChain(rlv, chain, stmt.loc);
        emitCopy(lhsCopy, leafVal, stmt.varType, stmt.loc);

        uint32_t rhsVal = lowerExpr(*stmt.value);
        if (!isCurrentOpen() || rhsVal == INVALID_LIR_ID) {
            return;
        }

        uint32_t resVal = newTemp(stmt.varType, "");
        if (stmt.operatorIsVirtual) {
            LirInst vc;
            vc.op = LirOp::VCall;
            vc.loc = stmt.loc;
            vc.type = stmt.varType;
            vc.srcType = stmt.varType;
            vc.dst = resVal;
            vc.lhs = lhsCopy;
            vc.immU64 = stmt.operatorIfaceHash;
            vc.targetId = stmt.operatorSlotIdx;
            vc.args = {lhsCopy, rhsVal};
            emit(std::move(vc));
        } else if (stmt.operatorFuncId != INVALID_LIR_ID) {
            LirInst call;
            call.op = LirOp::Call;
            call.loc = stmt.loc;
            call.type = stmt.varType;
            call.dst = resVal;
            call.targetId = m_hirFuncToLirId[stmt.operatorFuncId];
            call.args = {lhsCopy, rhsVal};
            emit(std::move(call));
        } else {
            LirInst arith;
            arith.loc = stmt.loc;
            arith.type = stmt.varType;
            arith.dst = resVal;
            arith.lhs = lhsCopy;
            arith.rhs = rhsVal;
            switch (stmt.assignOp) {
            case AssignOp::AddAssign:
                arith.op = LirOp::Add;
                break;
            case AssignOp::SubAssign:
                arith.op = LirOp::Sub;
                break;
            case AssignOp::MulAssign:
                arith.op = LirOp::Mul;
                break;
            case AssignOp::DivAssign:
                arith.op = LirOp::Div;
                break;
            case AssignOp::RemAssign:
                arith.op = LirOp::Rem;
                break;
            default:
                arith.op = LirOp::Copy;
                break;
            }
            emit(std::move(arith));
        }
        writeLValueChain(rlv, chain, resVal, stmt.loc);
    }
}

void Lowering::lowerIncDecStmt(const HirStmt& stmt) {
    ResolvedLValue rlv = resolveLValueOnce(stmt.lvalue);
    if (!isCurrentOpen()) {
        return;
    }
    std::vector<uint32_t> chain;
    uint32_t curVal = readLValueChain(rlv, chain, stmt.loc);
    uint32_t resVal = newTemp(stmt.varType, "");

    if (stmt.operatorIsVirtual) {
        LirInst vc;
        vc.op = LirOp::VCall;
        vc.loc = stmt.loc;
        vc.type = stmt.varType;
        vc.srcType = stmt.varType;
        vc.dst = resVal;
        vc.lhs = curVal;
        vc.immU64 = stmt.operatorIfaceHash;
        vc.targetId = stmt.operatorSlotIdx;
        vc.args = {curVal};
        emit(std::move(vc));
    } else if (stmt.operatorFuncId != INVALID_LIR_ID) {
        LirInst call;
        call.op = LirOp::Call;
        call.loc = stmt.loc;
        call.type = stmt.varType;
        call.dst = resVal;
        call.targetId = m_hirFuncToLirId[stmt.operatorFuncId];
        call.args = {curVal};
        emit(std::move(call));
    } else if (stmt.varType == m_hir->types.charType()) {
        uint32_t one = newTemp(m_hir->types.intType(), "");
        LirInst c1;
        c1.op = LirOp::ConstInt;
        c1.loc = stmt.loc;
        c1.type = m_hir->types.intType();
        c1.dst = one;
        c1.immU64 = 1ULL;
        emit(std::move(c1));

        LirInst op;
        op.op = stmt.isIncrement ? LirOp::CharAddInt : LirOp::CharSubInt;
        op.loc = stmt.loc;
        op.type = m_hir->types.charType();
        op.dst = resVal;
        op.lhs = curVal;
        op.rhs = one;
        emit(std::move(op));
    } else {
        uint32_t one = newTemp(stmt.varType, "");
        if (m_hir->types.isFloat(stmt.varType)) {
            LirInst c1;
            c1.op = LirOp::ConstFloat;
            c1.loc = stmt.loc;
            c1.type = stmt.varType;
            c1.dst = one;
            c1.immF64 = 1.0;
            emit(std::move(c1));
        } else {
            LirInst c1;
            c1.op = LirOp::ConstInt;
            c1.loc = stmt.loc;
            c1.type = stmt.varType;
            c1.dst = one;
            c1.immU64 = 1ULL;
            emit(std::move(c1));
        }
        LirInst op;
        op.op = stmt.isIncrement ? LirOp::Add : LirOp::Sub;
        op.loc = stmt.loc;
        op.type = stmt.varType;
        op.dst = resVal;
        op.lhs = curVal;
        op.rhs = one;
        emit(std::move(op));
    }
    writeLValueChain(rlv, chain, resVal, stmt.loc);
}

void Lowering::lowerWhileStmt(const HirStmt& stmt) {
    uint32_t condBB = newBlock("while_cond");
    uint32_t bodyBB = newBlock("while_body");
    uint32_t exitBB = newBlock("while_exit");

    terminateJump(condBB, stmt.loc);
    switchToBlock(condBB);
    uint32_t condVal = lowerExpr(*stmt.cond);
    if (isCurrentOpen() && condVal != INVALID_LIR_ID) {
        terminateBranch(condVal, bodyBB, exitBB, stmt.cond->loc);
    }

    m_loopStack.push_back(LoopTargets{stmt.loopId, condBB, exitBB, false, nullptr, INVALID_LIR_ID, m_deferStack.size()});
    switchToBlock(bodyBB);
    lowerBlock(*stmt.body, stmt.loopId);
    if (isCurrentOpen()) {
        terminateJump(condBB, stmt.loc);
    }
    m_loopStack.pop_back();

    switchToBlock(exitBB);
}

void Lowering::lowerDoWhileStmt(const HirStmt& stmt) {
    uint32_t bodyBB = newBlock("do_body");
    uint32_t exitBB = newBlock("do_exit");

    terminateJump(bodyBB, stmt.loc);
    size_t deferIdx = m_deferStack.size();
    m_deferStack.push_back(DeferScope{stmt.loopId, {}});
    m_loopStack.push_back(LoopTargets{stmt.loopId, INVALID_LIR_ID, exitBB, true, stmt.cond.get(), bodyBB, deferIdx});

    switchToBlock(bodyBB);
    for (const auto& s : stmt.body->stmts) {
        if (!isCurrentOpen()) {
            break;
        }
        lowerStmt(*s);
    }
    if (isCurrentOpen() && stmt.body->tailExpr) {
        lowerExpr(*stmt.body->tailExpr);
    }
    if (isCurrentOpen()) {
        uint32_t condVal = lowerExpr(*stmt.cond);
        if (isCurrentOpen() && condVal != INVALID_LIR_ID) {
            runSingleScopeDefers(deferIdx);
            if (isCurrentOpen()) {
                terminateBranch(condVal, bodyBB, exitBB, stmt.cond->loc);
            }
        }
    }

    m_loopStack.pop_back();
    m_deferStack.pop_back();
    switchToBlock(exitBB);
}

void Lowering::lowerForRangeStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType) {
    TypeId elemType = stmt.forElemType;
    uint32_t isEmpty = newTemp(m_hir->types.booleanType(), "");
    LirInst ie;
    ie.op = LirOp::RangeIsEmpty;
    ie.loc = stmt.loc;
    ie.type = iterType;
    ie.dst = isEmpty;
    ie.lhs = iterVal;
    emit(std::move(ie));

    uint32_t initBB = newBlock("for_range_init");
    uint32_t bodyBB = newBlock("for_body");
    uint32_t stepBB = newBlock("for_step");
    uint32_t exitBB = newBlock("for_exit");

    terminateBranch(isEmpty, exitBB, initBB, stmt.loc);
    switchToBlock(initBB);

    uint32_t cur = newTemp(elemType, "");
    uint32_t end = newTemp(elemType, "");
    uint32_t stepVal = newTemp(m_hir->types.ulongType(), "");
    uint32_t isDown = newTemp(m_hir->types.booleanType(), "");

    LirInst rs{LirOp::RangeStart, stmt.loc, iterType, elemType, cur, iterVal};
    LirInst re{LirOp::RangeEnd, stmt.loc, iterType, elemType, end, iterVal};
    LirInst rsv{LirOp::RangeStepVal, stmt.loc, iterType, m_hir->types.ulongType(), stepVal, iterVal};
    LirInst rd{LirOp::RangeIsDown, stmt.loc, iterType, m_hir->types.booleanType(), isDown, iterVal};
    emit(std::move(rs));
    emit(std::move(re));
    emit(std::move(rsv));
    emit(std::move(rd));
    terminateJump(bodyBB, stmt.loc);

    switchToBlock(bodyBB);
    if (!stmt.forIsDestructure) {
        uint32_t varLirId = newTemp(stmt.varType, stmt.varName);
        if (stmt.varId >= m_hirLocalMap.size()) {
            m_hirLocalMap.resize(stmt.varId + 1, INVALID_LIR_ID);
        }
        m_hirLocalMap[stmt.varId] = varLirId;
        emitCopy(varLirId, cur, elemType, stmt.loc);
    } else {
        lowerDestructure(true, stmt.destructureItems, cur, stmt.loc);
    }

    m_loopStack.push_back(LoopTargets{stmt.loopId, stepBB, exitBB, false, nullptr, INVALID_LIR_ID, m_deferStack.size()});
    lowerBlock(*stmt.body, stmt.loopId);
    if (isCurrentOpen()) {
        terminateJump(stepBB, stmt.loc);
    }
    m_loopStack.pop_back();

    switchToBlock(stepBB);
    uint32_t atEnd = newTemp(m_hir->types.booleanType(), "");
    LirInst eq{LirOp::Eq, stmt.loc, elemType, INVALID_TYPE_ID, atEnd, cur, end};
    emit(std::move(eq));

    uint32_t advBB = newBlock("for_adv");
    uint32_t downBB = newBlock("for_adv_down");
    uint32_t upBB = newBlock("for_adv_up");
    terminateBranch(atEnd, exitBB, advBB, stmt.loc);

    switchToBlock(advBB);
    terminateBranch(isDown, downBB, upBB, stmt.loc);

    auto emitAdvance = [&](bool down) {
        if (elemType == m_hir->types.charType()) {
            uint32_t stepI32 = newTemp(m_hir->types.intType(), "");
            LirInst cast;
            cast.op = LirOp::NumCast;
            cast.loc = stmt.loc;
            cast.srcType = m_hir->types.ulongType();
            cast.type = m_hir->types.intType();
            cast.dst = stepI32;
            cast.lhs = stepVal;
            emit(std::move(cast));

            uint32_t nextC = newTemp(elemType, "");
            LirInst chOp;
            chOp.op = down ? LirOp::CharSubInt : LirOp::CharAddInt;
            chOp.loc = stmt.loc;
            chOp.type = elemType;
            chOp.dst = nextC;
            chOp.lhs = cur;
            chOp.rhs = stepI32;
            emit(std::move(chOp));
            emitCopy(cur, nextC, elemType, stmt.loc);
        } else {
            uint32_t stepCast = newTemp(elemType, "");
            LirInst cast;
            cast.op = LirOp::NumCast;
            cast.loc = stmt.loc;
            cast.srcType = m_hir->types.ulongType();
            cast.type = elemType;
            cast.dst = stepCast;
            cast.lhs = stepVal;
            emit(std::move(cast));

            uint32_t nextV = newTemp(elemType, "");
            LirInst arith;
            arith.op = down ? LirOp::Sub : LirOp::Add;
            arith.loc = stmt.loc;
            arith.type = elemType;
            arith.dst = nextV;
            arith.lhs = cur;
            arith.rhs = stepCast;
            emit(std::move(arith));
            emitCopy(cur, nextV, elemType, stmt.loc);
        }
        terminateJump(bodyBB, stmt.loc);
    };

    switchToBlock(downBB);
    emitAdvance(true);

    switchToBlock(upBB);
    emitAdvance(false);

    switchToBlock(exitBB);
}

void Lowering::lowerForArrayStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType) {
    uint32_t arrLen = m_hir->types.get(iterType).arrayLen;
    TypeId elemType = stmt.forElemType;

    uint32_t idx = newTemp(m_hir->types.intType(), "");
    LirInst z;
    z.op = LirOp::ConstInt;
    z.loc = stmt.loc;
    z.type = m_hir->types.intType();
    z.dst = idx;
    z.immU64 = 0ULL;
    emit(std::move(z));

    uint32_t lenC = newTemp(m_hir->types.intType(), "");
    LirInst lc;
    lc.op = LirOp::ConstInt;
    lc.loc = stmt.loc;
    lc.type = m_hir->types.intType();
    lc.dst = lenC;
    lc.immU64 = arrLen;
    emit(std::move(lc));

    uint32_t condBB = newBlock("for_arr_cond");
    uint32_t bodyBB = newBlock("for_arr_body");
    uint32_t stepBB = newBlock("for_arr_step");
    uint32_t exitBB = newBlock("for_arr_exit");

    terminateJump(condBB, stmt.loc);
    switchToBlock(condBB);
    uint32_t cond = newTemp(m_hir->types.booleanType(), "");
    LirInst lt{LirOp::Lt, stmt.loc, m_hir->types.intType(), INVALID_TYPE_ID, cond, idx, lenC};
    emit(std::move(lt));
    terminateBranch(cond, bodyBB, exitBB, stmt.loc);

    switchToBlock(bodyBB);
    uint32_t elemVal = newTemp(elemType, "");
    LirInst ag;
    ag.op = LirOp::ArrayGet;
    ag.loc = stmt.loc;
    ag.srcType = iterType;
    ag.type = elemType;
    ag.dst = elemVal;
    ag.lhs = iterVal;
    ag.rhs = idx;
    emit(std::move(ag));

    if (!stmt.forIsDestructure) {
        uint32_t varLirId = newTemp(stmt.varType, stmt.varName);
        if (stmt.varId >= m_hirLocalMap.size()) {
            m_hirLocalMap.resize(stmt.varId + 1, INVALID_LIR_ID);
        }
        m_hirLocalMap[stmt.varId] = varLirId;
        emitCopy(varLirId, elemVal, elemType, stmt.loc);
    } else {
        lowerDestructure(true, stmt.destructureItems, elemVal, stmt.loc);
    }

    m_loopStack.push_back(LoopTargets{stmt.loopId, stepBB, exitBB, false, nullptr, INVALID_LIR_ID, m_deferStack.size()});
    lowerBlock(*stmt.body, stmt.loopId);
    if (isCurrentOpen()) {
        terminateJump(stepBB, stmt.loc);
    }
    m_loopStack.pop_back();

    switchToBlock(stepBB);
    uint32_t one = newTemp(m_hir->types.intType(), "");
    LirInst c1{LirOp::ConstInt, stmt.loc, m_hir->types.intType(), INVALID_TYPE_ID, one};
    c1.immU64 = 1ULL;
    emit(std::move(c1));
    uint32_t nextIdx = newTemp(m_hir->types.intType(), "");
    LirInst add{LirOp::Add, stmt.loc, m_hir->types.intType(), INVALID_TYPE_ID, nextIdx, idx, one};
    emit(std::move(add));
    emitCopy(idx, nextIdx, m_hir->types.intType(), stmt.loc);
    terminateJump(condBB, stmt.loc);

    switchToBlock(exitBB);
}

void Lowering::emitRawArrayRangeForLoop(const HirStmt& stmt, uint32_t arrVal, TypeId arrType, uint32_t startIdxVal, uint32_t endIdxVal, const char* bbPrefix) {
    TypeId elemType = stmt.forElemType;
    TypeId physElemType = m_hir->types.get(arrType).elemType;

    uint32_t idx = newTemp(m_hir->types.intType(), "");
    emitCopy(idx, startIdxVal, m_hir->types.intType(), stmt.loc);

    std::string pfx(bbPrefix);
    uint32_t condBB = newBlock((pfx + "_cond").c_str());
    uint32_t bodyBB = newBlock((pfx + "_body").c_str());
    uint32_t stepBB = newBlock((pfx + "_step").c_str());
    uint32_t exitBB = newBlock((pfx + "_exit").c_str());

    terminateJump(condBB, stmt.loc);
    switchToBlock(condBB);
    uint32_t cond = newTemp(m_hir->types.booleanType(), "");
    emit(LirInst{LirOp::Lt, stmt.loc, m_hir->types.intType(), INVALID_TYPE_ID, cond, idx, endIdxVal});
    terminateBranch(cond, bodyBB, exitBB, stmt.loc);

    switchToBlock(bodyBB);
    uint32_t rawElem = newTemp(physElemType, "");
    emit(LirInst{LirOp::RawArrayGet, stmt.loc, physElemType, arrType, rawElem, arrVal, idx});
    uint32_t elemVal = rawElem;
    if (elemType != physElemType) {
        elemVal = newTemp(elemType, "");
        emitCopy(elemVal, rawElem, elemType, stmt.loc);
    }

    if (!stmt.forIsDestructure) {
        uint32_t varLirId = newTemp(stmt.varType, stmt.varName);
        if (stmt.varId >= m_hirLocalMap.size()) {
            m_hirLocalMap.resize(stmt.varId + 1, INVALID_LIR_ID);
        }
        m_hirLocalMap[stmt.varId] = varLirId;
        emitCopy(varLirId, elemVal, elemType, stmt.loc);
    } else {
        lowerDestructure(true, stmt.destructureItems, elemVal, stmt.loc);
    }

    m_loopStack.push_back(LoopTargets{stmt.loopId, stepBB, exitBB, false, nullptr, INVALID_LIR_ID, m_deferStack.size()});
    lowerBlock(*stmt.body, stmt.loopId);
    if (isCurrentOpen()) {
        terminateJump(stepBB, stmt.loc);
    }
    m_loopStack.pop_back();

    switchToBlock(stepBB);
    uint32_t one = newTemp(m_hir->types.intType(), "");
    LirInst c1{LirOp::ConstInt, stmt.loc, m_hir->types.intType(), INVALID_TYPE_ID, one};
    c1.immU64 = 1ULL;
    emit(std::move(c1));
    uint32_t nextIdx = newTemp(m_hir->types.intType(), "");
    emit(LirInst{LirOp::Add, stmt.loc, m_hir->types.intType(), INVALID_TYPE_ID, nextIdx, idx, one});
    emitCopy(idx, nextIdx, m_hir->types.intType(), stmt.loc);
    terminateJump(condBB, stmt.loc);

    switchToBlock(exitBB);
}

void Lowering::lowerForBuiltinArrayStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType) {
    uint32_t len = newTemp(m_hir->types.intType(), "_arr_len");
    emit(LirInst{LirOp::RawArrayLen, stmt.loc, m_hir->types.intType(), iterType, len, iterVal});

    uint32_t start = newTemp(m_hir->types.intType(), "");
    LirInst z{LirOp::ConstInt, stmt.loc, m_hir->types.intType(), INVALID_TYPE_ID, start};
    z.immU64 = 0ULL;
    emit(std::move(z));

    emitRawArrayRangeForLoop(stmt, iterVal, iterType, start, len, "for_barr");
}

void Lowering::lowerForIndexedSliceStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType) {
    const TypeInfo& sti = m_hir->types.get(iterType);
    TypeId bufType = sti.fields[0].type;
    uint32_t buf = newTemp(bufType, "_slice_buf");
    LirInst getBuf;
    getBuf.op = LirOp::FieldGet;
    getBuf.loc = stmt.loc;
    getBuf.type = bufType;
    getBuf.srcType = iterType;
    getBuf.dst = buf;
    getBuf.lhs = iterVal;
    getBuf.targetId = 0u;
    emit(std::move(getBuf));

    uint32_t start = newTemp(m_hir->types.intType(), "_slice_start");
    LirInst getStart;
    getStart.op = LirOp::FieldGet;
    getStart.loc = stmt.loc;
    getStart.type = m_hir->types.intType();
    getStart.srcType = iterType;
    getStart.dst = start;
    getStart.lhs = iterVal;
    getStart.targetId = 1u;
    emit(std::move(getStart));

    uint32_t len = newTemp(m_hir->types.intType(), "_slice_len");
    LirInst getLen;
    getLen.op = LirOp::FieldGet;
    getLen.loc = stmt.loc;
    getLen.type = m_hir->types.intType();
    getLen.srcType = iterType;
    getLen.dst = len;
    getLen.lhs = iterVal;
    getLen.targetId = 2u;
    emit(std::move(getLen));

    uint32_t end = newTemp(m_hir->types.intType(), "_slice_end");
    emit(LirInst{LirOp::Add, stmt.loc, m_hir->types.intType(), INVALID_TYPE_ID, end, start, len});

    emitRawArrayRangeForLoop(stmt, buf, bufType, start, end, "for_slice");
}

void Lowering::lowerForArrayListStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType) {
    (void)iterType;
    TypeId elemType = stmt.forElemType;
    uint32_t sizeFnLir = m_hirFuncToLirId[stmt.forListSizeGetterFn];
    uint32_t getFnLir = m_hirFuncToLirId[stmt.forListGetFn];
    TypeId physElemType = m_hir->functions[stmt.forListGetFn].returnType;

    uint32_t idx = newTemp(m_hir->types.intType(), "");
    LirInst z;
    z.op = LirOp::ConstInt;
    z.loc = stmt.loc;
    z.type = m_hir->types.intType();
    z.dst = idx;
    z.immU64 = 0ULL;
    emit(std::move(z));

    uint32_t condBB = newBlock("for_list_cond");
    uint32_t bodyBB = newBlock("for_list_body");
    uint32_t stepBB = newBlock("for_list_step");
    uint32_t exitBB = newBlock("for_list_exit");

    terminateJump(condBB, stmt.loc);
    switchToBlock(condBB);
    uint32_t len = newTemp(m_hir->types.intType(), "");
    LirInst sc{LirOp::Call, stmt.loc, m_hir->types.intType(), INVALID_TYPE_ID, len};
    sc.targetId = sizeFnLir;
    sc.args = {iterVal};
    emit(std::move(sc));
    uint32_t cond = newTemp(m_hir->types.booleanType(), "");
    emit(LirInst{LirOp::Lt, stmt.loc, m_hir->types.intType(), INVALID_TYPE_ID, cond, idx, len});
    terminateBranch(cond, bodyBB, exitBB, stmt.loc);

    switchToBlock(bodyBB);
    bool hasElem = (physElemType != m_hir->types.unitType() && physElemType != m_hir->types.nothingType());
    uint32_t rawElem = hasElem ? newTemp(physElemType, "") : INVALID_LIR_ID;
    LirInst gc{LirOp::Call, stmt.loc, physElemType, INVALID_TYPE_ID, rawElem};
    gc.targetId = getFnLir;
    gc.args = {iterVal, idx};
    emit(std::move(gc));
    if (!hasElem && elemType == m_hir->types.unitType()) {
        rawElem = newTemp(elemType, "");
        emit(LirInst{LirOp::ZeroInit, stmt.loc, elemType, INVALID_TYPE_ID, rawElem});
        physElemType = elemType;
    }
    uint32_t elemVal = rawElem;
    if (elemType != physElemType) {
        elemVal = newTemp(elemType, "");
        emitCopy(elemVal, rawElem, elemType, stmt.loc);
    }

    if (!stmt.forIsDestructure) {
        uint32_t varLirId = newTemp(stmt.varType, stmt.varName);
        if (stmt.varId >= m_hirLocalMap.size()) {
            m_hirLocalMap.resize(stmt.varId + 1, INVALID_LIR_ID);
        }
        m_hirLocalMap[stmt.varId] = varLirId;
        emitCopy(varLirId, elemVal, elemType, stmt.loc);
    } else {
        lowerDestructure(true, stmt.destructureItems, elemVal, stmt.loc);
    }

    m_loopStack.push_back(LoopTargets{stmt.loopId, stepBB, exitBB, false, nullptr, INVALID_LIR_ID, m_deferStack.size()});
    lowerBlock(*stmt.body, stmt.loopId);
    if (isCurrentOpen()) {
        terminateJump(stepBB, stmt.loc);
    }
    m_loopStack.pop_back();

    switchToBlock(stepBB);
    uint32_t one = newTemp(m_hir->types.intType(), "");
    LirInst c1{LirOp::ConstInt, stmt.loc, m_hir->types.intType(), INVALID_TYPE_ID, one};
    c1.immU64 = 1ULL;
    emit(std::move(c1));
    uint32_t nextIdx = newTemp(m_hir->types.intType(), "");
    emit(LirInst{LirOp::Add, stmt.loc, m_hir->types.intType(), INVALID_TYPE_ID, nextIdx, idx, one});
    emitCopy(idx, nextIdx, m_hir->types.intType(), stmt.loc);
    terminateJump(condBB, stmt.loc);

    switchToBlock(exitBB);
}

void Lowering::lowerForStringStmt(const HirStmt& stmt, uint32_t iterVal) {
    uint32_t cursor = newTemp(m_hir->types.intType(), "");
    LirInst z{LirOp::ConstInt, stmt.loc, m_hir->types.intType(), INVALID_TYPE_ID, cursor};
    z.immU64 = 0ULL;
    emit(std::move(z));

    uint32_t chOut = newTemp(m_hir->types.charType(), "");
    uint32_t condBB = newBlock("for_str_cond");
    uint32_t bodyBB = newBlock("for_str_body");
    uint32_t exitBB = newBlock("for_str_exit");

    terminateJump(condBB, stmt.loc);
    switchToBlock(condBB);
    uint32_t hasNext = newTemp(m_hir->types.booleanType(), "");
    LirInst dec;
    dec.op = LirOp::StrDecodeNext;
    dec.loc = stmt.loc;
    dec.type = m_hir->types.charType();
    dec.dst = hasNext;
    dec.lhs = iterVal;
    dec.rhs = cursor;
    dec.targetId = chOut;
    emit(std::move(dec));
    terminateBranch(hasNext, bodyBB, exitBB, stmt.loc);

    switchToBlock(bodyBB);
    uint32_t varLirId = newTemp(stmt.varType, stmt.varName);
    if (stmt.varId >= m_hirLocalMap.size()) {
        m_hirLocalMap.resize(stmt.varId + 1, INVALID_LIR_ID);
    }
    m_hirLocalMap[stmt.varId] = varLirId;
    emitCopy(varLirId, chOut, m_hir->types.charType(), stmt.loc);

    m_loopStack.push_back(LoopTargets{stmt.loopId, condBB, exitBB, false, nullptr, INVALID_LIR_ID, m_deferStack.size()});
    lowerBlock(*stmt.body, stmt.loopId);
    if (isCurrentOpen()) {
        terminateJump(condBB, stmt.loc);
    }
    m_loopStack.pop_back();

    switchToBlock(exitBB);
}

void Lowering::lowerForIteratorStmt(const HirStmt& stmt, uint32_t iterVal, TypeId iterType) {
    // 结构化迭代：val it = expr.iterator(); while (it.hasNext()) { val x = it.next(); ... }
    uint32_t itObj = newTemp(stmt.forIterObjType, "iter");
    if (stmt.forIteratorVirtual) {
        LirInst vc;
        vc.op = LirOp::VCall;
        vc.loc = stmt.loc;
        vc.type = stmt.forIterObjType;
        vc.srcType = iterType;
        vc.dst = itObj;
        vc.lhs = iterVal;
        vc.immU64 = stmt.forIteratorIfaceHash;
        vc.targetId = stmt.forIteratorSlotIdx;
        vc.args = {iterVal};
        emit(std::move(vc));
    } else {
        LirInst call;
        call.op = LirOp::Call;
        call.loc = stmt.loc;
        call.type = stmt.forIterObjType;
        call.dst = itObj;
        call.targetId = m_hirFuncToLirId[stmt.forIteratorFn];
        call.args = {iterVal};
        emit(std::move(call));
    }

    uint32_t condBB = newBlock("for_it_cond");
    uint32_t bodyBB = newBlock("for_it_body");
    uint32_t exitBB = newBlock("for_it_exit");

    terminateJump(condBB, stmt.loc);
    switchToBlock(condBB);
    uint32_t hasNext = newTemp(m_hir->types.booleanType(), "");
    if (stmt.forHasNextVirtual) {
        LirInst vc;
        vc.op = LirOp::VCall;
        vc.loc = stmt.loc;
        vc.type = m_hir->types.booleanType();
        vc.srcType = stmt.forIterObjType;
        vc.dst = hasNext;
        vc.lhs = itObj;
        vc.immU64 = stmt.forHasNextIfaceHash;
        vc.targetId = stmt.forHasNextSlotIdx;
        vc.args = {itObj};
        emit(std::move(vc));
    } else {
        LirInst call;
        call.op = LirOp::Call;
        call.loc = stmt.loc;
        call.type = m_hir->types.booleanType();
        call.dst = hasNext;
        call.targetId = m_hirFuncToLirId[stmt.forHasNextFn];
        call.args = {itObj};
        emit(std::move(call));
    }
    terminateBranch(hasNext, bodyBB, exitBB, stmt.loc);

    switchToBlock(bodyBB);
    bool hasElemVal = (stmt.forElemType != m_hir->types.unitType() && stmt.forElemType != m_hir->types.nothingType());
    uint32_t elemVal = hasElemVal ? newTemp(stmt.forElemType, "") : INVALID_LIR_ID;
    if (stmt.forNextVirtual) {
        LirInst vc;
        vc.op = LirOp::VCall;
        vc.loc = stmt.loc;
        vc.type = stmt.forElemType;
        vc.srcType = stmt.forIterObjType;
        vc.dst = elemVal;
        vc.lhs = itObj;
        vc.immU64 = stmt.forNextIfaceHash;
        vc.targetId = stmt.forNextSlotIdx;
        vc.args = {itObj};
        emit(std::move(vc));
    } else {
        LirInst call;
        call.op = LirOp::Call;
        call.loc = stmt.loc;
        call.type = stmt.forElemType;
        call.dst = elemVal;
        call.targetId = m_hirFuncToLirId[stmt.forNextFn];
        call.firstArgMutatingRef = stmt.forNextIsMutating;
        call.args = {itObj};
        emit(std::move(call));
    }
    if (!hasElemVal && stmt.forElemType == m_hir->types.unitType()) {
        elemVal = newTemp(stmt.forElemType, "");
        emit(LirInst{LirOp::ZeroInit, stmt.loc, stmt.forElemType, INVALID_TYPE_ID, elemVal});
    }

    if (!stmt.forIsDestructure) {
        uint32_t varLirId = newTemp(stmt.varType, stmt.varName);
        if (stmt.varId >= m_hirLocalMap.size()) {
            m_hirLocalMap.resize(stmt.varId + 1, INVALID_LIR_ID);
        }
        m_hirLocalMap[stmt.varId] = varLirId;
        emitCopy(varLirId, elemVal, stmt.varType, stmt.loc);
    } else {
        lowerDestructure(true, stmt.destructureItems, elemVal, stmt.loc);
    }

    m_loopStack.push_back(LoopTargets{stmt.loopId, condBB, exitBB, false, nullptr, INVALID_LIR_ID, m_deferStack.size()});
    lowerBlock(*stmt.body, stmt.loopId);
    if (isCurrentOpen()) {
        terminateJump(condBB, stmt.loc);
    }
    m_loopStack.pop_back();

    switchToBlock(exitBB);
}

void Lowering::lowerForStmt(const HirStmt& stmt) {
    uint32_t iterVal = lowerExpr(*stmt.iterable);
    if (!isCurrentOpen() || iterVal == INVALID_LIR_ID) {
        return;
    }
    TypeId iterType = stmt.iterable->type;
    TypeKind ik = m_hir->types.get(iterType).kind;

    if (ik == TypeKind::Range) {
        lowerForRangeStmt(stmt, iterVal, iterType);
    } else if (ik == TypeKind::InlineArray) {
        lowerForArrayStmt(stmt, iterVal, iterType);
    } else if (stmt.forIsIndexedArray) {
        lowerForBuiltinArrayStmt(stmt, iterVal, iterType);
    } else if (stmt.forIsIndexedSlice) {
        lowerForIndexedSliceStmt(stmt, iterVal, iterType);
    } else if (stmt.forIsIndexedList) {
        lowerForArrayListStmt(stmt, iterVal, iterType);
    } else if (ik == TypeKind::String) {
        lowerForStringStmt(stmt, iterVal);
    } else if (stmt.forIsIterator) {
        lowerForIteratorStmt(stmt, iterVal, iterType);
    }
}

void Lowering::lowerStmt(const HirStmt& stmt) {
    if (!isCurrentOpen()) {
        return;
    }
    switch (stmt.kind) {
    case HirStmt::Kind::VarDecl:
        lowerVarDeclStmt(stmt);
        break;
    case HirStmt::Kind::DestructureDecl:
        lowerDestructureDeclStmt(stmt);
        break;
    case HirStmt::Kind::Assign:
        lowerAssignStmt(stmt);
        break;
    case HirStmt::Kind::IncDec:
        lowerIncDecStmt(stmt);
        break;
    case HirStmt::Kind::While:
        lowerWhileStmt(stmt);
        break;
    case HirStmt::Kind::DoWhile:
        lowerDoWhileStmt(stmt);
        break;
    case HirStmt::Kind::For:
        lowerForStmt(stmt);
        break;
    case HirStmt::Kind::Defer:
        if (!m_deferStack.empty() && stmt.body) {
            m_deferStack.back().activeDefers.push_back(stmt.body.get());
        }
        break;
    case HirStmt::Kind::LocalFunc:
        if (stmt.localFunc) {
            lowerLocalFunc(*stmt.localFunc);
        }
        break;
    case HirStmt::Kind::Expr:
        if (stmt.expr) {
            lowerExpr(*stmt.expr);
        }
        break;
    }
}

uint32_t Lowering::lowerShortCircuit(const HirExpr& expr) {
    uint32_t res = newTemp(m_hir->types.booleanType(), "");
    uint32_t lhsVal = lowerExpr(*expr.lhs);
    if (!isCurrentOpen() || lhsVal == INVALID_LIR_ID) {
        return INVALID_LIR_ID;
    }

    uint32_t rhsBB = newBlock(expr.binaryOp == HirBinaryOp::And ? "and_rhs" : "or_rhs");
    uint32_t shortBB = newBlock(expr.binaryOp == HirBinaryOp::And ? "and_false" : "or_true");
    uint32_t mergeBB = newBlock("sc_merge");

    if (expr.binaryOp == HirBinaryOp::And) {
        terminateBranch(lhsVal, rhsBB, shortBB, expr.loc);
    } else {
        terminateBranch(lhsVal, shortBB, rhsBB, expr.loc);
    }

    switchToBlock(shortBB);
    LirInst shortConst;
    shortConst.op = LirOp::ConstBool;
    shortConst.loc = expr.loc;
    shortConst.type = m_hir->types.booleanType();
    shortConst.dst = res;
    shortConst.immBool = (expr.binaryOp == HirBinaryOp::Or);
    emit(std::move(shortConst));
    terminateJump(mergeBB, expr.loc);

    switchToBlock(rhsBB);
    uint32_t rhsVal = lowerExpr(*expr.rhs);
    if (isCurrentOpen() && rhsVal != INVALID_LIR_ID) {
        emitCopy(res, rhsVal, m_hir->types.booleanType(), expr.loc);
        terminateJump(mergeBB, expr.loc);
    }

    switchToBlock(mergeBB);
    return res;
}

uint32_t Lowering::lowerIf(const HirExpr& expr) {
    uint32_t condVal = lowerExpr(*expr.cond);
    if (!isCurrentOpen() || condVal == INVALID_LIR_ID) {
        return INVALID_LIR_ID;
    }

    bool producesValue = expr.type != m_hir->types.unitType() && expr.type != m_hir->types.nothingType();
    uint32_t res = producesValue ? newTemp(expr.type, "") : INVALID_LIR_ID;

    uint32_t thenBB = newBlock("if_then");
    if (!expr.elseBranch) {
        uint32_t endBB = newBlock("if_end");
        terminateBranch(condVal, thenBB, endBB, expr.loc);
        switchToBlock(thenBB);
        lowerExpr(*expr.thenBranch);
        if (isCurrentOpen()) {
            terminateJump(endBB, expr.loc);
        }
        switchToBlock(endBB);
        return INVALID_LIR_ID;
    }

    uint32_t elseBB = newBlock("if_else");
    uint32_t mergeBB = newBlock("if_merge");
    terminateBranch(condVal, thenBB, elseBB, expr.loc);

    bool reachesMerge = false;
    switchToBlock(thenBB);
    uint32_t thenVal = lowerExpr(*expr.thenBranch);
    if (isCurrentOpen()) {
        if (producesValue && thenVal != INVALID_LIR_ID) {
            emitCopy(res, thenVal, expr.type, expr.thenBranch->loc);
        }
        terminateJump(mergeBB, expr.loc);
        reachesMerge = true;
    }

    switchToBlock(elseBB);
    uint32_t elseVal = lowerExpr(*expr.elseBranch);
    if (isCurrentOpen()) {
        if (producesValue && elseVal != INVALID_LIR_ID) {
            emitCopy(res, elseVal, expr.type, expr.elseBranch->loc);
        }
        terminateJump(mergeBB, expr.loc);
        reachesMerge = true;
    }

    if (reachesMerge) {
        switchToBlock(mergeBB);
        return res;
    }
    m_curBlock = INVALID_LIR_ID;
    return INVALID_LIR_ID;
}

uint32_t Lowering::lowerWhen(const HirExpr& expr) {
    uint32_t subjLocal = INVALID_LIR_ID;
    TypeId subjType = INVALID_TYPE_ID;
    if (expr.hasWhenSubject && expr.whenSubject) {
        subjLocal = lowerExpr(*expr.whenSubject);
        if (!isCurrentOpen() || subjLocal == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        subjType = expr.whenSubject->type;
        if (expr.hasWhenSubjectVal) {
            uint32_t boundLocal = newTemp(subjType, "when_val");
            if (expr.whenSubjectLocalId >= m_hirLocalMap.size()) {
                m_hirLocalMap.resize(expr.whenSubjectLocalId + 1, INVALID_LIR_ID);
            }
            m_hirLocalMap[expr.whenSubjectLocalId] = boundLocal;
            emitCopy(boundLocal, subjLocal, subjType, expr.loc);
            subjLocal = boundLocal;
        }
    }

    bool producesValue = expr.type != m_hir->types.unitType() && expr.type != m_hir->types.nothingType();
    uint32_t res = producesValue ? newTemp(expr.type, "") : INVALID_LIR_ID;
    uint32_t mergeBB = newBlock("when_merge");
    bool reachesMerge = false;

    for (size_t ei = 0; ei < expr.whenEntries.size(); ++ei) {
        if (!isCurrentOpen()) {
            break;
        }
        const auto& entry = expr.whenEntries[ei];
        if (entry.isElse) {
            uint32_t val = lowerExpr(*entry.body);
            if (isCurrentOpen()) {
                if (producesValue && val != INVALID_LIR_ID) {
                    emitCopy(res, val, expr.type, entry.body->loc);
                }
                terminateJump(mergeBB, entry.loc);
                reachesMerge = true;
            }
            continue;
        }

        uint32_t bodyBB = newBlock("when_arm");
        uint32_t nextEntryBB = newBlock("when_next");

        for (size_t ci = 0; ci < entry.conditions.size(); ++ci) {
            if (!isCurrentOpen()) {
                break;
            }
            const auto& c = entry.conditions[ci];
            uint32_t condVal = INVALID_LIR_ID;
            if (c.kind == HirWhenCondition::Kind::IsType || c.kind == HirWhenCondition::Kind::NotIsType) {
                condVal = lowerTypeCheckValue(subjLocal, subjType, c.targetType, c.enumVariantOrdinal, (c.kind == HirWhenCondition::Kind::NotIsType), c.loc, c.expr.get(), c.witnessSiteNullable);
            } else if (c.kind == HirWhenCondition::Kind::Expr) {
                uint32_t cExprVal = lowerExpr(*c.expr);
                if (!isCurrentOpen() || cExprVal == INVALID_LIR_ID) {
                    break;
                }
                if (expr.hasWhenSubject) {
                    condVal = lowerEquals(subjLocal, cExprVal, subjType, c.loc);
                } else {
                    condVal = cExprVal;
                }
            } else {
                uint32_t rangeVal = lowerExpr(*c.expr);
                if (!isCurrentOpen() || rangeVal == INVALID_LIR_ID) {
                    break;
                }
                TypeId contType = c.expr->type;
                uint32_t inRes = newTemp(m_hir->types.booleanType(), "");
                if (m_hir->types.get(contType).kind == TypeKind::Range) {
                    LirInst rc{LirOp::RangeContains, c.loc, contType, subjType, inRes, subjLocal, rangeVal};
                    emit(std::move(rc));
                } else {
                    uint32_t arrLen = m_hir->types.get(contType).arrayLen;
                    uint32_t idx = newTemp(m_hir->types.intType(), "");
                    LirInst zi{LirOp::ConstInt, c.loc, m_hir->types.intType(), INVALID_TYPE_ID, idx};
                    emit(std::move(zi));
                    LirInst fi{LirOp::ConstBool, c.loc, m_hir->types.booleanType(), INVALID_TYPE_ID, inRes};
                    fi.immBool = false;
                    emit(std::move(fi));
                    uint32_t loopC = newBlock("when_in_cond");
                    uint32_t loopB = newBlock("when_in_body");
                    uint32_t loopE = newBlock("when_in_end");
                    terminateJump(loopC, c.loc);
                    switchToBlock(loopC);
                    uint32_t lenC = newTemp(m_hir->types.intType(), "");
                    LirInst lc{LirOp::ConstInt, c.loc, m_hir->types.intType(), INVALID_TYPE_ID, lenC};
                    lc.immU64 = arrLen;
                    emit(std::move(lc));
                    uint32_t hasMore = newTemp(m_hir->types.booleanType(), "");
                    emit(LirInst{LirOp::Lt, c.loc, m_hir->types.intType(), INVALID_TYPE_ID, hasMore, idx, lenC});
                    terminateBranch(hasMore, loopB, loopE, c.loc);
                    switchToBlock(loopB);
                    uint32_t el = newTemp(subjType, "");
                    LirInst ag{LirOp::ArrayGet, c.loc, subjType, contType, el, rangeVal, idx};
                    emit(std::move(ag));
                    uint32_t eqEl = lowerEquals(subjLocal, el, subjType, c.loc);
                    uint32_t hitBB = newBlock("when_in_hit");
                    uint32_t stepBB = newBlock("when_in_step");
                    terminateBranch(eqEl, hitBB, stepBB, c.loc);
                    switchToBlock(hitBB);
                    LirInst tb{LirOp::ConstBool, c.loc, m_hir->types.booleanType(), INVALID_TYPE_ID, inRes};
                    tb.immBool = true;
                    emit(std::move(tb));
                    terminateJump(loopE, c.loc);
                    switchToBlock(stepBB);
                    uint32_t one = newTemp(m_hir->types.intType(), "");
                    LirInst o1{LirOp::ConstInt, c.loc, m_hir->types.intType(), INVALID_TYPE_ID, one};
                    o1.immU64 = 1ULL;
                    emit(std::move(o1));
                    uint32_t nxt = newTemp(m_hir->types.intType(), "");
                    emit(LirInst{LirOp::Add, c.loc, m_hir->types.intType(), INVALID_TYPE_ID, nxt, idx, one});
                    emitCopy(idx, nxt, m_hir->types.intType(), c.loc);
                    terminateJump(loopC, c.loc);
                    switchToBlock(loopE);
                }
                if (c.kind == HirWhenCondition::Kind::NotInRange) {
                    uint32_t neg = newTemp(m_hir->types.booleanType(), "");
                    emit(LirInst{LirOp::Not, c.loc, m_hir->types.booleanType(), INVALID_TYPE_ID, neg, inRes});
                    condVal = neg;
                } else {
                    condVal = inRes;
                }
            }

            if (ci + 1 < entry.conditions.size()) {
                uint32_t nextCondBB = newBlock("when_cond");
                terminateBranch(condVal, bodyBB, nextCondBB, c.loc);
                switchToBlock(nextCondBB);
            } else {
                terminateBranch(condVal, bodyBB, nextEntryBB, c.loc);
            }
        }

        switchToBlock(bodyBB);
        uint32_t armVal = lowerExpr(*entry.body);
        if (isCurrentOpen()) {
            if (producesValue && armVal != INVALID_LIR_ID) {
                emitCopy(res, armVal, expr.type, entry.body->loc);
            }
            terminateJump(mergeBB, entry.loc);
            reachesMerge = true;
        }
        switchToBlock(nextEntryBB);
    }

    if (isCurrentOpen()) {
        terminateJump(mergeBB, expr.loc);
        reachesMerge = true;
    }

    if (reachesMerge) {
        switchToBlock(mergeBB);
        return res;
    }
    m_curBlock = INVALID_LIR_ID;
    return INVALID_LIR_ID;
}

uint32_t Lowering::lowerBlock(const HirExpr& expr, uint32_t loopIdForScope) {
    size_t scopeIdx = m_deferStack.size();
    m_deferStack.push_back(DeferScope{loopIdForScope, {}});

    for (const auto& s : expr.stmts) {
        if (!isCurrentOpen()) {
            break;
        }
        lowerStmt(*s);
    }

    uint32_t res = INVALID_LIR_ID;
    if (isCurrentOpen() && expr.tailExpr) {
        uint32_t tailVal = lowerExpr(*expr.tailExpr);
        if (isCurrentOpen() && tailVal != INVALID_LIR_ID && expr.type != m_hir->types.unitType() && expr.type != m_hir->types.nothingType()) {
            res = newTemp(expr.type, "");
            emitCopy(res, tailVal, expr.type, expr.tailExpr->loc);
        } else {
            res = tailVal;
        }
    }

    if (isCurrentOpen()) {
        runSingleScopeDefers(scopeIdx);
    }
    m_deferStack.pop_back();
    return res;
}

uint32_t Lowering::lowerEquals(uint32_t lhsLocal, uint32_t rhsLocal, TypeId type, const SourceLoc& loc) {
    uint32_t dst = newTemp(m_hir->types.booleanType(), "");
    TypeKind tk = m_hir->types.get(type).kind;
    if (tk == TypeKind::NullableNothing) {
        LirInst inst{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst};
        inst.immBool = true;
        emit(std::move(inst));
        return dst;
    }
    if (m_hir->types.isNullable(type)) {
        if (m_hir->types.isNullableValue(type)) {
            TypeId elemType = m_hir->types.unwrapNullable(type);
            uint32_t h1 = newTemp(m_hir->types.booleanType(), "");
            uint32_t h2 = newTemp(m_hir->types.booleanType(), "");
            emit(LirInst{LirOp::NullableGetHas, loc, m_hir->types.booleanType(), type, h1, lhsLocal});
            emit(LirInst{LirOp::NullableGetHas, loc, m_hir->types.booleanType(), type, h2, rhsLocal});
            uint32_t sameHas = newTemp(m_hir->types.booleanType(), "");
            emit(LirInst{LirOp::Eq, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, sameHas, h1, h2});

            uint32_t bothHasBB = newBlock("nulleq_samehas");
            uint32_t diffBB = newBlock("nulleq_diff");
            uint32_t nonNullBB = newBlock("nulleq_val");
            uint32_t bothNullBB = newBlock("nulleq_bothnull");
            uint32_t mergeBB = newBlock("nulleq_merge");
            terminateBranch(sameHas, bothHasBB, diffBB, loc);

            switchToBlock(diffBB);
            LirInst fb{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst};
            fb.immBool = false;
            emit(std::move(fb));
            terminateJump(mergeBB, loc);

            switchToBlock(bothHasBB);
            terminateBranch(h1, nonNullBB, bothNullBB, loc);

            switchToBlock(bothNullBB);
            LirInst tb{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst};
            tb.immBool = true;
            emit(std::move(tb));
            terminateJump(mergeBB, loc);

            switchToBlock(nonNullBB);
            if (elemType == m_hir->types.unitType()) {
                LirInst tb2{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst};
                tb2.immBool = true;
                emit(std::move(tb2));
            } else {
                uint32_t v1 = newTemp(elemType, "");
                uint32_t v2 = newTemp(elemType, "");
                emit(LirInst{LirOp::NullableGetVal, loc, elemType, type, v1, lhsLocal});
                emit(LirInst{LirOp::NullableGetVal, loc, elemType, type, v2, rhsLocal});
                uint32_t eqV = lowerEquals(v1, v2, elemType, loc);
                if (isCurrentOpen()) {
                    emitCopy(dst, eqV, m_hir->types.booleanType(), loc);
                }
            }
            if (isCurrentOpen()) {
                terminateJump(mergeBB, loc);
            }
            switchToBlock(mergeBB);
            return dst;
        }
        TypeId elemType = m_hir->types.unwrapNullable(type);
        TypeKind ek = m_hir->types.get(elemType).kind;
        if (ek == TypeKind::AnyRef || ek == TypeKind::Interface || ek == TypeKind::Function) {
            emit(LirInst{LirOp::AnyEq, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst, lhsLocal, rhsLocal});
            return dst;
        }
        if (ek == TypeKind::String) {
            emit(LirInst{LirOp::StrEq, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst, lhsLocal, rhsLocal});
            return dst;
        }
        uint32_t samePtr = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::RefEq, loc, m_hir->types.booleanType(), type, samePtr, lhsLocal, rhsLocal});
        uint32_t hitSameBB = newBlock("req_same");
        uint32_t checkNullBB = newBlock("req_chknull");
        uint32_t nonNullBB = newBlock("req_call");
        uint32_t diffNullBB = newBlock("req_diff");
        uint32_t mergeBB = newBlock("req_merge");
        terminateBranch(samePtr, hitSameBB, checkNullBB, loc);

        switchToBlock(hitSameBB);
        LirInst tb{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst};
        tb.immBool = true;
        emit(std::move(tb));
        terminateJump(mergeBB, loc);

        switchToBlock(checkNullBB);
        uint32_t nullTmp = newTemp(type, "");
        emit(LirInst{LirOp::ZeroInit, loc, type, INVALID_TYPE_ID, nullTmp});
        uint32_t lNull = newTemp(m_hir->types.booleanType(), "");
        uint32_t rNull = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::RefEq, loc, m_hir->types.booleanType(), type, lNull, lhsLocal, nullTmp});
        emit(LirInst{LirOp::RefEq, loc, m_hir->types.booleanType(), type, rNull, rhsLocal, nullTmp});
        uint32_t eitherNullBB = newBlock("req_ornull");
        terminateBranch(lNull, diffNullBB, eitherNullBB, loc);

        switchToBlock(eitherNullBB);
        terminateBranch(rNull, diffNullBB, nonNullBB, loc);

        switchToBlock(diffNullBB);
        LirInst fb{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst};
        fb.immBool = false;
        emit(std::move(fb));
        terminateJump(mergeBB, loc);

        switchToBlock(nonNullBB);
        uint32_t eqInner = lowerEquals(lhsLocal, rhsLocal, elemType, loc);
        if (isCurrentOpen()) {
            emitCopy(dst, eqInner, m_hir->types.booleanType(), loc);
            terminateJump(mergeBB, loc);
        }
        switchToBlock(mergeBB);
        return dst;
    }
    if (tk == TypeKind::String) {
        LirInst inst{LirOp::StrEq, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst, lhsLocal, rhsLocal};
        emit(std::move(inst));
        return dst;
    }
    if (tk == TypeKind::Unit) {
        LirInst inst{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst};
        inst.immBool = true;
        emit(std::move(inst));
        return dst;
    }
    if (tk == TypeKind::NativeHandle) {
        emit(LirInst{LirOp::RefEq, loc, m_hir->types.booleanType(), type, dst, lhsLocal, rhsLocal});
        return dst;
    }
    if (tk == TypeKind::AnyRef || tk == TypeKind::Interface || tk == TypeKind::Function) {
        emit(LirInst{LirOp::AnyEq, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst, lhsLocal, rhsLocal});
        return dst;
    }
    if (tk == TypeKind::Struct || tk == TypeKind::Class || tk == TypeKind::Enum) {
        TypeId canonType = m_hir->types.canonicalOf(type);
        std::string eqName = m_hir->types.get(canonType).mangleName + ".equals";
        for (const auto& hf : m_hir->functions) {
            if ((hf.isStructMethod || hf.isClassMethod) && hf.ownerStructType == canonType && hf.name == eqName && hf.params.size() == 2) {
                LirInst call;
                call.op = LirOp::Call;
                call.loc = loc;
                call.type = m_hir->types.booleanType();
                call.dst = dst;
                call.targetId = m_hirFuncToLirId[hf.id];
                call.args = {lhsLocal, rhsLocal};
                emit(std::move(call));
                return dst;
            }
        }
        if (tk == TypeKind::Class) {
            emit(LirInst{LirOp::RefEq, loc, m_hir->types.booleanType(), type, dst, lhsLocal, rhsLocal});
            return dst;
        }
    }
    if (tk == TypeKind::InlineArray) {
        uint32_t arrLen = m_hir->types.get(type).arrayLen;
        TypeId elemType = m_hir->types.get(type).elemType;
        LirInst initTrue{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst};
        initTrue.immBool = true;
        emit(std::move(initTrue));

        uint32_t idx = newTemp(m_hir->types.intType(), "");
        LirInst z{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, idx};
        emit(std::move(z));
        uint32_t lenC = newTemp(m_hir->types.intType(), "");
        LirInst lc{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, lenC};
        lc.immU64 = arrLen;
        emit(std::move(lc));

        uint32_t condBB = newBlock("arreq_cond");
        uint32_t bodyBB = newBlock("arreq_body");
        uint32_t stepBB = newBlock("arreq_step");
        uint32_t neqBB = newBlock("arreq_false");
        uint32_t endBB = newBlock("arreq_end");

        terminateJump(condBB, loc);
        switchToBlock(condBB);
        uint32_t hasMore = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::Lt, loc, m_hir->types.intType(), INVALID_TYPE_ID, hasMore, idx, lenC});
        terminateBranch(hasMore, bodyBB, endBB, loc);

        switchToBlock(bodyBB);
        uint32_t e1 = newTemp(elemType, "");
        uint32_t e2 = newTemp(elemType, "");
        emit(LirInst{LirOp::ArrayGet, loc, elemType, type, e1, lhsLocal, idx});
        emit(LirInst{LirOp::ArrayGet, loc, elemType, type, e2, rhsLocal, idx});
        uint32_t eqEl = lowerEquals(e1, e2, elemType, loc);
        terminateBranch(eqEl, stepBB, neqBB, loc);

        switchToBlock(neqBB);
        LirInst setFalse{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst};
        setFalse.immBool = false;
        emit(std::move(setFalse));
        terminateJump(endBB, loc);

        switchToBlock(stepBB);
        uint32_t one = newTemp(m_hir->types.intType(), "");
        LirInst o1{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, one};
        o1.immU64 = 1ULL;
        emit(std::move(o1));
        uint32_t nxt = newTemp(m_hir->types.intType(), "");
        emit(LirInst{LirOp::Add, loc, m_hir->types.intType(), INVALID_TYPE_ID, nxt, idx, one});
        emitCopy(idx, nxt, m_hir->types.intType(), loc);
        terminateJump(condBB, loc);

        switchToBlock(endBB);
        return dst;
    }

    LirInst inst{LirOp::Eq, loc, type, INVALID_TYPE_ID, dst, lhsLocal, rhsLocal};
    emit(std::move(inst));
    return dst;
}

uint32_t Lowering::lowerHashCode(uint32_t valLocal, TypeId type, const SourceLoc& loc) {
    uint32_t dst = newTemp(m_hir->types.intType(), "");
    TypeKind tk = m_hir->types.get(type).kind;
    if (tk == TypeKind::NullableNothing) {
        emit(LirInst{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, dst});
        return dst;
    }
    if (m_hir->types.isNullable(type)) {
        TypeId elemType = m_hir->types.unwrapNullable(type);
        TypeKind ek = m_hir->types.get(elemType).kind;
        if (ek == TypeKind::AnyRef || ek == TypeKind::Interface || ek == TypeKind::Function) {
            emit(LirInst{LirOp::AnyHash, loc, m_hir->types.intType(), INVALID_TYPE_ID, dst, valLocal});
            return dst;
        }
        uint32_t isNull = lowerIsNullCheck(valLocal, type, loc);
        uint32_t nullBB = newBlock("nhash_null");
        uint32_t someBB = newBlock("nhash_some");
        uint32_t mergeBB = newBlock("nhash_merge");
        terminateBranch(isNull, nullBB, someBB, loc);

        switchToBlock(nullBB);
        emit(LirInst{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, dst});
        terminateJump(mergeBB, loc);

        switchToBlock(someBB);
        if (elemType == m_hir->types.unitType()) {
            emit(LirInst{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, dst});
        } else {
            uint32_t inner = valLocal;
            if (m_hir->types.isNullableValue(type)) {
                inner = newTemp(elemType, "");
                emit(LirInst{LirOp::NullableGetVal, loc, elemType, type, inner, valLocal});
            }
            uint32_t ih = lowerHashCode(inner, elemType, loc);
            if (isCurrentOpen()) {
                emitCopy(dst, ih, m_hir->types.intType(), loc);
            }
        }
        if (isCurrentOpen()) {
            terminateJump(mergeBB, loc);
        }
        switchToBlock(mergeBB);
        return dst;
    }
    if (tk == TypeKind::String) {
        emit(LirInst{LirOp::StrHash, loc, m_hir->types.intType(), INVALID_TYPE_ID, dst, valLocal});
        return dst;
    }
    if (tk == TypeKind::NativeHandle) {
        emit(LirInst{LirOp::ObjIdentityHash, loc, m_hir->types.intType(), type, dst, valLocal});
        return dst;
    }
    if (tk == TypeKind::AnyRef || tk == TypeKind::Interface || tk == TypeKind::Function) {
        emit(LirInst{LirOp::AnyHash, loc, m_hir->types.intType(), INVALID_TYPE_ID, dst, valLocal});
        return dst;
    }
    if (tk == TypeKind::Struct || tk == TypeKind::Class || tk == TypeKind::Enum) {
        TypeId canonType = m_hir->types.canonicalOf(type);
        std::string hName = m_hir->types.get(canonType).mangleName + ".hashCode";
        for (const auto& hf : m_hir->functions) {
            if ((hf.isStructMethod || hf.isClassMethod) && hf.ownerStructType == canonType && hf.name == hName && hf.params.size() == 1) {
                LirInst call;
                call.op = LirOp::Call;
                call.loc = loc;
                call.type = m_hir->types.intType();
                call.dst = dst;
                call.targetId = m_hirFuncToLirId[hf.id];
                call.args = {valLocal};
                emit(std::move(call));
                return dst;
            }
        }
        if (tk == TypeKind::Class) {
            emit(LirInst{LirOp::ObjIdentityHash, loc, m_hir->types.intType(), type, dst, valLocal});
            return dst;
        }
    }
    if (tk == TypeKind::InlineArray) {
        uint32_t arrLen = m_hir->types.get(type).arrayLen;
        TypeId elemType = m_hir->types.get(type).elemType;
        LirInst initOne{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, dst};
        initOne.immU64 = 1ULL;
        emit(std::move(initOne));

        uint32_t idx = newTemp(m_hir->types.intType(), "");
        LirInst z{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, idx};
        emit(std::move(z));
        uint32_t lenC = newTemp(m_hir->types.intType(), "");
        LirInst lc{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, lenC};
        lc.immU64 = arrLen;
        emit(std::move(lc));

        uint32_t condBB = newBlock("arrh_cond");
        uint32_t bodyBB = newBlock("arrh_body");
        uint32_t endBB = newBlock("arrh_end");

        terminateJump(condBB, loc);
        switchToBlock(condBB);
        uint32_t hasMore = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::Lt, loc, m_hir->types.intType(), INVALID_TYPE_ID, hasMore, idx, lenC});
        terminateBranch(hasMore, bodyBB, endBB, loc);

        switchToBlock(bodyBB);
        uint32_t el = newTemp(elemType, "");
        emit(LirInst{LirOp::ArrayGet, loc, elemType, type, el, valLocal, idx});
        uint32_t elHash = lowerHashCode(el, elemType, loc);
        uint32_t c31 = newTemp(m_hir->types.intType(), "");
        LirInst i31{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, c31};
        i31.immU64 = 31ULL;
        emit(std::move(i31));
        uint32_t mul = newTemp(m_hir->types.intType(), "");
        emit(LirInst{LirOp::Mul, loc, m_hir->types.intType(), INVALID_TYPE_ID, mul, dst, c31});
        uint32_t sum = newTemp(m_hir->types.intType(), "");
        emit(LirInst{LirOp::Add, loc, m_hir->types.intType(), INVALID_TYPE_ID, sum, mul, elHash});
        emitCopy(dst, sum, m_hir->types.intType(), loc);

        uint32_t one = newTemp(m_hir->types.intType(), "");
        LirInst o1{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, one};
        o1.immU64 = 1ULL;
        emit(std::move(o1));
        uint32_t nxt = newTemp(m_hir->types.intType(), "");
        emit(LirInst{LirOp::Add, loc, m_hir->types.intType(), INVALID_TYPE_ID, nxt, idx, one});
        emitCopy(idx, nxt, m_hir->types.intType(), loc);
        terminateJump(condBB, loc);

        switchToBlock(endBB);
        return dst;
    }

    emit(LirInst{LirOp::HashScalar, loc, m_hir->types.intType(), type, dst, valLocal});
    return dst;
}

uint32_t Lowering::lowerToString(uint32_t valLocal, TypeId type, const SourceLoc& loc) {
    TypeKind tk = m_hir->types.get(type).kind;
    if (tk == TypeKind::String) {
        return valLocal;
    }
    uint32_t dst = newTemp(m_hir->types.stringType(), "");
    if (tk == TypeKind::NullableNothing) {
        LirInst snull{LirOp::ConstString, loc, m_hir->types.stringType(), INVALID_TYPE_ID, dst};
        snull.immStr = "null";
        emit(std::move(snull));
        return dst;
    }
    if (m_hir->types.isNullable(type)) {
        TypeId elemType = m_hir->types.unwrapNullable(type);
        TypeKind ek = m_hir->types.get(elemType).kind;
        if (ek == TypeKind::AnyRef || ek == TypeKind::Interface || ek == TypeKind::Function) {
            emit(LirInst{LirOp::AnyToString, loc, m_hir->types.stringType(), INVALID_TYPE_ID, dst, valLocal});
            return dst;
        }
        uint32_t isNull = lowerIsNullCheck(valLocal, type, loc);
        uint32_t nullBB = newBlock("nstr_null");
        uint32_t someBB = newBlock("nstr_some");
        uint32_t mergeBB = newBlock("nstr_merge");
        terminateBranch(isNull, nullBB, someBB, loc);

        switchToBlock(nullBB);
        LirInst snull{LirOp::ConstString, loc, m_hir->types.stringType(), INVALID_TYPE_ID, dst};
        snull.immStr = "null";
        emit(std::move(snull));
        terminateJump(mergeBB, loc);

        switchToBlock(someBB);
        uint32_t inner = valLocal;
        if (elemType == m_hir->types.unitType()) {
            inner = INVALID_LIR_ID;
        } else if (m_hir->types.isNullableValue(type)) {
            inner = newTemp(elemType, "");
            emit(LirInst{LirOp::NullableGetVal, loc, elemType, type, inner, valLocal});
        }
        uint32_t istr = lowerToString(inner, elemType, loc);
        if (isCurrentOpen()) {
            emitCopy(dst, istr, m_hir->types.stringType(), loc);
            terminateJump(mergeBB, loc);
        }
        switchToBlock(mergeBB);
        return dst;
    }
    if (tk == TypeKind::NativeHandle) {
        emit(LirInst{LirOp::DefaultToString, loc, m_hir->types.stringType(), type, dst, valLocal});
        return dst;
    }
    if (tk == TypeKind::AnyRef || tk == TypeKind::Interface || tk == TypeKind::Function) {
        emit(LirInst{LirOp::AnyToString, loc, m_hir->types.stringType(), INVALID_TYPE_ID, dst, valLocal});
        return dst;
    }
    if (tk == TypeKind::Struct || tk == TypeKind::Class || tk == TypeKind::Enum) {
        TypeId canonType = m_hir->types.canonicalOf(type);
        std::string tsName = m_hir->types.get(canonType).mangleName + ".toString";
        for (const auto& hf : m_hir->functions) {
            if ((hf.isStructMethod || hf.isClassMethod) && hf.ownerStructType == canonType && hf.name == tsName && hf.params.size() == 1) {
                LirInst call;
                call.op = LirOp::Call;
                call.loc = loc;
                call.type = m_hir->types.stringType();
                call.dst = dst;
                call.targetId = m_hirFuncToLirId[hf.id];
                call.args = {valLocal};
                emit(std::move(call));
                return dst;
            }
        }
        if (tk == TypeKind::Class) {
            emit(LirInst{LirOp::DefaultToString, loc, m_hir->types.stringType(), type, dst, valLocal});
            return dst;
        }
    }
    if (tk == TypeKind::InlineArray) {
        uint32_t arrLen = m_hir->types.get(type).arrayLen;
        TypeId elemType = m_hir->types.get(type).elemType;

        LirInst openBr{LirOp::ConstString, loc, m_hir->types.stringType(), INVALID_TYPE_ID, dst};
        openBr.immStr = "[";
        emit(std::move(openBr));

        uint32_t idx = newTemp(m_hir->types.intType(), "");
        LirInst z{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, idx};
        emit(std::move(z));
        uint32_t lenC = newTemp(m_hir->types.intType(), "");
        LirInst lc{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, lenC};
        lc.immU64 = arrLen;
        emit(std::move(lc));
        uint32_t zeroC = newTemp(m_hir->types.intType(), "");
        LirInst zc{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, zeroC};
        emit(std::move(zc));

        uint32_t condBB = newBlock("arrstr_cond");
        uint32_t bodyBB = newBlock("arrstr_body");
        uint32_t commaBB = newBlock("arrstr_comma");
        uint32_t elemBB = newBlock("arrstr_elem");
        uint32_t endBB = newBlock("arrstr_end");

        terminateJump(condBB, loc);
        switchToBlock(condBB);
        uint32_t hasMore = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::Lt, loc, m_hir->types.intType(), INVALID_TYPE_ID, hasMore, idx, lenC});
        terminateBranch(hasMore, bodyBB, endBB, loc);

        switchToBlock(bodyBB);
        uint32_t needComma = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::Gt, loc, m_hir->types.intType(), INVALID_TYPE_ID, needComma, idx, zeroC});
        terminateBranch(needComma, commaBB, elemBB, loc);

        switchToBlock(commaBB);
        uint32_t sep = newTemp(m_hir->types.stringType(), "");
        LirInst sepI{LirOp::ConstString, loc, m_hir->types.stringType(), INVALID_TYPE_ID, sep};
        sepI.immStr = ", ";
        emit(std::move(sepI));
        uint32_t withSep = newTemp(m_hir->types.stringType(), "");
        emit(LirInst{LirOp::StrConcat, loc, m_hir->types.stringType(), INVALID_TYPE_ID, withSep, dst, sep});
        emitCopy(dst, withSep, m_hir->types.stringType(), loc);
        terminateJump(elemBB, loc);

        switchToBlock(elemBB);
        uint32_t el = newTemp(elemType, "");
        emit(LirInst{LirOp::ArrayGet, loc, elemType, type, el, valLocal, idx});
        uint32_t elStr = lowerToString(el, elemType, loc);
        uint32_t joined = newTemp(m_hir->types.stringType(), "");
        emit(LirInst{LirOp::StrConcat, loc, m_hir->types.stringType(), INVALID_TYPE_ID, joined, dst, elStr});
        emitCopy(dst, joined, m_hir->types.stringType(), loc);

        uint32_t one = newTemp(m_hir->types.intType(), "");
        LirInst o1{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, one};
        o1.immU64 = 1ULL;
        emit(std::move(o1));
        uint32_t nxt = newTemp(m_hir->types.intType(), "");
        emit(LirInst{LirOp::Add, loc, m_hir->types.intType(), INVALID_TYPE_ID, nxt, idx, one});
        emitCopy(idx, nxt, m_hir->types.intType(), loc);
        terminateJump(condBB, loc);

        switchToBlock(endBB);
        uint32_t closeBr = newTemp(m_hir->types.stringType(), "");
        LirInst cb{LirOp::ConstString, loc, m_hir->types.stringType(), INVALID_TYPE_ID, closeBr};
        cb.immStr = "]";
        emit(std::move(cb));
        uint32_t fin = newTemp(m_hir->types.stringType(), "");
        emit(LirInst{LirOp::StrConcat, loc, m_hir->types.stringType(), INVALID_TYPE_ID, fin, dst, closeBr});
        return fin;
    }

    emit(LirInst{LirOp::FmtScalar, loc, m_hir->types.stringType(), type, dst, valLocal});
    return dst;
}

uint32_t Lowering::lowerIsNullCheck(uint32_t srcLocal, TypeId srcType, const SourceLoc& loc) {
    uint32_t dst = newTemp(m_hir->types.booleanType(), "");
    if (srcType == m_hir->types.nullableNothingType()) {
        LirInst tb{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst};
        tb.immBool = true;
        emit(std::move(tb));
        return dst;
    }
    if (m_hir->types.isNullableValue(srcType)) {
        uint32_t has = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::NullableGetHas, loc, m_hir->types.booleanType(), srcType, has, srcLocal});
        emit(LirInst{LirOp::Not, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst, has});
        return dst;
    }
    if (m_hir->types.isReference(srcType)) {
        TypeId anyRef = m_hir->types.anyRefType();
        uint32_t nullTmp = newTemp(anyRef, "");
        emit(LirInst{LirOp::ZeroInit, loc, anyRef, INVALID_TYPE_ID, nullTmp});
        emit(LirInst{LirOp::RefEq, loc, m_hir->types.booleanType(), anyRef, dst, srcLocal, nullTmp});
        return dst;
    }
    LirInst fb{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst};
    fb.immBool = false;
    emit(std::move(fb));
    return dst;
}

uint32_t Lowering::lowerTypeCheckValue(uint32_t srcLocal, TypeId srcType, TypeId targetType, int32_t enumVarOrd, bool isNegated, const SourceLoc& loc, const HirExpr* witnessExpr, bool witnessSiteNullable) {
    uint32_t res = newTemp(m_hir->types.booleanType(), "");
    TypeId targetUnwrapped = m_hir->types.unwrapNullable(targetType);
    bool targetNullable = m_hir->types.isNullable(targetType);

    if (witnessExpr != nullptr) {
        uint32_t wLocal = lowerExpr(*witnessExpr);
        if (!isCurrentOpen() || wLocal == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        if (srcType == m_hir->types.nullableNothingType()) {
            uint32_t nullPtr = newTemp(m_hir->types.anyRefType(), "");
            emit(LirInst{LirOp::ZeroInit, loc, m_hir->types.anyRefType(), INVALID_TYPE_ID, nullPtr});
            srcLocal = nullPtr;
            srcType = m_hir->types.anyRefType();
        }
        uint32_t ok = newTemp(m_hir->types.booleanType(), "");
        LirInst iw{LirOp::IsInstanceWitness, loc, m_hir->types.booleanType(), srcType, ok, srcLocal, wLocal};
        iw.immBool = witnessSiteNullable;
        emit(std::move(iw));
        if (isNegated) {
            emit(LirInst{LirOp::Not, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, res, ok});
            return res;
        }
        return ok;
    }

    if (enumVarOrd >= 0) {
        if (srcType == m_hir->types.nullableNothingType()) {
            LirInst fb{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, res};
            fb.immBool = isNegated;
            emit(std::move(fb));
            return res;
        }
        uint32_t enumLocal = srcLocal;
        TypeId enumType = m_hir->types.unwrapNullable(srcType);
        uint32_t nullBB = INVALID_LIR_ID;
        uint32_t checkBB = INVALID_LIR_ID;
        uint32_t mergeBB = INVALID_LIR_ID;
        if (m_hir->types.isNullableValue(srcType)) {
            uint32_t has = newTemp(m_hir->types.booleanType(), "");
            emit(LirInst{LirOp::NullableGetHas, loc, m_hir->types.booleanType(), srcType, has, srcLocal});
            nullBB = newBlock("evar_null");
            checkBB = newBlock("evar_chk");
            mergeBB = newBlock("evar_merge");
            terminateBranch(has, checkBB, nullBB, loc);

            switchToBlock(nullBB);
            LirInst nb{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, res};
            nb.immBool = isNegated;
            emit(std::move(nb));
            terminateJump(mergeBB, loc);

            switchToBlock(checkBB);
            enumLocal = newTemp(enumType, "");
            emit(LirInst{LirOp::NullableGetVal, loc, enumType, srcType, enumLocal, srcLocal});
        }
        uint32_t tagVal = newTemp(m_hir->types.intType(), "");
        if (m_hir->types.get(enumType).isPayloadEnum) {
            emit(LirInst{LirOp::EnumGetTag, loc, m_hir->types.intType(), enumType, tagVal, enumLocal});
        } else {
            emitCopy(tagVal, enumLocal, m_hir->types.intType(), loc);
        }
        uint32_t ordConst = newTemp(m_hir->types.intType(), "");
        LirInst oc{LirOp::ConstInt, loc, m_hir->types.intType(), INVALID_TYPE_ID, ordConst};
        oc.immU64 = static_cast<uint64_t>(static_cast<uint32_t>(enumVarOrd));
        emit(std::move(oc));
        uint32_t eqRes = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{isNegated ? LirOp::Ne : LirOp::Eq, loc, m_hir->types.intType(), INVALID_TYPE_ID, eqRes, tagVal, ordConst});
        if (mergeBB != INVALID_LIR_ID) {
            emitCopy(res, eqRes, m_hir->types.booleanType(), loc);
            terminateJump(mergeBB, loc);
            switchToBlock(mergeBB);
            return res;
        }
        return eqRes;
    }

    if (srcType == m_hir->types.nullableNothingType()) {
        bool val = targetNullable;
        LirInst cb{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, res};
        cb.immBool = isNegated ? !val : val;
        emit(std::move(cb));
        return res;
    }

    if (m_hir->types.isReference(srcType)) {
        uint32_t ok = newTemp(m_hir->types.booleanType(), "");
        LirInst isInst{LirOp::IsInstance, loc, targetUnwrapped, srcType, ok, srcLocal};
        isInst.immBool = targetNullable;
        emit(std::move(isInst));
        if (isNegated) {
            emit(LirInst{LirOp::Not, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, res, ok});
            return res;
        }
        return ok;
    }

    if (m_hir->types.isNullableValue(srcType) && !targetNullable) {
        uint32_t has = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::NullableGetHas, loc, m_hir->types.booleanType(), srcType, has, srcLocal});
        if (isNegated) {
            emit(LirInst{LirOp::Not, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, res, has});
            return res;
        }
        return has;
    }

    LirInst cb{LirOp::ConstBool, loc, m_hir->types.booleanType(), INVALID_TYPE_ID, res};
    cb.immBool = !isNegated;
    emit(std::move(cb));
    return res;
}

static bool isResultEnumType(const TypeTable& types, TypeId tid, TypeId& outOkType, TypeId& outErrType) {
    if (!types.isValid(tid) || types.isNullable(tid)) {
        return false;
    }
    const TypeInfo& ti = types.get(tid);
    if (ti.kind != TypeKind::Enum || ti.genericBaseName != "Result" || ti.genericDisplayArgs.size() != 2) {
        return false;
    }
    if (ti.enumVariants.size() < 2 || ti.enumVariants[0].name != "Ok" || ti.enumVariants[1].name != "Err") {
        return false;
    }
    outOkType = ti.genericDisplayArgs[0];
    outErrType = ti.genericDisplayArgs[1];
    return types.isValid(outOkType) && types.isValid(outErrType);
}

uint32_t Lowering::lowerSafeMemberOrCall(const HirExpr& expr) {
    TypeId recvType = expr.object->type;
    TypeId resOkT = INVALID_TYPE_ID;
    TypeId resErrT = INVALID_TYPE_ID;
    if (isResultEnumType(m_hir->types, recvType, resOkT, resErrT)) {
        if (expr.safeTempLocalId >= m_hirLocalMap.size()) {
            m_hirLocalMap.resize(expr.safeTempLocalId + 1, INVALID_LIR_ID);
        }
        uint32_t src = lowerExpr(*expr.object);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        const auto& srcTi = m_hir->types.get(recvType);
        const auto& dstTi = m_hir->types.get(expr.type);
        uint32_t res = newTemp(expr.type, "res_safe");
        uint32_t tag = newTemp(m_hir->types.uintType(), "_rtag");
        emit(LirInst{LirOp::EnumGetTag, expr.loc, m_hir->types.uintType(), recvType, tag, src});
        uint32_t zero = newTemp(m_hir->types.uintType(), "");
        LirInst cz{LirOp::ConstInt, expr.loc, m_hir->types.uintType(), INVALID_TYPE_ID, zero};
        cz.immU64 = 0u;
        emit(std::move(cz));
        uint32_t isOk = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::Eq, expr.loc, m_hir->types.booleanType(), m_hir->types.uintType(), isOk, tag, zero});

        uint32_t okBB = newBlock("res_safe_ok");
        uint32_t errBB = newBlock("res_safe_err");
        uint32_t mergeBB = newBlock("res_safe_merge");
        bool reachesMerge = false;
        terminateBranch(isOk, okBB, errBB, expr.loc);

        switchToBlock(errBB);
        emit(LirInst{LirOp::ZeroInit, expr.loc, expr.type, INVALID_TYPE_ID, res});
        LirInst stErr{LirOp::EnumSetTag, expr.loc, expr.type, INVALID_TYPE_ID, res};
        stErr.immU64 = 1u;
        emit(std::move(stErr));
        if (!srcTi.enumVariants[1].fields.empty() && !dstTi.enumVariants[1].fields.empty()) {
            const auto& sef = srcTi.enumVariants[1].fields[0];
            const auto& def = dstTi.enumVariants[1].fields[0];
            uint32_t errVal = newTemp(sef.type, "_rerr");
            LirInst eg{LirOp::EnumFieldGet, expr.loc, sef.type, recvType, errVal, src};
            eg.targetId = sef.physicalFieldIndex;
            eg.immU64 = (1ULL << 32u);
            emit(std::move(eg));
            LirInst es{LirOp::EnumFieldSet, expr.loc, expr.type, def.type, INVALID_LIR_ID, res, errVal};
            es.targetId = def.physicalFieldIndex;
            es.immU64 = (1ULL << 32u);
            emit(std::move(es));
        }
        terminateJump(mergeBB, expr.loc);
        reachesMerge = true;

        switchToBlock(okBB);
        uint32_t okVal = newTemp(resOkT, "_rok");
        if (!srcTi.enumVariants[0].fields.empty()) {
            const auto& sof = srcTi.enumVariants[0].fields[0];
            uint32_t rawOk = newTemp(sof.type, "");
            LirInst eg{LirOp::EnumFieldGet, expr.loc, sof.type, recvType, rawOk, src};
            eg.targetId = sof.physicalFieldIndex;
            emit(std::move(eg));
            emitCopy(okVal, rawOk, resOkT, expr.loc);
        }
        m_hirLocalMap[expr.safeTempLocalId] = okVal;
        uint32_t actVal = lowerExpr(*expr.safeAction);
        if (isCurrentOpen()) {
            if (expr.safeAction->type == expr.type) {
                emitCopy(res, actVal, expr.type, expr.loc);
            } else {
                emit(LirInst{LirOp::ZeroInit, expr.loc, expr.type, INVALID_TYPE_ID, res});
                LirInst stOk{LirOp::EnumSetTag, expr.loc, expr.type, INVALID_TYPE_ID, res};
                stOk.immU64 = 0u;
                emit(std::move(stOk));
                if (!dstTi.enumVariants[0].fields.empty()) {
                    const auto& dof = dstTi.enumVariants[0].fields[0];
                    uint32_t packed = ensureUnitLocal(actVal, expr.safeAction->type, expr.loc);
                    uint32_t casted = newTemp(dof.type, "");
                    emitCopy(casted, packed, dof.type, expr.loc);
                    LirInst es{LirOp::EnumFieldSet, expr.loc, expr.type, dof.type, INVALID_LIR_ID, res, casted};
                    es.targetId = dof.physicalFieldIndex;
                    emit(std::move(es));
                }
            }
            terminateJump(mergeBB, expr.loc);
            reachesMerge = true;
        }
        if (reachesMerge) {
            switchToBlock(mergeBB);
            return res;
        }
        m_curBlock = INVALID_LIR_ID;
        return INVALID_LIR_ID;
    }

    TypeId unwrappedType = m_hir->types.unwrapNullable(recvType);
    if (expr.safeTempLocalId >= m_hirLocalMap.size()) {
        m_hirLocalMap.resize(expr.safeTempLocalId + 1, INVALID_LIR_ID);
    }

    if (expr.safeIsMutatingCall) {
        ResolvedLValue rlv = resolveLValueOnce(expr.mutatingLValue);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        std::vector<uint32_t> chain;
        uint32_t leafLocal = readLValueChain(rlv, chain, expr.loc);

        if (!m_hir->types.isNullable(recvType)) {
            uint32_t unwrappedLocal = newTemp(unwrappedType, "safe_mut");
            emitCopy(unwrappedLocal, leafLocal, unwrappedType, expr.loc);
            m_hirLocalMap[expr.safeTempLocalId] = unwrappedLocal;
            uint32_t actVal = lowerExpr(*expr.safeAction);
            if (!isCurrentOpen()) {
                return INVALID_LIR_ID;
            }
            writeLValueChain(rlv, chain, unwrappedLocal, expr.loc);
            if (expr.type == expr.safeAction->type) {
                return actVal;
            }
            uint32_t dst = newTemp(expr.type, "safe_res");
            if (m_hir->types.isNullableValue(expr.type)) {
                uint32_t srcArg = (actVal != INVALID_LIR_ID) ? actVal : dst;
                emit(LirInst{LirOp::NullableSetVal, expr.loc, expr.type, expr.safeAction->type, dst, srcArg});
            } else {
                emitCopy(dst, actVal, expr.type, expr.loc);
            }
            return dst;
        }

        uint32_t res = newTemp(expr.type, "safe_res");
        uint32_t isNull = lowerIsNullCheck(leafLocal, recvType, expr.loc);
        uint32_t nullBB = newBlock("safe_null");
        uint32_t someBB = newBlock("safe_some");
        uint32_t mergeBB = newBlock("safe_merge");
        terminateBranch(isNull, nullBB, someBB, expr.loc);

        switchToBlock(nullBB);
        if (m_hir->types.isNullableValue(expr.type)) {
            emit(LirInst{LirOp::NullableSetNull, expr.loc, expr.type, INVALID_TYPE_ID, res});
        } else {
            emit(LirInst{LirOp::ZeroInit, expr.loc, expr.type, INVALID_TYPE_ID, res});
        }
        terminateJump(mergeBB, expr.loc);

        switchToBlock(someBB);
        uint32_t unwrappedLocal = newTemp(unwrappedType, "safe_mut");
        if (m_hir->types.isNullableValue(recvType)) {
            emit(LirInst{LirOp::NullableGetVal, expr.loc, unwrappedType, recvType, unwrappedLocal, leafLocal});
        } else {
            emitCopy(unwrappedLocal, leafLocal, unwrappedType, expr.loc);
        }
        m_hirLocalMap[expr.safeTempLocalId] = unwrappedLocal;
        uint32_t actVal = lowerExpr(*expr.safeAction);
        if (isCurrentOpen()) {
            if (m_hir->types.isNullableValue(recvType)) {
                uint32_t wrappedBack = newTemp(recvType, "safe_wb");
                emit(LirInst{LirOp::NullableSetVal, expr.loc, recvType, unwrappedType, wrappedBack, unwrappedLocal});
                writeLValueChain(rlv, chain, wrappedBack, expr.loc);
            } else {
                writeLValueChain(rlv, chain, unwrappedLocal, expr.loc);
            }
            if (expr.type == expr.safeAction->type) {
                emitCopy(res, actVal, expr.type, expr.loc);
            } else if (m_hir->types.isNullableValue(expr.type)) {
                uint32_t srcArg = (actVal != INVALID_LIR_ID) ? actVal : res;
                emit(LirInst{LirOp::NullableSetVal, expr.loc, expr.type, expr.safeAction->type, res, srcArg});
            } else {
                emitCopy(res, actVal, expr.type, expr.loc);
            }
            terminateJump(mergeBB, expr.loc);
        }
        switchToBlock(mergeBB);
        return res;
    }

    uint32_t recv = lowerExpr(*expr.object);
    if (!isCurrentOpen()) {
        return INVALID_LIR_ID;
    }
    if (!m_hir->types.isNullable(recvType)) {
        m_hirLocalMap[expr.safeTempLocalId] = recv;
        uint32_t actVal = lowerExpr(*expr.safeAction);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        if (expr.type == expr.safeAction->type) {
            return actVal;
        }
        uint32_t dst = newTemp(expr.type, "safe_res");
        if (m_hir->types.isNullableValue(expr.type)) {
            uint32_t srcArg = (actVal != INVALID_LIR_ID) ? actVal : dst;
            emit(LirInst{LirOp::NullableSetVal, expr.loc, expr.type, expr.safeAction->type, dst, srcArg});
        } else {
            emitCopy(dst, actVal, expr.type, expr.loc);
        }
        return dst;
    }

    uint32_t res = newTemp(expr.type, "safe_res");
    uint32_t isNull = lowerIsNullCheck(recv, recvType, expr.loc);
    uint32_t nullBB = newBlock("safe_null");
    uint32_t someBB = newBlock("safe_some");
    uint32_t mergeBB = newBlock("safe_merge");
    terminateBranch(isNull, nullBB, someBB, expr.loc);

    switchToBlock(nullBB);
    if (m_hir->types.isNullableValue(expr.type)) {
        emit(LirInst{LirOp::NullableSetNull, expr.loc, expr.type, INVALID_TYPE_ID, res});
    } else {
        emit(LirInst{LirOp::ZeroInit, expr.loc, expr.type, INVALID_TYPE_ID, res});
    }
    terminateJump(mergeBB, expr.loc);

    switchToBlock(someBB);
    if (unwrappedType == m_hir->types.unitType()) {
        m_hirLocalMap[expr.safeTempLocalId] = INVALID_LIR_ID;
    } else if (m_hir->types.isNullableValue(recvType)) {
        uint32_t unwrappedLocal = newTemp(unwrappedType, "safe_recv");
        emit(LirInst{LirOp::NullableGetVal, expr.loc, unwrappedType, recvType, unwrappedLocal, recv});
        m_hirLocalMap[expr.safeTempLocalId] = unwrappedLocal;
    } else {
        uint32_t unwrappedLocal = newTemp(unwrappedType, "safe_recv");
        emitCopy(unwrappedLocal, recv, unwrappedType, expr.loc);
        m_hirLocalMap[expr.safeTempLocalId] = unwrappedLocal;
    }
    uint32_t actVal = lowerExpr(*expr.safeAction);
    if (isCurrentOpen()) {
        if (expr.type == expr.safeAction->type) {
            emitCopy(res, actVal, expr.type, expr.loc);
        } else if (m_hir->types.isNullableValue(expr.type)) {
            uint32_t srcArg = (actVal != INVALID_LIR_ID) ? actVal : res;
            emit(LirInst{LirOp::NullableSetVal, expr.loc, expr.type, expr.safeAction->type, res, srcArg});
        } else {
            emitCopy(res, actVal, expr.type, expr.loc);
        }
        terminateJump(mergeBB, expr.loc);
    }
    switchToBlock(mergeBB);
    return res;
}

uint32_t Lowering::lowerLiteralExpr(const HirExpr& expr) {
    switch (expr.kind) {
    case HirExpr::Kind::IntLit: {
        uint32_t dst = newTemp(expr.type, "");
        LirInst inst{LirOp::ConstInt, expr.loc, expr.type, INVALID_TYPE_ID, dst};
        inst.immU64 = expr.rawIntBits;
        emit(std::move(inst));
        return dst;
    }
    case HirExpr::Kind::FloatLit: {
        uint32_t dst = newTemp(expr.type, "");
        LirInst inst{LirOp::ConstFloat, expr.loc, expr.type, INVALID_TYPE_ID, dst};
        inst.immF64 = expr.floatValue;
        emit(std::move(inst));
        return dst;
    }
    case HirExpr::Kind::BoolLit: {
        uint32_t dst = newTemp(m_hir->types.booleanType(), "");
        LirInst inst{LirOp::ConstBool, expr.loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst};
        inst.immBool = expr.boolValue;
        emit(std::move(inst));
        return dst;
    }
    case HirExpr::Kind::CharLit: {
        uint32_t dst = newTemp(m_hir->types.charType(), "");
        LirInst inst{LirOp::ConstChar, expr.loc, m_hir->types.charType(), INVALID_TYPE_ID, dst};
        inst.immChar = expr.charValue;
        emit(std::move(inst));
        return dst;
    }
    case HirExpr::Kind::StringLit: {
        uint32_t dst = newTemp(m_hir->types.stringType(), "");
        LirInst inst{LirOp::ConstString, expr.loc, m_hir->types.stringType(), INVALID_TYPE_ID, dst};
        inst.immStr = expr.stringValue;
        emit(std::move(inst));
        return dst;
    }
    case HirExpr::Kind::NullLit: {
        uint32_t dst = newTemp(expr.type, "");
        if (m_hir->types.isNullableValue(expr.type)) {
            emit(LirInst{LirOp::NullableSetNull, expr.loc, expr.type, INVALID_TYPE_ID, dst});
        } else {
            emit(LirInst{LirOp::ZeroInit, expr.loc, expr.type, INVALID_TYPE_ID, dst});
        }
        return dst;
    }
    default:
        return INVALID_LIR_ID;
    }
}

uint32_t Lowering::lowerStringTemplateExpr(const HirExpr& expr) {
    uint32_t acc = newTemp(m_hir->types.stringType(), "");
    LirInst first{LirOp::ConstString, expr.loc, m_hir->types.stringType(), INVALID_TYPE_ID, acc};
    first.immStr = expr.templateParts.empty() ? "" : expr.templateParts[0];
    emit(std::move(first));
    for (size_t i = 0; i < expr.templateExprs.size(); ++i) {
        uint32_t ev = lowerExpr(*expr.templateExprs[i]);
        if (!isCurrentOpen() || ev == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t cat1 = newTemp(m_hir->types.stringType(), "");
        emit(LirInst{LirOp::StrConcat, expr.loc, m_hir->types.stringType(), INVALID_TYPE_ID, cat1, acc, ev});
        acc = cat1;
        if (i + 1 < expr.templateParts.size() && !expr.templateParts[i + 1].empty()) {
            uint32_t p = newTemp(m_hir->types.stringType(), "");
            LirInst pi{LirOp::ConstString, expr.loc, m_hir->types.stringType(), INVALID_TYPE_ID, p};
            pi.immStr = expr.templateParts[i + 1];
            emit(std::move(pi));
            uint32_t cat2 = newTemp(m_hir->types.stringType(), "");
            emit(LirInst{LirOp::StrConcat, expr.loc, m_hir->types.stringType(), INVALID_TYPE_ID, cat2, acc, p});
            acc = cat2;
        }
    }
    return acc;
}

uint32_t Lowering::lowerNullableWrapExpr(const HirExpr& expr) {
    uint32_t inner = lowerExpr(*expr.object);
    if (!isCurrentOpen()) {
        return INVALID_LIR_ID;
    }
    if (m_hir->types.isNullableValue(expr.type)) {
        uint32_t dst = newTemp(expr.type, "");
        if (expr.object->type == m_hir->types.nullableNothingType()) {
            emit(LirInst{LirOp::NullableSetNull, expr.loc, expr.type, INVALID_TYPE_ID, dst});
        } else {
            uint32_t srcArg = (inner != INVALID_LIR_ID) ? inner : dst;
            emit(LirInst{LirOp::NullableSetVal, expr.loc, expr.type, expr.object->type, dst, srcArg});
        }
        return dst;
    }
    if (expr.object->type == m_hir->types.nullableNothingType()) {
        uint32_t dst = newTemp(expr.type, "");
        emit(LirInst{LirOp::ZeroInit, expr.loc, expr.type, INVALID_TYPE_ID, dst});
        return dst;
    }
    if (inner != INVALID_LIR_ID && m_fn->locals[inner].type == expr.type) {
        return inner;
    }
    uint32_t dst = newTemp(expr.type, "");
    emitCopy(dst, inner, expr.type, expr.loc);
    return dst;
}

uint32_t Lowering::lowerNullableUnwrapExpr(const HirExpr& expr) {
    const HirExpr* innerExpr = expr.operand ? expr.operand.get() : expr.object.get();
    TypeId srcType = innerExpr->type;
    uint32_t src = lowerExpr(*innerExpr);
    if (!isCurrentOpen()) {
        return INVALID_LIR_ID;
    }
    if (srcType == m_hir->types.nullableNothingType()) {
        emit(LirInst{LirOp::PanicNullAssert, expr.loc});
        terminateUnreachable(expr.loc);
        return INVALID_LIR_ID;
    }
    TypeId resOkT = INVALID_TYPE_ID;
    TypeId resErrT = INVALID_TYPE_ID;
    if (expr.kind == HirExpr::Kind::NullAssert && isResultEnumType(m_hir->types, srcType, resOkT, resErrT)) {
        const auto& srcTi = m_hir->types.get(srcType);
        uint32_t tag = newTemp(m_hir->types.uintType(), "_rtag");
        emit(LirInst{LirOp::EnumGetTag, expr.loc, m_hir->types.uintType(), srcType, tag, src});
        uint32_t zero = newTemp(m_hir->types.uintType(), "");
        LirInst cz{LirOp::ConstInt, expr.loc, m_hir->types.uintType(), INVALID_TYPE_ID, zero};
        cz.immU64 = 0u;
        emit(std::move(cz));
        uint32_t isOk = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::Eq, expr.loc, m_hir->types.booleanType(), m_hir->types.uintType(), isOk, tag, zero});

        uint32_t okBB = newBlock("rassert_ok");
        uint32_t failBB = newBlock("rassert_err");
        terminateBranch(isOk, okBB, failBB, expr.loc);

        switchToBlock(failBB);
        uint32_t prefix = newTemp(m_hir->types.stringType(), "_rpref");
        LirInst cp{LirOp::ConstString, expr.loc, m_hir->types.stringType(), INVALID_TYPE_ID, prefix};
        cp.immStr = "unwrap failed on Err: ";
        emit(std::move(cp));
        uint32_t errStr = prefix;
        if (!srcTi.enumVariants[1].fields.empty()) {
            const auto& sef = srcTi.enumVariants[1].fields[0];
            uint32_t rawErr = newTemp(sef.type, "_rerr");
            LirInst eg{LirOp::EnumFieldGet, expr.loc, sef.type, srcType, rawErr, src};
            eg.targetId = sef.physicalFieldIndex;
            eg.immU64 = (1ULL << 32u);
            emit(std::move(eg));
            uint32_t errVal = newTemp(resErrT, "");
            emitCopy(errVal, rawErr, resErrT, expr.loc);
            uint32_t eToStr = lowerToString(errVal, resErrT, expr.loc);
            errStr = newTemp(m_hir->types.stringType(), "_rmsg");
            emit(LirInst{LirOp::StrConcat, expr.loc, m_hir->types.stringType(), INVALID_TYPE_ID, errStr, prefix, eToStr});
        }
        emit(LirInst{LirOp::Panic, expr.loc, m_hir->types.nothingType(), INVALID_TYPE_ID, INVALID_LIR_ID, errStr});
        terminateUnreachable(expr.loc);

        switchToBlock(okBB);
        if (expr.type == m_hir->types.unitType()) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(expr.type, "_rok");
        if (!srcTi.enumVariants[0].fields.empty()) {
            const auto& sof = srcTi.enumVariants[0].fields[0];
            uint32_t rawOk = newTemp(sof.type, "");
            LirInst eg{LirOp::EnumFieldGet, expr.loc, sof.type, srcType, rawOk, src};
            eg.targetId = sof.physicalFieldIndex;
            emit(std::move(eg));
            emitCopy(dst, rawOk, expr.type, expr.loc);
        }
        return dst;
    }
    if (!m_hir->types.isNullable(srcType)) {
        return src;
    }
    if (expr.kind == HirExpr::Kind::NullAssert) {
        uint32_t isNull = lowerIsNullCheck(src, srcType, expr.loc);
        uint32_t okBB = newBlock("nassert_ok");
        uint32_t failBB = newBlock("nassert_fail");
        terminateBranch(isNull, failBB, okBB, expr.loc);

        switchToBlock(failBB);
        emit(LirInst{LirOp::PanicNullAssert, expr.loc});
        terminateUnreachable(expr.loc);

        switchToBlock(okBB);
    }
    if (expr.type == m_hir->types.unitType()) {
        return INVALID_LIR_ID;
    }
    if (m_hir->types.isNullableValue(srcType)) {
        uint32_t dst = newTemp(expr.type, "");
        emit(LirInst{LirOp::NullableGetVal, expr.loc, expr.type, srcType, dst, src});
        return dst;
    }
    return src;
}

uint32_t Lowering::lowerElvisExpr(const HirExpr& expr) {
    uint32_t l = lowerExpr(*expr.object);
    if (!isCurrentOpen()) {
        return INVALID_LIR_ID;
    }
    TypeId lt = expr.object->type;
    TypeId resOkT = INVALID_TYPE_ID;
    TypeId resErrT = INVALID_TYPE_ID;
    if (isResultEnumType(m_hir->types, lt, resOkT, resErrT)) {
        const auto& srcTi = m_hir->types.get(lt);
        bool producesVal = expr.type != m_hir->types.unitType() && expr.type != m_hir->types.nothingType();
        uint32_t res = producesVal ? newTemp(expr.type, "relvis_res") : INVALID_LIR_ID;
        uint32_t tag = newTemp(m_hir->types.uintType(), "_rtag");
        emit(LirInst{LirOp::EnumGetTag, expr.loc, m_hir->types.uintType(), lt, tag, l});
        uint32_t zero = newTemp(m_hir->types.uintType(), "");
        LirInst cz{LirOp::ConstInt, expr.loc, m_hir->types.uintType(), INVALID_TYPE_ID, zero};
        cz.immU64 = 0u;
        emit(std::move(cz));
        uint32_t isOk = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::Eq, expr.loc, m_hir->types.booleanType(), m_hir->types.uintType(), isOk, tag, zero});

        uint32_t okBB = newBlock("relvis_ok");
        uint32_t errBB = newBlock("relvis_else");
        uint32_t mergeBB = newBlock("relvis_merge");
        bool reachesMerge = false;
        terminateBranch(isOk, okBB, errBB, expr.loc);

        switchToBlock(okBB);
        if (producesVal && !srcTi.enumVariants[0].fields.empty()) {
            const auto& sof = srcTi.enumVariants[0].fields[0];
            uint32_t rawOk = newTemp(sof.type, "");
            LirInst eg{LirOp::EnumFieldGet, expr.loc, sof.type, lt, rawOk, l};
            eg.targetId = sof.physicalFieldIndex;
            emit(std::move(eg));
            if (m_hir->types.isNullableValue(expr.type) && !m_hir->types.isNullableValue(resOkT)) {
                uint32_t okVal = newTemp(resOkT, "");
                emitCopy(okVal, rawOk, resOkT, expr.loc);
                emit(LirInst{LirOp::NullableSetVal, expr.loc, expr.type, resOkT, res, okVal});
            } else {
                emitCopy(res, rawOk, expr.type, expr.loc);
            }
        }
        terminateJump(mergeBB, expr.loc);
        reachesMerge = true;

        switchToBlock(errBB);
        uint32_t r = lowerExpr(*expr.fallbackExpr);
        if (isCurrentOpen()) {
            if (producesVal && r != INVALID_LIR_ID) {
                emitCopy(res, r, expr.type, expr.fallbackExpr->loc);
            }
            terminateJump(mergeBB, expr.loc);
            reachesMerge = true;
        }
        if (reachesMerge) {
            switchToBlock(mergeBB);
            return res;
        }
        m_curBlock = INVALID_LIR_ID;
        return INVALID_LIR_ID;
    }
    if (lt == m_hir->types.nullableNothingType()) {
        return lowerExpr(*expr.fallbackExpr);
    }
    if (!m_hir->types.isNullable(lt)) {
        if (expr.type == lt || expr.type == m_hir->types.unitType() || expr.type == m_hir->types.nothingType()) {
            return l;
        }
        uint32_t dst = newTemp(expr.type, "");
        emitCopy(dst, l, expr.type, expr.loc);
        return dst;
    }
    bool producesVal = expr.type != m_hir->types.unitType() && expr.type != m_hir->types.nothingType();
    uint32_t res = producesVal ? newTemp(expr.type, "elvis_res") : INVALID_LIR_ID;
    uint32_t isNull = lowerIsNullCheck(l, lt, expr.loc);
    uint32_t someBB = newBlock("elvis_some");
    uint32_t fallbackBB = newBlock("elvis_else");
    uint32_t mergeBB = newBlock("elvis_merge");
    bool reachesMerge = false;
    terminateBranch(isNull, fallbackBB, someBB, expr.loc);

    switchToBlock(someBB);
    if (producesVal) {
        if (lt == expr.type) {
            emitCopy(res, l, expr.type, expr.loc);
        } else {
            TypeId lUnwrapped = m_hir->types.unwrapNullable(lt);
            uint32_t val = l;
            if (m_hir->types.isNullableValue(lt) && lUnwrapped != m_hir->types.unitType()) {
                val = newTemp(lUnwrapped, "");
                emit(LirInst{LirOp::NullableGetVal, expr.loc, lUnwrapped, lt, val, l});
            }
            if (m_hir->types.isNullableValue(expr.type)) {
                uint32_t srcArg = (lUnwrapped != m_hir->types.unitType()) ? val : res;
                emit(LirInst{LirOp::NullableSetVal, expr.loc, expr.type, lUnwrapped, res, srcArg});
            } else {
                emitCopy(res, val, expr.type, expr.loc);
            }
        }
    }
    terminateJump(mergeBB, expr.loc);
    reachesMerge = true;

    switchToBlock(fallbackBB);
    uint32_t r = lowerExpr(*expr.fallbackExpr);
    if (isCurrentOpen()) {
        if (producesVal && r != INVALID_LIR_ID) {
            emitCopy(res, r, expr.type, expr.fallbackExpr->loc);
        }
        terminateJump(mergeBB, expr.loc);
        reachesMerge = true;
    }
    if (reachesMerge) {
        switchToBlock(mergeBB);
        return res;
    }
    m_curBlock = INVALID_LIR_ID;
    return INVALID_LIR_ID;
}

uint32_t Lowering::lowerPropagateExpr(const HirExpr& expr) {
    uint32_t src = lowerExpr(*expr.operand);
    if (!isCurrentOpen()) {
        return INVALID_LIR_ID;
    }
    TypeId opType = expr.operand->type;
    TypeId retType = expr.castTargetType;
    auto emitPropExit = [&](uint32_t retVal) {
        if (expr.propagateInlineTargetId != INVALID_LIR_ID) {
            for (size_t i = m_inlineBlockStack.size(); i > 0; --i) {
                if (m_inlineBlockStack[i - 1].blockId == expr.propagateInlineTargetId) {
                    size_t tgtIdx = i - 1;
                    uint32_t resLocal = m_inlineBlockStack[tgtIdx].resultLocal;
                    TypeId resType = m_inlineBlockStack[tgtIdx].resultType;
                    size_t deferScopeIdx = m_inlineBlockStack[tgtIdx].deferScopeIndex;
                    uint32_t exitBlock = m_inlineBlockStack[tgtIdx].exitBlock;
                    if (resLocal != INVALID_LIR_ID) {
                        emitCopy(resLocal, retVal, resType, expr.loc);
                    }
                    runDefersDownTo(deferScopeIdx);
                    if (isCurrentOpen()) {
                        m_inlineBlockStack[tgtIdx].reachedExit = true;
                        terminateJump(exitBlock, expr.loc);
                    }
                    return;
                }
            }
        }
        runDefersDownTo(0u);
        terminateReturn(true, retVal, expr.loc);
    };
    TypeId resOkT = INVALID_TYPE_ID;
    TypeId resErrT = INVALID_TYPE_ID;
    if (isResultEnumType(m_hir->types, opType, resOkT, resErrT)) {
        const auto& srcTi = m_hir->types.get(opType);
        const auto& dstTi = m_hir->types.get(retType);
        uint32_t tag = newTemp(m_hir->types.uintType(), "_rtag");
        emit(LirInst{LirOp::EnumGetTag, expr.loc, m_hir->types.uintType(), opType, tag, src});
        uint32_t zero = newTemp(m_hir->types.uintType(), "");
        LirInst cz{LirOp::ConstInt, expr.loc, m_hir->types.uintType(), INVALID_TYPE_ID, zero};
        cz.immU64 = 0u;
        emit(std::move(cz));
        uint32_t isOk = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::Eq, expr.loc, m_hir->types.booleanType(), m_hir->types.uintType(), isOk, tag, zero});

        uint32_t okBB = newBlock("rprop_ok");
        uint32_t errBB = newBlock("rprop_err");
        terminateBranch(isOk, okBB, errBB, expr.loc);

        switchToBlock(errBB);
        uint32_t retErr = newTemp(retType, "_rprop_err");
        emit(LirInst{LirOp::ZeroInit, expr.loc, retType, INVALID_TYPE_ID, retErr});
        LirInst stErr{LirOp::EnumSetTag, expr.loc, retType, INVALID_TYPE_ID, retErr};
        stErr.immU64 = 1u;
        emit(std::move(stErr));
        if (!srcTi.enumVariants[1].fields.empty() && !dstTi.enumVariants[1].fields.empty()) {
            const auto& sef = srcTi.enumVariants[1].fields[0];
            const auto& def = dstTi.enumVariants[1].fields[0];
            uint32_t errVal = newTemp(sef.type, "_rerr");
            LirInst eg{LirOp::EnumFieldGet, expr.loc, sef.type, opType, errVal, src};
            eg.targetId = sef.physicalFieldIndex;
            eg.immU64 = (1ULL << 32u);
            emit(std::move(eg));
            LirInst es{LirOp::EnumFieldSet, expr.loc, retType, def.type, INVALID_LIR_ID, retErr, errVal};
            es.targetId = def.physicalFieldIndex;
            es.immU64 = (1ULL << 32u);
            emit(std::move(es));
        }
        emitPropExit(retErr);

        switchToBlock(okBB);
        if (expr.type == m_hir->types.unitType()) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(expr.type, "_rok");
        if (!srcTi.enumVariants[0].fields.empty()) {
            const auto& sof = srcTi.enumVariants[0].fields[0];
            uint32_t rawOk = newTemp(sof.type, "");
            LirInst eg{LirOp::EnumFieldGet, expr.loc, sof.type, opType, rawOk, src};
            eg.targetId = sof.physicalFieldIndex;
            emit(std::move(eg));
            emitCopy(dst, rawOk, expr.type, expr.loc);
        }
        return dst;
    }
    if (opType == m_hir->types.nullableNothingType()) {
        uint32_t retNull = newTemp(retType, "_prop_null");
        if (m_hir->types.isNullableValue(retType)) {
            emit(LirInst{LirOp::NullableSetNull, expr.loc, retType, INVALID_TYPE_ID, retNull});
        } else {
            emit(LirInst{LirOp::ZeroInit, expr.loc, retType, INVALID_TYPE_ID, retNull});
        }
        emitPropExit(retNull);
        return INVALID_LIR_ID;
    }
    uint32_t isNull = lowerIsNullCheck(src, opType, expr.loc);
    uint32_t okBB = newBlock("prop_ok");
    uint32_t retNullBB = newBlock("prop_retnull");
    terminateBranch(isNull, retNullBB, okBB, expr.loc);

    switchToBlock(retNullBB);
    uint32_t retNull = newTemp(retType, "_prop_null");
    if (m_hir->types.isNullableValue(retType)) {
        emit(LirInst{LirOp::NullableSetNull, expr.loc, retType, INVALID_TYPE_ID, retNull});
    } else {
        emit(LirInst{LirOp::ZeroInit, expr.loc, retType, INVALID_TYPE_ID, retNull});
    }
    emitPropExit(retNull);

    switchToBlock(okBB);
    if (expr.type == m_hir->types.unitType()) {
        return INVALID_LIR_ID;
    }
    if (m_hir->types.isNullableValue(opType)) {
        uint32_t dst = newTemp(expr.type, "");
        emit(LirInst{LirOp::NullableGetVal, expr.loc, expr.type, opType, dst, src});
        return dst;
    }
    return src;
}

uint32_t Lowering::lowerTypeCheckExpr(const HirExpr& expr) {
    uint32_t src = lowerExpr(*expr.object);
    if (!isCurrentOpen()) {
        return INVALID_LIR_ID;
    }
    return lowerTypeCheckValue(src, expr.object->type, expr.castTargetType, expr.checkEnumVariantOrdinal, expr.isNegatedCheck, expr.loc, expr.rhs.get(), expr.witnessSiteNullable);
}

uint32_t Lowering::lowerTypeCastExpr(const HirExpr& expr) {
    TypeId srcType = expr.object->type;
    TypeId targetType = expr.castTargetType;
    TypeId targetUnwrapped = m_hir->types.unwrapNullable(targetType);
    bool targetNullable = m_hir->types.isNullable(targetType);
    uint32_t src = lowerExpr(*expr.object);
    if (!isCurrentOpen()) {
        return INVALID_LIR_ID;
    }
    if (expr.rhs != nullptr) {
        uint32_t wLocal = lowerExpr(*expr.rhs);
        if (!isCurrentOpen() || wLocal == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        if (srcType == m_hir->types.nullableNothingType()) {
            uint32_t nullPtr = newTemp(m_hir->types.anyRefType(), "");
            emit(LirInst{LirOp::ZeroInit, expr.loc, m_hir->types.anyRefType(), INVALID_TYPE_ID, nullPtr});
            src = nullPtr;
            srcType = m_hir->types.anyRefType();
        }
        uint32_t dst = newTemp(expr.type, "");
        LirInst crw{LirOp::CastRefWitness, expr.loc, expr.type, srcType, dst, src, wLocal};
        crw.immSubKind = expr.isSafeCast ? 2u : (expr.witnessSiteNullable ? 1u : 0u);
        emit(std::move(crw));
        return dst;
    }
    if (srcType == m_hir->types.nullableNothingType()) {
        if (expr.isSafeCast || targetNullable) {
            uint32_t dst = newTemp(expr.type, "");
            if (m_hir->types.isNullableValue(expr.type)) {
                emit(LirInst{LirOp::NullableSetNull, expr.loc, expr.type, INVALID_TYPE_ID, dst});
            } else {
                emit(LirInst{LirOp::ZeroInit, expr.loc, expr.type, INVALID_TYPE_ID, dst});
            }
            return dst;
        }
        LirInst pc{LirOp::PanicCastNull, expr.loc};
        pc.immStr = m_hir->types.nameOf(targetUnwrapped);
        emit(std::move(pc));
        terminateUnreachable(expr.loc);
        return INVALID_LIR_ID;
    }
    if (m_hir->types.isReference(srcType)) {
        uint32_t dst = newTemp(expr.type, "");
        LirInst cr{LirOp::CastRef, expr.loc, targetType, srcType, dst, src};
        cr.immSubKind = expr.isSafeCast ? 2u : (targetNullable ? 1u : 0u);
        emit(std::move(cr));
        return dst;
    }
    if (expr.type == srcType) {
        return src;
    }
    if (!m_hir->types.isNullableValue(srcType)) {
        uint32_t dst = newTemp(expr.type, "");
        uint32_t srcArg = (src != INVALID_LIR_ID) ? src : dst;
        emit(LirInst{LirOp::NullableSetVal, expr.loc, expr.type, srcType, dst, srcArg});
        return dst;
    }
    if (expr.isSafeCast || targetNullable) {
        return src;
    }
    uint32_t isNull = lowerIsNullCheck(src, srcType, expr.loc);
    uint32_t okBB = newBlock("vcast_ok");
    uint32_t failBB = newBlock("vcast_fail");
    terminateBranch(isNull, failBB, okBB, expr.loc);

    switchToBlock(failBB);
    LirInst pc{LirOp::PanicCastNull, expr.loc};
    pc.immStr = m_hir->types.nameOf(targetUnwrapped);
    emit(std::move(pc));
    terminateUnreachable(expr.loc);

    switchToBlock(okBB);
    if (expr.type == m_hir->types.unitType()) {
        return INVALID_LIR_ID;
    }
    uint32_t dst = newTemp(expr.type, "");
    emit(LirInst{LirOp::NullableGetVal, expr.loc, expr.type, srcType, dst, src});
    return dst;
}

uint32_t Lowering::lowerLateinitCheckExpr(const HirExpr& expr) {
    uint32_t src = lowerExpr(*expr.object);
    if (!isCurrentOpen() || src == INVALID_LIR_ID) {
        return INVALID_LIR_ID;
    }
    TypeId anyRef = m_hir->types.anyRefType();
    uint32_t nullTmp = newTemp(anyRef, "");
    emit(LirInst{LirOp::ZeroInit, expr.loc, anyRef, INVALID_TYPE_ID, nullTmp});
    uint32_t isNull = newTemp(m_hir->types.booleanType(), "");
    emit(LirInst{LirOp::RefEq, expr.loc, m_hir->types.booleanType(), anyRef, isNull, src, nullTmp});
    uint32_t okBB = newBlock("lateinit_ok");
    uint32_t failBB = newBlock("lateinit_fail");
    terminateBranch(isNull, failBB, okBB, expr.loc);

    switchToBlock(failBB);
    LirInst pl{LirOp::PanicLateinit, expr.loc};
    pl.immStr = expr.lateinitPropName;
    emit(std::move(pl));
    terminateUnreachable(expr.loc);

    switchToBlock(okBB);
    return src;
}

uint32_t Lowering::lowerSmartCastRefExpr(const HirExpr& expr) {
    uint32_t src = lowerExpr(*expr.object);
    if (!isCurrentOpen()) {
        return INVALID_LIR_ID;
    }
    if (expr.type == m_hir->types.unitType()) {
        return INVALID_LIR_ID;
    }
    TypeId srcType = expr.object->type;
    if (srcType == expr.type) {
        return src;
    }
    if (m_hir->types.isNullableValue(srcType) && !m_hir->types.isNullable(expr.type)) {
        uint32_t dst = newTemp(expr.type, "");
        emit(LirInst{LirOp::NullableGetVal, expr.loc, expr.type, srcType, dst, src});
        return dst;
    }
    if (src == INVALID_LIR_ID) {
        return INVALID_LIR_ID;
    }
    uint32_t dst = newTemp(expr.type, "");
    emitCopy(dst, src, expr.type, expr.loc);
    return dst;
}

uint32_t Lowering::lowerEnumConstructExpr(const HirExpr& expr) {
    const TypeInfo& ei = m_hir->types.get(expr.type);
    if (!ei.isPayloadEnum) {
        uint32_t dst = newTemp(expr.type, "");
        LirInst inst{LirOp::ConstInt, expr.loc, expr.type, INVALID_TYPE_ID, dst};
        inst.immU64 = expr.enumVariantIndex;
        emit(std::move(inst));
        return dst;
    }
    std::vector<uint32_t> argLocals;
    argLocals.reserve(expr.enumPayloadArgs.size());
    for (const auto& arg : expr.enumPayloadArgs) {
        uint32_t al = arg ? lowerExpr(*arg) : INVALID_LIR_ID;
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        if (arg) {
            al = ensureUnitLocal(al, arg->type, expr.loc);
        }
        argLocals.push_back(al);
    }
    uint32_t dst = newTemp(expr.type, "");
    LirInst setTag{LirOp::EnumSetTag, expr.loc, expr.type, INVALID_TYPE_ID, dst};
    setTag.immU64 = expr.enumVariantIndex;
    setTag.immBool = true;
    emit(std::move(setTag));
    if (expr.enumVariantIndex < ei.enumVariants.size()) {
        const auto& ev = ei.enumVariants[expr.enumVariantIndex];
        for (size_t fi = 0; fi < argLocals.size() && fi < ev.fields.size(); ++fi) {
            if (argLocals[fi] == INVALID_LIR_ID) {
                continue;
            }
            LirInst fs;
            fs.op = LirOp::EnumFieldSet;
            fs.loc = expr.loc;
            fs.type = expr.type;
            fs.srcType = ev.fields[fi].type;
            fs.lhs = dst;
            fs.rhs = argLocals[fi];
            fs.targetId = ev.fields[fi].physicalFieldIndex;
            fs.immU64 = (static_cast<uint64_t>(expr.enumVariantIndex) << 32u) | static_cast<uint64_t>(fi);
            emit(std::move(fs));
        }
    }
    return dst;
}

uint32_t Lowering::lowerEnumAccessExpr(const HirExpr& expr) {
    switch (expr.kind) {
    case HirExpr::Kind::EnumFieldAccess: {
        uint32_t obj = lowerExpr(*expr.object);
        if (!isCurrentOpen() || obj == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(expr.type, "");
        LirInst fg{LirOp::EnumFieldGet, expr.loc, expr.type, expr.object->type, dst, obj};
        fg.targetId = expr.symbolId;
        fg.immU64 = (static_cast<uint64_t>(expr.enumVariantIndex) << 32u) | static_cast<uint64_t>(expr.fieldIndex);
        emit(std::move(fg));
        return dst;
    }
    case HirExpr::Kind::EnumOrdinal: {
        uint32_t obj = lowerExpr(*expr.object);
        if (!isCurrentOpen() || obj == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(m_hir->types.intType(), "");
        if (m_hir->types.get(expr.object->type).isPayloadEnum) {
            emit(LirInst{LirOp::EnumGetTag, expr.loc, m_hir->types.intType(), expr.object->type, dst, obj});
        } else {
            emitCopy(dst, obj, m_hir->types.intType(), expr.loc);
        }
        return dst;
    }
    case HirExpr::Kind::EnumName: {
        uint32_t obj = lowerExpr(*expr.object);
        if (!isCurrentOpen() || obj == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t tagLocal = newTemp(m_hir->types.intType(), "");
        if (m_hir->types.get(expr.object->type).isPayloadEnum) {
            emit(LirInst{LirOp::EnumGetTag, expr.loc, m_hir->types.intType(), expr.object->type, tagLocal, obj});
        } else {
            emitCopy(tagLocal, obj, m_hir->types.intType(), expr.loc);
        }
        uint32_t dst = newTemp(m_hir->types.stringType(), "");
        const auto& vars = m_hir->types.get(expr.object->type).enumVariants;
        if (vars.empty()) {
            LirInst emptyS{LirOp::ConstString, expr.loc, m_hir->types.stringType(), INVALID_TYPE_ID, dst};
            emptyS.immStr = "";
            emit(std::move(emptyS));
            return dst;
        }
        uint32_t mergeBB = newBlock("ename_merge");
        for (size_t vi = 0; vi + 1 < vars.size(); ++vi) {
            uint32_t cOrd = newTemp(m_hir->types.intType(), "");
            LirInst oc{LirOp::ConstInt, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, cOrd};
            oc.immU64 = static_cast<uint64_t>(vi);
            emit(std::move(oc));
            uint32_t isMatch = newTemp(m_hir->types.booleanType(), "");
            emit(LirInst{LirOp::Eq, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, isMatch, tagLocal, cOrd});
            uint32_t hitBB = newBlock("ename_hit");
            uint32_t missBB = newBlock("ename_miss");
            terminateBranch(isMatch, hitBB, missBB, expr.loc);

            switchToBlock(hitBB);
            LirInst cs{LirOp::ConstString, expr.loc, m_hir->types.stringType(), INVALID_TYPE_ID, dst};
            cs.immStr = vars[vi].name;
            emit(std::move(cs));
            terminateJump(mergeBB, expr.loc);

            switchToBlock(missBB);
        }
        LirInst csLast{LirOp::ConstString, expr.loc, m_hir->types.stringType(), INVALID_TYPE_ID, dst};
        csLast.immStr = vars.back().name;
        emit(std::move(csLast));
        terminateJump(mergeBB, expr.loc);
        switchToBlock(mergeBB);
        return dst;
    }
    default:
        return INVALID_LIR_ID;
    }
}

uint32_t Lowering::lowerLocalOrThisRefExpr(const HirExpr& expr) {
    switch (expr.kind) {
    case HirExpr::Kind::ParamRef:
    case HirExpr::Kind::LocalRef:
        if (expr.symbolId < m_hirLocalMap.size()) {
            uint32_t lid = m_hirLocalMap[expr.symbolId];
            if (lid < m_fn->locals.size() && m_fn->locals[lid].isMutatingThis) {
                uint32_t valTmp = newTemp(expr.type, "");
                emitCopy(valTmp, lid, expr.type, expr.loc);
                return valTmp;
            }
            return lid;
        }
        return INVALID_LIR_ID;
    case HirExpr::Kind::ThisRef:
        if (!m_hirLocalMap.empty()) {
            uint32_t lid = m_hirLocalMap[0];
            if (lid < m_fn->locals.size() && m_fn->locals[lid].isMutatingThis) {
                uint32_t valTmp = newTemp(expr.type, "");
                emitCopy(valTmp, lid, expr.type, expr.loc);
                return valTmp;
            }
            return lid;
        }
        return INVALID_LIR_ID;
    case HirExpr::Kind::CallArgParamRef:
        if (m_curCallParamSlots != nullptr && expr.symbolId < m_curCallParamSlots->size()) {
            return (*m_curCallParamSlots)[expr.symbolId];
        }
        return INVALID_LIR_ID;
    default:
        return INVALID_LIR_ID;
    }
}

uint32_t Lowering::tryLowerHeapOffsetRead(const HirExpr& expr) {
    struct ChainStep {
        bool isField = true;
        TypeId containerType = INVALID_TYPE_ID;
        uint32_t fieldIndex = 0;
        const HirExpr* indexExpr = nullptr;
        SourceLoc loc;
    };
    std::vector<ChainStep> steps;
    const HirExpr* cur = &expr;
    while (cur != nullptr && (cur->kind == HirExpr::Kind::FieldAccess || cur->kind == HirExpr::Kind::IndexAccess)) {
        if (cur->kind == HirExpr::Kind::FieldAccess) {
            steps.push_back(ChainStep{true, cur->object->type, cur->fieldIndex, nullptr, cur->loc});
        } else {
            steps.push_back(ChainStep{false, cur->object->type, 0u, cur->indexExpr.get(), cur->loc});
        }
        cur = cur->object.get();
    }
    if (steps.empty() || cur == nullptr) {
        return INVALID_LIR_ID;
    }
    bool isClassAnchor = (cur->kind == HirExpr::Kind::ClassFieldAccess);
    bool isRawAnchor = (cur->kind == HirExpr::Kind::RawArrayGet);
    if (!isClassAnchor && !isRawAnchor) {
        return INVALID_LIR_ID;
    }
    uint32_t objRaw = lowerExpr(*cur->object);
    if (!isCurrentOpen() || objRaw == INVALID_LIR_ID) {
        return INVALID_LIR_ID;
    }
    uint32_t snapObj = newTemp(cur->object->type, "_hobj");
    emitCopy(snapObj, objRaw, cur->object->type, cur->loc);
    uint32_t off = newTemp(m_hir->types.ulongType(), "_hoff");
    if (isClassAnchor) {
        LirInst hf{LirOp::HeapOffField, cur->loc, m_hir->types.ulongType(), cur->object->type, off};
        hf.immSubKind = 1u;
        hf.targetId = cur->fieldIndex;
        emit(std::move(hf));
    } else {
        uint32_t rawIdx = lowerExpr(*cur->indexExpr);
        if (!isCurrentOpen() || rawIdx == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        LirInst hr{LirOp::HeapOffRawElem, cur->loc, m_hir->types.ulongType(), cur->object->type, off, snapObj, rawIdx};
        emit(std::move(hr));
    }
    for (size_t i = steps.size(); i > 0; --i) {
        const auto& st = steps[i - 1];
        if (st.isField) {
            LirInst hf{LirOp::HeapOffField, st.loc, m_hir->types.ulongType(), st.containerType, off};
            hf.immSubKind = 0u;
            hf.targetId = st.fieldIndex;
            emit(std::move(hf));
        } else {
            uint32_t idxLocal = lowerExpr(*st.indexExpr);
            if (!isCurrentOpen() || idxLocal == INVALID_LIR_ID) {
                return INVALID_LIR_ID;
            }
            uint32_t arrLen = m_hir->types.get(st.containerType).arrayLen;
            LirInst bc{LirOp::BoundsCheck, st.loc, m_hir->types.intType(), INVALID_TYPE_ID, INVALID_LIR_ID, idxLocal};
            bc.immU64 = arrLen;
            emit(std::move(bc));
            LirInst hi{LirOp::HeapOffIndex, st.loc, m_hir->types.ulongType(), st.containerType, off, idxLocal};
            emit(std::move(hi));
        }
    }
    uint32_t dst = newTemp(expr.type, "");
    emit(LirInst{LirOp::HeapOffGet, expr.loc, expr.type, INVALID_TYPE_ID, dst, snapObj, off});
    return dst;
}

uint32_t Lowering::lowerMemberAccessExpr(const HirExpr& expr) {
    switch (expr.kind) {
    case HirExpr::Kind::GlobalRef: {
        uint32_t dst = newTemp(expr.type, "");
        LirInst inst{LirOp::LoadGlobal, expr.loc, expr.type, INVALID_TYPE_ID, dst};
        inst.targetId = expr.symbolId;
        emit(std::move(inst));
        return dst;
    }
    case HirExpr::Kind::FieldAccess: {
        if (uint32_t hr = tryLowerHeapOffsetRead(expr); hr != INVALID_LIR_ID || !isCurrentOpen()) {
            return hr;
        }
        uint32_t obj = lowerExpr(*expr.object);
        if (!isCurrentOpen() || obj == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(expr.type, "");
        LirInst fg{LirOp::FieldGet, expr.loc, expr.type, expr.object->type, dst, obj};
        fg.targetId = expr.fieldIndex;
        emit(std::move(fg));
        return dst;
    }
    case HirExpr::Kind::ClassFieldAccess: {
        uint32_t obj = lowerExpr(*expr.object);
        if (!isCurrentOpen() || obj == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(expr.type, "");
        LirInst fg{LirOp::ClassFieldGet, expr.loc, expr.type, expr.object->type, dst, obj};
        fg.targetId = expr.fieldIndex;
        emit(std::move(fg));
        return dst;
    }
    case HirExpr::Kind::PropGetCall: {
        uint32_t obj = lowerExpr(*expr.object);
        if (!isCurrentOpen() || obj == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        bool hasPropRes = (expr.type != m_hir->types.unitType() && expr.type != m_hir->types.nothingType());
        uint32_t dst = hasPropRes ? newTemp(expr.type, "") : INVALID_LIR_ID;
        if (expr.isVirtualProp) {
            LirInst vc{LirOp::VCall, expr.loc, expr.type, expr.object->type, dst, obj};
            vc.immU64 = expr.vcallIfaceHash;
            vc.targetId = expr.vcallSlotIdx;
            vc.args.push_back(obj);
            emit(std::move(vc));
        } else {
            LirInst call{LirOp::Call, expr.loc, expr.type, INVALID_TYPE_ID, dst};
            call.targetId = m_hirFuncToLirId[expr.symbolId];
            call.args.push_back(obj);
            emit(std::move(call));
        }
        return dst;
    }
    case HirExpr::Kind::ClassAlloc: {
        uint32_t dst = newTemp(expr.type, "");
        LirInst al{LirOp::ClassAlloc, expr.loc, expr.type, INVALID_TYPE_ID, dst};
        emit(std::move(al));
        return dst;
    }
    case HirExpr::Kind::GetSingleton: {
        uint32_t dst = newTemp(expr.type, "");
        LirInst gs{LirOp::GetSingleton, expr.loc, expr.type, INVALID_TYPE_ID, dst};
        gs.targetId = expr.symbolId;
        emit(std::move(gs));
        return dst;
    }
    case HirExpr::Kind::IndexAccess: {
        if (uint32_t hr = tryLowerHeapOffsetRead(expr); hr != INVALID_LIR_ID || !isCurrentOpen()) {
            return hr;
        }
        uint32_t obj = lowerExpr(*expr.object);
        if (!isCurrentOpen() || obj == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t idx = lowerExpr(*expr.indexExpr);
        if (!isCurrentOpen() || idx == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t arrLen = m_hir->types.get(expr.object->type).arrayLen;
        LirInst bc{LirOp::BoundsCheck, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, INVALID_LIR_ID, idx};
        bc.immU64 = arrLen;
        emit(std::move(bc));

        uint32_t dst = newTemp(expr.type, "");
        emit(LirInst{LirOp::ArrayGet, expr.loc, expr.type, expr.object->type, dst, obj, idx});
        return dst;
    }
    case HirExpr::Kind::RawArrayAlloc: {
        uint32_t lenLocal = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || lenLocal == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(expr.type, "");
        emit(LirInst{LirOp::RawArrayNew, expr.loc, expr.type, INVALID_TYPE_ID, dst, lenLocal});
        return dst;
    }
    case HirExpr::Kind::RawArrayLen: {
        uint32_t arrLocal = lowerExpr(*expr.object);
        if (!isCurrentOpen() || arrLocal == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(expr.type, "");
        emit(LirInst{LirOp::RawArrayLen, expr.loc, expr.type, expr.object->type, dst, arrLocal});
        return dst;
    }
    case HirExpr::Kind::RawArrayGet: {
        uint32_t arrLocal = lowerExpr(*expr.object);
        if (!isCurrentOpen() || arrLocal == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t idxLocal = lowerExpr(*expr.indexExpr);
        if (!isCurrentOpen() || idxLocal == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(expr.type, "");
        emit(LirInst{LirOp::RawArrayGet, expr.loc, expr.type, expr.object->type, dst, arrLocal, idxLocal});
        return dst;
    }
    case HirExpr::Kind::RawArrayCopy: {
        std::vector<uint32_t> argLocals;
        for (const auto& a : expr.callArgs) {
            uint32_t al = lowerExpr(*a.value);
            if (!isCurrentOpen() || al == INVALID_LIR_ID) {
                return INVALID_LIR_ID;
            }
            argLocals.push_back(al);
        }
        LirInst cp{LirOp::RawArrayCopy, expr.loc, m_hir->types.unitType(), INVALID_TYPE_ID, INVALID_LIR_ID};
        cp.args = std::move(argLocals);
        emit(std::move(cp));
        return INVALID_LIR_ID;
    }
    case HirExpr::Kind::RawArrayClear: {
        std::vector<uint32_t> argLocals;
        for (const auto& a : expr.callArgs) {
            uint32_t al = lowerExpr(*a.value);
            if (!isCurrentOpen() || al == INVALID_LIR_ID) {
                return INVALID_LIR_ID;
            }
            argLocals.push_back(al);
        }
        LirInst cl{LirOp::RawArrayClear, expr.loc, m_hir->types.unitType(), INVALID_TYPE_ID, INVALID_LIR_ID};
        cl.args = std::move(argLocals);
        emit(std::move(cl));
        return INVALID_LIR_ID;
    }
    default:
        return INVALID_LIR_ID;
    }
}

uint32_t Lowering::lowerUnaryOrBuiltinExpr(const HirExpr& expr) {
    switch (expr.kind) {
    case HirExpr::Kind::Unary: {
        uint32_t val = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || val == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        if (expr.unaryOp == UnaryOp::Plus) {
            return val;
        }
        uint32_t dst = newTemp(expr.type, "");
        emit(LirInst{(expr.unaryOp == UnaryOp::Minus) ? LirOp::Neg : LirOp::Not, expr.loc, expr.type, INVALID_TYPE_ID, dst, val});
        return dst;
    }
    case HirExpr::Kind::IntInv: {
        uint32_t val = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || val == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(expr.type, "");
        emit(LirInst{LirOp::Inv, expr.loc, expr.type, INVALID_TYPE_ID, dst, val});
        return dst;
    }
    case HirExpr::Kind::NumCast: {
        uint32_t val = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || val == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        if (expr.operand->type == expr.type) {
            return val;
        }
        uint32_t dst = newTemp(expr.type, "");
        emit(LirInst{LirOp::NumCast, expr.loc, expr.type, expr.operand->type, dst, val});
        return dst;
    }
    case HirExpr::Kind::CharFromInt: {
        uint32_t val = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || val == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(m_hir->types.charType(), "");
        emit(LirInst{LirOp::CharFromInt, expr.loc, m_hir->types.charType(), INVALID_TYPE_ID, dst, val});
        return dst;
    }
    case HirExpr::Kind::CharCode: {
        uint32_t val = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || val == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(m_hir->types.intType(), "");
        emit(LirInst{LirOp::CharCode, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, dst, val});
        return dst;
    }
    case HirExpr::Kind::FloatToBits: {
        uint32_t val = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || val == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(expr.type, "");
        emit(LirInst{LirOp::FloatToBits, expr.loc, expr.type, expr.operand->type, dst, val});
        return dst;
    }
    case HirExpr::Kind::FloatFromBits: {
        uint32_t val = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || val == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(expr.type, "");
        emit(LirInst{LirOp::FloatFromBits, expr.loc, expr.type, expr.operand->type, dst, val});
        return dst;
    }
    case HirExpr::Kind::StringLen: {
        uint32_t val = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || val == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(m_hir->types.intType(), "");
        emit(LirInst{LirOp::StrLen, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, dst, val});
        return dst;
    }
    case HirExpr::Kind::StringTrimIndent: {
        uint32_t val = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || val == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(m_hir->types.stringType(), "");
        emit(LirInst{LirOp::StrTrimIndent, expr.loc, m_hir->types.stringType(), INVALID_TYPE_ID, dst, val});
        return dst;
    }
    case HirExpr::Kind::Panic: {
        uint32_t msgLocal = expr.operand ? lowerExpr(*expr.operand) : INVALID_LIR_ID;
        if (!isCurrentOpen() || msgLocal == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        LirInst p{LirOp::Panic, expr.loc, m_hir->types.nothingType(), INVALID_TYPE_ID, INVALID_LIR_ID, msgLocal};
        emit(std::move(p));
        terminateUnreachable(expr.loc);
        return INVALID_LIR_ID;
    }
    case HirExpr::Kind::ToString: {
        if (expr.operand->type == m_hir->types.unitType()) {
            uint32_t dummy = INVALID_LIR_ID;
            lowerExpr(*expr.operand);
            return lowerToString(dummy, m_hir->types.unitType(), expr.loc);
        }
        uint32_t val = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || val == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        return lowerToString(val, expr.operand->type, expr.loc);
    }
    case HirExpr::Kind::HashCode: {
        if (expr.operand->type == m_hir->types.unitType()) {
            lowerExpr(*expr.operand);
            uint32_t dst = newTemp(m_hir->types.intType(), "");
            LirInst z{LirOp::ConstInt, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, dst};
            emit(std::move(z));
            return dst;
        }
        uint32_t val = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || val == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        return lowerHashCode(val, expr.operand->type, expr.loc);
    }
    case HirExpr::Kind::AnyToString: {
        uint32_t val = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || val == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(m_hir->types.stringType(), "");
        emit(LirInst{LirOp::AnyToString, expr.loc, m_hir->types.stringType(), INVALID_TYPE_ID, dst, val});
        return dst;
    }
    case HirExpr::Kind::AnyHashCode: {
        uint32_t val = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || val == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(m_hir->types.intType(), "");
        emit(LirInst{LirOp::AnyHash, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, dst, val});
        return dst;
    }
    case HirExpr::Kind::UncheckedRefCast: {
        uint32_t src = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || src == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(expr.type, "");
        emitCopy(dst, src, expr.type, expr.loc);
        return dst;
    }
    default:
        return INVALID_LIR_ID;
    }
}

uint32_t Lowering::lowerEqualityExpr(const HirExpr& expr) {
    switch (expr.kind) {
    case HirExpr::Kind::Equals: {
        uint32_t l = lowerExpr(*expr.lhs);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        uint32_t r = lowerExpr(*expr.rhs);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        TypeId lt = expr.lhs->type;
        TypeId rt = expr.rhs->type;
        if (lt == m_hir->types.nullableNothingType() && rt == m_hir->types.nullableNothingType()) {
            uint32_t dst = newTemp(m_hir->types.booleanType(), "");
            LirInst tb{LirOp::ConstBool, expr.loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst};
            tb.immBool = true;
            emit(std::move(tb));
            return dst;
        }
        if (lt == m_hir->types.nullableNothingType()) {
            return lowerIsNullCheck(r, rt, expr.loc);
        }
        if (rt == m_hir->types.nullableNothingType()) {
            return lowerIsNullCheck(l, lt, expr.loc);
        }
        return lowerEquals(l, r, lt, expr.loc);
    }
    case HirExpr::Kind::AnyEquals: {
        uint32_t l = lowerExpr(*expr.lhs);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        uint32_t r = lowerExpr(*expr.rhs);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        if (expr.lhs->type == m_hir->types.nullableNothingType()) {
            l = newTemp(m_hir->types.anyRefType(), "");
            emit(LirInst{LirOp::ZeroInit, expr.loc, m_hir->types.anyRefType(), INVALID_TYPE_ID, l});
        }
        if (expr.rhs->type == m_hir->types.nullableNothingType()) {
            r = newTemp(m_hir->types.anyRefType(), "");
            emit(LirInst{LirOp::ZeroInit, expr.loc, m_hir->types.anyRefType(), INVALID_TYPE_ID, r});
        }
        uint32_t dst = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::AnyEq, expr.loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst, l, r});
        return dst;
    }
    case HirExpr::Kind::RefEq:
    case HirExpr::Kind::RefNeq: {
        uint32_t l = lowerExpr(*expr.lhs);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        uint32_t r = lowerExpr(*expr.rhs);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        if (expr.lhs->type == m_hir->types.nullableNothingType()) {
            l = newTemp(m_hir->types.anyRefType(), "");
            emit(LirInst{LirOp::ZeroInit, expr.loc, m_hir->types.anyRefType(), INVALID_TYPE_ID, l});
        }
        if (expr.rhs->type == m_hir->types.nullableNothingType()) {
            r = newTemp(m_hir->types.anyRefType(), "");
            emit(LirInst{LirOp::ZeroInit, expr.loc, m_hir->types.anyRefType(), INVALID_TYPE_ID, r});
        }
        uint32_t dst = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{(expr.kind == HirExpr::Kind::RefEq) ? LirOp::RefEq : LirOp::RefNe, expr.loc, m_hir->types.booleanType(), INVALID_TYPE_ID, dst, l, r});
        return dst;
    }
    default:
        return INVALID_LIR_ID;
    }
}

uint32_t Lowering::lowerRangeInExpr(const HirExpr& expr, uint32_t l, uint32_t r) {
    TypeId contType = expr.rhs->type;
    TypeId elemType = expr.lhs->type;
    uint32_t inRes = newTemp(m_hir->types.booleanType(), "");
    if (m_hir->types.get(contType).kind == TypeKind::Range) {
        emit(LirInst{LirOp::RangeContains, expr.loc, contType, elemType, inRes, l, r});
    } else {
        uint32_t arrLen = m_hir->types.get(contType).arrayLen;
        uint32_t idx = newTemp(m_hir->types.intType(), "");
        emit(LirInst{LirOp::ConstInt, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, idx});
        LirInst fb{LirOp::ConstBool, expr.loc, m_hir->types.booleanType(), INVALID_TYPE_ID, inRes};
        fb.immBool = false;
        emit(std::move(fb));
        uint32_t condBB = newBlock("in_cond");
        uint32_t bodyBB = newBlock("in_body");
        uint32_t hitBB = newBlock("in_hit");
        uint32_t stepBB = newBlock("in_step");
        uint32_t endBB = newBlock("in_end");
        terminateJump(condBB, expr.loc);
        switchToBlock(condBB);
        uint32_t lenC = newTemp(m_hir->types.intType(), "");
        LirInst lc{LirOp::ConstInt, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, lenC};
        lc.immU64 = arrLen;
        emit(std::move(lc));
        uint32_t hasMore = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::Lt, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, hasMore, idx, lenC});
        terminateBranch(hasMore, bodyBB, endBB, expr.loc);
        switchToBlock(bodyBB);
        uint32_t el = newTemp(elemType, "");
        emit(LirInst{LirOp::ArrayGet, expr.loc, elemType, contType, el, r, idx});
        uint32_t eqEl = lowerEquals(l, el, elemType, expr.loc);
        terminateBranch(eqEl, hitBB, stepBB, expr.loc);
        switchToBlock(hitBB);
        LirInst tb{LirOp::ConstBool, expr.loc, m_hir->types.booleanType(), INVALID_TYPE_ID, inRes};
        tb.immBool = true;
        emit(std::move(tb));
        terminateJump(endBB, expr.loc);
        switchToBlock(stepBB);
        uint32_t one = newTemp(m_hir->types.intType(), "");
        LirInst o1{LirOp::ConstInt, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, one};
        o1.immU64 = 1ULL;
        emit(std::move(o1));
        uint32_t nxt = newTemp(m_hir->types.intType(), "");
        emit(LirInst{LirOp::Add, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, nxt, idx, one});
        emitCopy(idx, nxt, m_hir->types.intType(), expr.loc);
        terminateJump(condBB, expr.loc);
        switchToBlock(endBB);
    }
    if (expr.binaryOp == HirBinaryOp::RangeNotIn) {
        uint32_t neg = newTemp(m_hir->types.booleanType(), "");
        emit(LirInst{LirOp::Not, expr.loc, m_hir->types.booleanType(), INVALID_TYPE_ID, neg, inRes});
        return neg;
    }
    return inRes;
}

uint32_t Lowering::lowerBinaryExpr(const HirExpr& expr) {
    if (expr.binaryOp == HirBinaryOp::And || expr.binaryOp == HirBinaryOp::Or) {
        return lowerShortCircuit(expr);
    }
    uint32_t l = lowerExpr(*expr.lhs);
    if (!isCurrentOpen() || l == INVALID_LIR_ID) {
        return INVALID_LIR_ID;
    }
    uint32_t r = lowerExpr(*expr.rhs);
    if (!isCurrentOpen() || r == INVALID_LIR_ID) {
        return INVALID_LIR_ID;
    }
    if (expr.binaryOp == HirBinaryOp::RangeIn || expr.binaryOp == HirBinaryOp::RangeNotIn) {
        return lowerRangeInExpr(expr, l, r);
    }

    uint32_t dst = newTemp(expr.type, "");
    LirInst inst;
    inst.loc = expr.loc;
    inst.dst = dst;
    inst.lhs = l;
    inst.rhs = r;
    inst.type = expr.type;

    switch (expr.binaryOp) {
    case HirBinaryOp::Add:
        inst.op = LirOp::Add;
        break;
    case HirBinaryOp::Sub:
        inst.op = LirOp::Sub;
        break;
    case HirBinaryOp::Mul:
        inst.op = LirOp::Mul;
        break;
    case HirBinaryOp::Div:
        inst.op = LirOp::Div;
        break;
    case HirBinaryOp::Rem:
        inst.op = LirOp::Rem;
        break;
    case HirBinaryOp::BitAnd:
        inst.op = LirOp::BitAnd;
        break;
    case HirBinaryOp::BitOr:
        inst.op = LirOp::BitOr;
        break;
    case HirBinaryOp::BitXor:
        inst.op = LirOp::BitXor;
        break;
    case HirBinaryOp::Shl:
        inst.op = LirOp::Shl;
        break;
    case HirBinaryOp::Shr:
        inst.op = LirOp::Shr;
        break;
    case HirBinaryOp::Ushr:
        inst.op = LirOp::Ushr;
        break;
    case HirBinaryOp::Lt:
        inst.op = LirOp::Lt;
        inst.type = expr.lhs->type;
        break;
    case HirBinaryOp::Le:
        inst.op = LirOp::Le;
        inst.type = expr.lhs->type;
        break;
    case HirBinaryOp::Gt:
        inst.op = LirOp::Gt;
        inst.type = expr.lhs->type;
        break;
    case HirBinaryOp::Ge:
        inst.op = LirOp::Ge;
        inst.type = expr.lhs->type;
        break;
    case HirBinaryOp::Eq:
        inst.op = LirOp::Eq;
        inst.type = expr.lhs->type;
        break;
    case HirBinaryOp::Neq:
        inst.op = LirOp::Ne;
        inst.type = expr.lhs->type;
        break;
    case HirBinaryOp::StringConcat:
        inst.op = LirOp::StrConcat;
        break;
    case HirBinaryOp::CharAddInt:
        inst.op = LirOp::CharAddInt;
        break;
    case HirBinaryOp::CharSubInt:
        inst.op = LirOp::CharSubInt;
        break;
    case HirBinaryOp::CharSubChar:
        inst.op = LirOp::CharSubChar;
        break;
    case HirBinaryOp::RangeTo:
        inst.op = LirOp::RangeMake;
        inst.immSubKind = 0u;
        break;
    case HirBinaryOp::RangeUntil:
        inst.op = LirOp::RangeMake;
        inst.immSubKind = 1u;
        break;
    case HirBinaryOp::RangeDownTo:
        inst.op = LirOp::RangeMake;
        inst.immSubKind = 2u;
        break;
    case HirBinaryOp::RangeStep:
        inst.op = LirOp::RangeSetStep;
        inst.srcType = expr.rhs->type;
        break;
    default:
        break;
    }
    emit(std::move(inst));
    return dst;
}

uint32_t Lowering::lowerCallOrConstructExpr(const HirExpr& expr) {
    const auto& callee = m_hir->functions[expr.symbolId];
    std::vector<TypeId> pTypes;
    pTypes.reserve(callee.params.size());
    for (const auto& p : callee.params) {
        pTypes.push_back(p.type);
    }
    if (expr.kind == HirExpr::Kind::StructConstruct) {
        if (!expr.closureCaptureExprs.empty()) {
            size_t capCount = expr.closureCaptureExprs.size();
            size_t userCount = pTypes.size() - capCount;
            std::vector<uint32_t> slotLocals(pTypes.size(), INVALID_LIR_ID);
            const std::vector<uint32_t>* savedCallSlots = m_curCallParamSlots;
            for (const auto& ca : expr.callArgs) {
                m_curCallParamSlots = ca.defaultSlot ? &slotLocals : savedCallSlots;
                uint32_t v = lowerExpr(*ca.value);
                if (!isCurrentOpen()) {
                    m_curCallParamSlots = savedCallSlots;
                    return INVALID_LIR_ID;
                }
                uint32_t argLocal = ensureUnitLocal(v, pTypes[ca.paramIndex], expr.loc);
                if (ca.value->type != pTypes[ca.paramIndex] && ca.value->type != m_hir->types.unitType() && pTypes[ca.paramIndex] != m_hir->types.unitType()) {
                    uint32_t coerced = newTemp(pTypes[ca.paramIndex], "");
                    emitCopy(coerced, argLocal, pTypes[ca.paramIndex], expr.loc);
                    argLocal = coerced;
                }
                slotLocals[ca.paramIndex] = argLocal;
            }
            m_curCallParamSlots = savedCallSlots;
            for (size_t ci = 0; ci < capCount; ++ci) {
                uint32_t v = lowerExpr(*expr.closureCaptureExprs[ci]);
                if (!isCurrentOpen()) {
                    return INVALID_LIR_ID;
                }
                slotLocals[userCount + ci] = ensureUnitLocal(v, pTypes[userCount + ci], expr.loc);
            }
            uint32_t dst = newTemp(expr.type, "");
            LirInst inst{LirOp::Call, expr.loc, expr.type, INVALID_TYPE_ID, dst};
            inst.targetId = m_hirFuncToLirId[expr.symbolId];
            inst.args = std::move(slotLocals);
            emit(std::move(inst));
            return dst;
        }
        auto capIt = m_hir->localTypeCaptures.find(callee.ownerStructType);
        if (capIt != m_hir->localTypeCaptures.end() && !capIt->second.empty()) {
            const auto& caps = capIt->second;
            size_t userCount = pTypes.size() - caps.size();
            std::vector<uint32_t> slotLocals(pTypes.size(), INVALID_LIR_ID);
            const std::vector<uint32_t>* savedCallSlots = m_curCallParamSlots;
            for (const auto& ca : expr.callArgs) {
                m_curCallParamSlots = ca.defaultSlot ? &slotLocals : savedCallSlots;
                uint32_t v = lowerExpr(*ca.value);
                if (!isCurrentOpen()) {
                    m_curCallParamSlots = savedCallSlots;
                    return INVALID_LIR_ID;
                }
                uint32_t argLocal = ensureUnitLocal(v, pTypes[ca.paramIndex], expr.loc);
                if (ca.value->type != pTypes[ca.paramIndex] && ca.value->type != m_hir->types.unitType() && pTypes[ca.paramIndex] != m_hir->types.unitType()) {
                    uint32_t coerced = newTemp(pTypes[ca.paramIndex], "");
                    emitCopy(coerced, argLocal, pTypes[ca.paramIndex], expr.loc);
                    argLocal = coerced;
                }
                slotLocals[ca.paramIndex] = argLocal;
            }
            m_curCallParamSlots = savedCallSlots;
            uint32_t outerSelfRecv = expr.object ? lowerExpr(*expr.object) : INVALID_LIR_ID;
            for (size_t ci = 0; ci < caps.size(); ++ci) {
                const auto& cap = caps[ci];
                uint32_t capVal = INVALID_LIR_ID;
                if (outerSelfRecv != INVALID_LIR_ID) {
                    capVal = newTemp(cap.type, "");
                    bool isCls = (m_hir->types.get(callee.ownerStructType).kind == TypeKind::Class);
                    LirInst fg{isCls ? LirOp::ClassFieldGet : LirOp::FieldGet, expr.loc, cap.type, callee.ownerStructType, capVal, outerSelfRecv};
                    fg.targetId = cap.innerParamIndex;
                    emit(std::move(fg));
                } else if (m_curHirFunc != nullptr && m_curHirFunc->ownerStructType == callee.ownerStructType && !m_hirLocalMap.empty() && m_hirLocalMap[0] != INVALID_LIR_ID) {
                    // 在局部类自身方法或构造器内部递归构造时，从 this 捕获字段读取
                    capVal = newTemp(cap.type, "");
                    bool isCls = (m_hir->types.get(callee.ownerStructType).kind == TypeKind::Class);
                    LirInst fg{isCls ? LirOp::ClassFieldGet : LirOp::FieldGet, expr.loc, cap.type, callee.ownerStructType, capVal, m_hirLocalMap[0]};
                    fg.targetId = cap.innerParamIndex;
                    emit(std::move(fg));
                } else if (cap.outerVarId < m_hirLocalMap.size() && m_hirLocalMap[cap.outerVarId] != INVALID_LIR_ID) {
                    capVal = m_hirLocalMap[cap.outerVarId];
                }
                slotLocals[userCount + ci] = capVal;
            }
            uint32_t dst = newTemp(expr.type, "");
            LirInst inst{LirOp::Call, expr.loc, expr.type, INVALID_TYPE_ID, dst};
            inst.targetId = m_hirFuncToLirId[expr.symbolId];
            inst.args = std::move(slotLocals);
            emit(std::move(inst));
            return dst;
        }
    }
    return lowerCallArgsAndEmit(expr.symbolId, expr.callArgs, pTypes, false, INVALID_LIR_ID, expr.type, expr.loc);
}

uint32_t Lowering::lowerVirtualCallExpr(const HirExpr& expr) {
    uint32_t recvLocal = lowerExpr(*expr.object);
    if (!isCurrentOpen() || recvLocal == INVALID_LIR_ID) {
        return INVALID_LIR_ID;
    }
    std::vector<uint32_t> argLocals(1 + expr.callArgs.size(), INVALID_LIR_ID);
    argLocals[0] = recvLocal;
    const std::vector<uint32_t>* savedCallSlots = m_curCallParamSlots;
    for (const auto& ca : expr.callArgs) {
        m_curCallParamSlots = ca.defaultSlot ? &argLocals : savedCallSlots;
        uint32_t v = lowerExpr(*ca.value);
        if (!isCurrentOpen()) {
            m_curCallParamSlots = savedCallSlots;
            return INVALID_LIR_ID;
        }
        uint32_t uv = ensureUnitLocal(v, ca.value->type, expr.loc);
        argLocals[1 + ca.paramIndex] = uv;
    }
    m_curCallParamSlots = savedCallSlots;
    bool hasResult = expr.type != m_hir->types.unitType() && expr.type != m_hir->types.nothingType();
    uint32_t dst = hasResult ? newTemp(expr.type, "") : INVALID_LIR_ID;
    LirInst vc;
    vc.op = LirOp::VCall;
    vc.loc = expr.loc;
    vc.type = expr.type;
    vc.srcType = expr.object->type;
    vc.dst = dst;
    vc.lhs = recvLocal;
    vc.immU64 = expr.vcallIfaceHash;
    vc.targetId = expr.vcallSlotIdx;
    vc.args = std::move(argLocals);
    emit(std::move(vc));
    if (expr.type == m_hir->types.nothingType()) {
        terminateUnreachable(expr.loc);
    }
    return dst;
}

uint32_t Lowering::lowerMethodCallExpr(const HirExpr& expr) {
    const auto& callee = m_hir->functions[expr.symbolId];
    std::vector<TypeId> pTypes;
    for (const auto& p : callee.params) {
        pTypes.push_back(p.type);
    }
    if (expr.isMutatingCall) {
        ResolvedLValue rlv = resolveLValueOnce(expr.mutatingLValue);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        TypeId leafType = rlv.steps.empty() ? rlv.rootType : rlv.steps.back().resultType;
        bool leafIsNullableVal = m_hir->types.isNullableValue(leafType);
        if ((rlv.rootKind == HirLValue::RootKind::This || rlv.rootKind == HirLValue::RootKind::Local) && rlv.steps.empty() && !leafIsNullableVal) {
            // 直接传本地/this 引用并在传入前先求值参数
            uint32_t ret = lowerCallArgsAndEmit(expr.symbolId, expr.callArgs, pTypes, true, rlv.rootId, expr.type, expr.loc);
            return ret;
        }
        std::vector<uint32_t> chain;
        uint32_t leafVal = readLValueChain(rlv, chain, expr.loc);
        if (leafIsNullableVal) {
            TypeId unwrappedType = m_hir->types.unwrapNullable(leafType);
            uint32_t recvCopy = newTemp(unwrappedType, "");
            emit(LirInst{LirOp::NullableGetVal, expr.loc, unwrappedType, leafType, recvCopy, leafVal});
            uint32_t ret = lowerCallArgsAndEmit(expr.symbolId, expr.callArgs, pTypes, true, recvCopy, expr.type, expr.loc);
            if (isCurrentOpen()) {
                uint32_t wrapped = newTemp(leafType, "");
                emit(LirInst{LirOp::NullableSetVal, expr.loc, leafType, unwrappedType, wrapped, recvCopy});
                writeLValueChain(rlv, chain, wrapped, expr.loc);
            }
            return ret;
        }
        uint32_t recvCopy = newTemp(leafType, "");
        emitCopy(recvCopy, leafVal, leafType, expr.loc);
        uint32_t ret = lowerCallArgsAndEmit(expr.symbolId, expr.callArgs, pTypes, true, recvCopy, expr.type, expr.loc);
        if (isCurrentOpen()) {
            writeLValueChain(rlv, chain, recvCopy, expr.loc);
        }
        return ret;
    }
    uint32_t recvLocal = lowerExpr(*expr.object);
    if (!isCurrentOpen() || recvLocal == INVALID_LIR_ID) {
        return INVALID_LIR_ID;
    }
    return lowerCallArgsAndEmit(expr.symbolId, expr.callArgs, pTypes, true, recvLocal, expr.type, expr.loc);
}

uint32_t Lowering::lowerDataCopyCallExpr(const HirExpr& expr) {
    uint32_t recvLocal = lowerExpr(*expr.object);
    if (!isCurrentOpen() || recvLocal == INVALID_LIR_ID) {
        return INVALID_LIR_ID;
    }
    const auto& ctorFn = m_hir->functions[expr.symbolId];
    bool isCls = (m_hir->types.get(expr.object->type).kind == TypeKind::Class);
    auto capIt = m_hir->localTypeCaptures.find(expr.object->type);
    size_t capCount = (capIt != m_hir->localTypeCaptures.end()) ? capIt->second.size() : 0u;
    size_t userCount = ctorFn.params.size() - capCount;
    std::vector<uint32_t> argLocals(ctorFn.params.size(), INVALID_LIR_ID);
    for (const auto& ca : expr.callArgs) {
        uint32_t v = lowerExpr(*ca.value);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        uint32_t argLocal = ensureUnitLocal(v, ctorFn.params[ca.paramIndex].type, expr.loc);
        if (ca.value->type != ctorFn.params[ca.paramIndex].type && ca.value->type != m_hir->types.unitType() && ctorFn.params[ca.paramIndex].type != m_hir->types.unitType()) {
            uint32_t coerced = newTemp(ctorFn.params[ca.paramIndex].type, "");
            emitCopy(coerced, argLocal, ctorFn.params[ca.paramIndex].type, expr.loc);
            argLocal = coerced;
        }
        argLocals[ca.paramIndex] = argLocal;
    }
    for (size_t pi = 0; pi < userCount; ++pi) {
        if (argLocals[pi] == INVALID_LIR_ID) {
            uint32_t fVal = newTemp(ctorFn.params[pi].type, "");
            LirInst fg{isCls ? LirOp::ClassFieldGet : LirOp::FieldGet, expr.loc, ctorFn.params[pi].type, expr.object->type, fVal, recvLocal};
            fg.targetId = static_cast<uint32_t>(pi);
            emit(std::move(fg));
            argLocals[pi] = fVal;
        }
    }
    if (capCount > 0u) {
        for (size_t ci = 0; ci < capCount; ++ci) {
            uint32_t fVal = newTemp(capIt->second[ci].type, "");
            LirInst fg{isCls ? LirOp::ClassFieldGet : LirOp::FieldGet, expr.loc, capIt->second[ci].type, expr.object->type, fVal, recvLocal};
            fg.targetId = capIt->second[ci].innerParamIndex;
            emit(std::move(fg));
            argLocals[userCount + ci] = fVal;
        }
    }
    uint32_t dst = newTemp(expr.type, "");
    LirInst call{LirOp::Call, expr.loc, expr.type, INVALID_TYPE_ID, dst};
    call.targetId = m_hirFuncToLirId[expr.symbolId];
    call.args = std::move(argLocals);
    emit(std::move(call));
    return dst;
}

uint32_t Lowering::lowerLocalFuncCallExpr(const HirExpr& expr) {
    uint32_t liftedId = m_localFuncToLirId[expr.symbolId];
    size_t totalParamCount = (liftedId >= m_numBaseLirFuncs) ? m_liftedFuncs[liftedId - m_numBaseLirFuncs].paramTypes.size() : m_mod->functions[liftedId].paramTypes.size();
    size_t userParamCount = totalParamCount - m_localFuncCaptures[expr.symbolId].size();
    std::vector<uint32_t> argLocals(totalParamCount, INVALID_LIR_ID);
    const std::vector<uint32_t>* savedCallSlots = m_curCallParamSlots;
    // 递归降级实参时可能追加闭包并使原函数引用失效
    auto targetFn = [&]() -> const LirFunction& { return (liftedId >= m_numBaseLirFuncs) ? m_liftedFuncs[liftedId - m_numBaseLirFuncs] : m_mod->functions[liftedId]; };
    for (const auto& ca : expr.callArgs) {
        m_curCallParamSlots = ca.defaultSlot ? &argLocals : savedCallSlots;
        uint32_t v = lowerExpr(*ca.value);
        if (!isCurrentOpen()) {
            m_curCallParamSlots = savedCallSlots;
            return INVALID_LIR_ID;
        }
        TypeId pt = (ca.paramIndex < targetFn().paramTypes.size()) ? targetFn().paramTypes[ca.paramIndex] : ca.value->type;
        argLocals[ca.paramIndex] = ensureUnitLocal(v, pt, expr.loc);
    }
    m_curCallParamSlots = savedCallSlots;
    if (!expr.closureCaptureExprs.empty()) {
        for (size_t ci = 0; ci < expr.closureCaptureExprs.size() && userParamCount + ci < argLocals.size(); ++ci) {
            uint32_t v = lowerExpr(*expr.closureCaptureExprs[ci]);
            if (!isCurrentOpen()) {
                return INVALID_LIR_ID;
            }
            TypeId pt = ((userParamCount + ci) < targetFn().paramTypes.size()) ? targetFn().paramTypes[userParamCount + ci] : expr.closureCaptureExprs[ci]->type;
            argLocals[userParamCount + ci] = ensureUnitLocal(v, pt, expr.loc);
        }
    } else {
        // 追加捕获的外层 val/参数
        bool foundInActive = false;
        for (const auto& active : m_activeLocalFuncStack) {
            if (active.localFuncId == expr.symbolId) {
                for (size_t ci = 0; ci < active.captureLirLocals.size(); ++ci) {
                    argLocals[userParamCount + ci] = active.captureLirLocals[ci];
                }
                foundInActive = true;
                break;
            }
        }
        if (!foundInActive) {
            const auto& caps = m_localFuncCaptures[expr.symbolId];
            for (size_t ci = 0; ci < caps.size(); ++ci) {
                argLocals[userParamCount + ci] = m_hirLocalMap[caps[ci].outerVarId];
            }
        }
    }
    bool hasRes = expr.type != m_hir->types.unitType() && expr.type != m_hir->types.nothingType();
    uint32_t dst = hasRes ? newTemp(expr.type, "") : INVALID_LIR_ID;
    LirInst call{LirOp::Call, expr.loc, expr.type, INVALID_TYPE_ID, dst};
    call.targetId = liftedId;
    call.args = std::move(argLocals);
    emit(std::move(call));
    if (expr.type == m_hir->types.nothingType()) {
        terminateUnreachable(expr.loc);
    }
    return dst;
}

uint32_t Lowering::lowerClosureCreateExpr(const HirExpr& expr) {
    std::vector<uint32_t> capLocals;
    capLocals.reserve(expr.closureCaptureExprs.size());
    for (const auto& ce : expr.closureCaptureExprs) {
        uint32_t v = lowerExpr(*ce);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        capLocals.push_back(ensureUnitLocal(v, ce->type, expr.loc));
    }
    uint32_t envLocal = INVALID_LIR_ID;
    if (m_hir->types.isValid(expr.closureEnvType)) {
        envLocal = newTemp(expr.closureEnvType, "__env");
        emit(LirInst{LirOp::ClassAlloc, expr.loc, expr.closureEnvType, INVALID_TYPE_ID, envLocal});
        const auto& envFields = m_hir->types.get(expr.closureEnvType).fields;
        for (size_t fi = 0; fi < capLocals.size() && fi < envFields.size(); ++fi) {
            LirInst fs{LirOp::ClassFieldSet, expr.loc, expr.closureEnvType, envFields[fi].type, INVALID_LIR_ID, envLocal, capLocals[fi]};
            fs.targetId = static_cast<uint32_t>(fi);
            emit(std::move(fs));
        }
    }
    uint32_t cloFuncId = lowerLiftedFunc(*expr.closureFunc);
    if (cloFuncId >= m_numBaseLirFuncs && (cloFuncId - m_numBaseLirFuncs) < m_liftedFuncs.size()) {
        m_liftedFuncs[cloFuncId - m_numBaseLirFuncs].closureTypeSig = m_hir->types.hostTypeSigOf(m_hir->types.unwrapNullable(expr.type));
    }
    uint32_t dst = newTemp(expr.type, "");
    LirInst clo{LirOp::ClosureNew, expr.loc, expr.type, INVALID_TYPE_ID, dst, envLocal};
    clo.targetId = cloFuncId;
    emit(std::move(clo));
    return dst;
}

uint32_t Lowering::lowerClosureCallExpr(const HirExpr& expr) {
    uint32_t fnLocal = lowerExpr(*expr.object);
    if (!isCurrentOpen() || fnLocal == INVALID_LIR_ID) {
        return INVALID_LIR_ID;
    }
    std::vector<uint32_t> argLocals(expr.callArgs.size(), INVALID_LIR_ID);
    for (const auto& ca : expr.callArgs) {
        uint32_t v = lowerExpr(*ca.value);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        if (ca.paramIndex < argLocals.size()) {
            argLocals[ca.paramIndex] = ensureUnitLocal(v, ca.value->type, expr.loc);
        }
    }
    bool hasRes = expr.type != m_hir->types.unitType() && expr.type != m_hir->types.nothingType();
    uint32_t dst = hasRes ? newTemp(expr.type, "") : INVALID_LIR_ID;
    LirInst call{LirOp::CallClosure, expr.loc, expr.type, INVALID_TYPE_ID, dst, fnLocal};
    call.args = std::move(argLocals);
    emit(std::move(call));
    if (expr.type == m_hir->types.nothingType()) {
        terminateUnreachable(expr.loc);
    }
    return dst;
}

uint32_t Lowering::lowerArrayInitLambdaExpr(const HirExpr& expr) {
    uint32_t arrLocal = newTemp(expr.type, "");
    emit(LirInst{LirOp::ZeroInit, expr.loc, expr.type, INVALID_TYPE_ID, arrLocal});

    uint32_t arrLen = m_hir->types.get(expr.type).arrayLen;
    TypeId elemType = m_hir->types.get(expr.type).elemType;

    uint32_t idxLocal = newTemp(m_hir->types.intType(), "arr_i");
    if (expr.arrayIdxLocalId >= m_hirLocalMap.size()) {
        m_hirLocalMap.resize(expr.arrayIdxLocalId + 1, INVALID_LIR_ID);
    }
    m_hirLocalMap[expr.arrayIdxLocalId] = idxLocal;

    emit(LirInst{LirOp::ConstInt, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, idxLocal});
    uint32_t lenC = newTemp(m_hir->types.intType(), "");
    LirInst lc{LirOp::ConstInt, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, lenC};
    lc.immU64 = arrLen;
    emit(std::move(lc));

    uint32_t condBB = newBlock("arrinit_cond");
    uint32_t bodyBB = newBlock("arrinit_body");
    uint32_t exitBB = newBlock("arrinit_exit");
    terminateJump(condBB, expr.loc);

    switchToBlock(condBB);
    uint32_t hasMore = newTemp(m_hir->types.booleanType(), "");
    emit(LirInst{LirOp::Lt, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, hasMore, idxLocal, lenC});
    terminateBranch(hasMore, bodyBB, exitBB, expr.loc);

    switchToBlock(bodyBB);
    uint32_t elemVal = lowerExpr(*expr.arrayInitBody);
    elemVal = ensureUnitLocal(elemVal, elemType, expr.loc);
    if (isCurrentOpen() && elemVal != INVALID_LIR_ID) {
        LirInst as;
        as.op = LirOp::ArraySet;
        as.loc = expr.loc;
        as.type = expr.type;
        as.srcType = elemType;
        as.lhs = arrLocal;
        as.rhs = idxLocal;
        as.args.push_back(elemVal);
        emit(std::move(as));

        uint32_t one = newTemp(m_hir->types.intType(), "");
        LirInst o1{LirOp::ConstInt, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, one};
        o1.immU64 = 1ULL;
        emit(std::move(o1));
        uint32_t nxt = newTemp(m_hir->types.intType(), "");
        emit(LirInst{LirOp::Add, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, nxt, idxLocal, one});
        emitCopy(idxLocal, nxt, m_hir->types.intType(), expr.loc);
        terminateJump(condBB, expr.loc);
    }

    switchToBlock(exitBB);
    return arrLocal;
}

uint32_t Lowering::lowerArrayInitListExpr(const HirExpr& expr) {
    uint32_t arrLocal = newTemp(expr.type, "");
    emit(LirInst{LirOp::ZeroInit, expr.loc, expr.type, INVALID_TYPE_ID, arrLocal});
    TypeId elemType = m_hir->types.get(expr.type).elemType;
    for (size_t i = 0; i < expr.arrayElems.size(); ++i) {
        uint32_t ev = lowerExpr(*expr.arrayElems[i]);
        ev = ensureUnitLocal(ev, elemType, expr.loc);
        if (!isCurrentOpen() || ev == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t idx = newTemp(m_hir->types.intType(), "");
        LirInst ic{LirOp::ConstInt, expr.loc, m_hir->types.intType(), INVALID_TYPE_ID, idx};
        ic.immU64 = static_cast<uint64_t>(i);
        emit(std::move(ic));
        LirInst as;
        as.op = LirOp::ArraySet;
        as.loc = expr.loc;
        as.type = expr.type;
        as.srcType = elemType;
        as.lhs = arrLocal;
        as.rhs = idx;
        as.args.push_back(ev);
        emit(std::move(as));
    }
    return arrLocal;
}

uint32_t Lowering::lowerInlineBlockExpr(const HirExpr& expr) {
    uint32_t exitBB = newBlock("inline_exit");
    bool hasRes = (m_hir->types.isValid(expr.type) && expr.type != m_hir->types.unitType() && expr.type != m_hir->types.nothingType());
    uint32_t resLocal = hasRes ? newTemp(expr.type, "_inl_res") : INVALID_LIR_ID;
    size_t deferIdx = m_deferStack.size();
    m_deferStack.push_back(DeferScope{INVALID_LIR_ID, {}});
    m_inlineBlockStack.push_back(InlineBlockTarget{expr.symbolId, resLocal, exitBB, deferIdx, expr.type, false});

    for (const auto& stmt : expr.stmts) {
        if (!isCurrentOpen()) {
            break;
        }
        lowerStmt(*stmt);
    }
    if (isCurrentOpen()) {
        uint32_t tailVal = INVALID_LIR_ID;
        if (expr.tailExpr) {
            tailVal = lowerExpr(*expr.tailExpr);
        }
        if (isCurrentOpen()) {
            if (hasRes && tailVal != INVALID_LIR_ID) {
                emitCopy(resLocal, tailVal, expr.type, expr.loc);
            }
            runSingleScopeDefers(deferIdx);
            if (isCurrentOpen()) {
                m_inlineBlockStack.back().reachedExit = true;
                terminateJump(exitBB, expr.loc);
            }
        }
    }
    bool reached = m_inlineBlockStack.back().reachedExit;
    m_inlineBlockStack.pop_back();
    m_deferStack.pop_back();
    switchToBlock(exitBB);
    if (!reached) {
        terminateUnreachable(expr.loc);
        return INVALID_LIR_ID;
    }
    return resLocal;
}

uint32_t Lowering::lowerInlineReturnExpr(const HirExpr& expr) {
    size_t targetIdx = m_inlineBlockStack.size();
    for (size_t i = m_inlineBlockStack.size(); i > 0; --i) {
        if (m_inlineBlockStack[i - 1].blockId == expr.symbolId) {
            targetIdx = i - 1;
            break;
        }
    }
    if (targetIdx >= m_inlineBlockStack.size()) {
        return INVALID_LIR_ID;
    }
    uint32_t targetResultLocal = m_inlineBlockStack[targetIdx].resultLocal;
    TypeId targetResultType = m_inlineBlockStack[targetIdx].resultType;
    size_t targetDeferScopeIndex = m_inlineBlockStack[targetIdx].deferScopeIndex;
    uint32_t targetExitBlock = m_inlineBlockStack[targetIdx].exitBlock;
    if (expr.returnValue) {
        uint32_t v = lowerExpr(*expr.returnValue);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        if (targetResultLocal != INVALID_LIR_ID && v != INVALID_LIR_ID) {
            emitCopy(targetResultLocal, v, targetResultType, expr.loc);
        }
    }
    runDefersDownTo(targetDeferScopeIndex);
    if (isCurrentOpen()) {
        m_inlineBlockStack[targetIdx].reachedExit = true;
        terminateJump(targetExitBlock, expr.loc);
    }
    return INVALID_LIR_ID;
}

uint32_t Lowering::lowerReturnExpr(const HirExpr& expr) {
    uint32_t retTmp = INVALID_LIR_ID;
    bool hasVal = false;
    if (expr.returnValue) {
        uint32_t v = lowerExpr(*expr.returnValue);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        hasVal = expr.returnValue->type != m_hir->types.unitType() && expr.returnValue->type != m_hir->types.nothingType() && v != INVALID_LIR_ID;
        if (hasVal) {
            retTmp = newTemp(expr.returnValue->type, "_ret");
            emitCopy(retTmp, v, expr.returnValue->type, expr.loc);
        }
    }
    runDefersDownTo(0u);
    terminateReturn(hasVal, retTmp, expr.loc);
    return INVALID_LIR_ID;
}

uint32_t Lowering::lowerBreakOrContinueExpr(const HirExpr& expr) {
    if (expr.kind == HirExpr::Kind::Break) {
        for (size_t i = m_loopStack.size(); i > 0; --i) {
            const auto lt = m_loopStack[i - 1];
            if (lt.loopId == expr.symbolId) {
                runDefersDownTo(lt.deferScopeIndex);
                terminateJump(lt.breakBlock, expr.loc);
                break;
            }
        }
        return INVALID_LIR_ID;
    }
    for (size_t i = m_loopStack.size(); i > 0; --i) {
        const auto lt = m_loopStack[i - 1];
        if (lt.loopId == expr.symbolId) {
            if (lt.isDoWhile) {
                runDefersDownTo(lt.deferScopeIndex + 1u);
                if (isCurrentOpen() && lt.doWhileCond != nullptr) {
                    uint32_t condVal = lowerExpr(*lt.doWhileCond);
                    if (isCurrentOpen() && condVal != INVALID_LIR_ID) {
                        runSingleScopeDefers(lt.deferScopeIndex);
                        if (isCurrentOpen()) {
                            terminateBranch(condVal, lt.doWhileBodyBB, lt.breakBlock, expr.loc);
                        }
                    }
                }
            } else {
                runDefersDownTo(lt.deferScopeIndex);
                terminateJump(lt.continueBlock, expr.loc);
            }
            break;
        }
    }
    return INVALID_LIR_ID;
}

uint32_t Lowering::lowerExpr(const HirExpr& expr) {
    if (!isCurrentOpen()) {
        return INVALID_LIR_ID;
    }
    switch (expr.kind) {
    case HirExpr::Kind::IntLit:
    case HirExpr::Kind::FloatLit:
    case HirExpr::Kind::BoolLit:
    case HirExpr::Kind::CharLit:
    case HirExpr::Kind::StringLit:
    case HirExpr::Kind::NullLit:
        return lowerLiteralExpr(expr);
    case HirExpr::Kind::UnitLit:
        return INVALID_LIR_ID;
    case HirExpr::Kind::StringTemplate:
        return lowerStringTemplateExpr(expr);
    case HirExpr::Kind::NullableWrap:
        return lowerNullableWrapExpr(expr);
    case HirExpr::Kind::NullableUnwrap:
    case HirExpr::Kind::NullAssert:
        return lowerNullableUnwrapExpr(expr);
    case HirExpr::Kind::SafeCall:
    case HirExpr::Kind::SafeMemberAccess:
        return lowerSafeMemberOrCall(expr);
    case HirExpr::Kind::Elvis:
        return lowerElvisExpr(expr);
    case HirExpr::Kind::Propagate:
        return lowerPropagateExpr(expr);
    case HirExpr::Kind::TypeCheck:
        return lowerTypeCheckExpr(expr);
    case HirExpr::Kind::TypeCast:
        return lowerTypeCastExpr(expr);
    case HirExpr::Kind::LateinitCheck:
        return lowerLateinitCheckExpr(expr);
    case HirExpr::Kind::SmartCastRef:
        return lowerSmartCastRefExpr(expr);
    case HirExpr::Kind::EnumConstruct:
        return lowerEnumConstructExpr(expr);
    case HirExpr::Kind::EnumFieldAccess:
    case HirExpr::Kind::EnumOrdinal:
    case HirExpr::Kind::EnumName:
        return lowerEnumAccessExpr(expr);
    case HirExpr::Kind::ParamRef:
    case HirExpr::Kind::LocalRef:
    case HirExpr::Kind::ThisRef:
    case HirExpr::Kind::CallArgParamRef:
        return lowerLocalOrThisRefExpr(expr);
    case HirExpr::Kind::GlobalRef:
    case HirExpr::Kind::FieldAccess:
    case HirExpr::Kind::ClassFieldAccess:
    case HirExpr::Kind::PropGetCall:
    case HirExpr::Kind::ClassAlloc:
    case HirExpr::Kind::GetSingleton:
    case HirExpr::Kind::IndexAccess:
    case HirExpr::Kind::RawArrayAlloc:
    case HirExpr::Kind::RawArrayLen:
    case HirExpr::Kind::RawArrayGet:
    case HirExpr::Kind::RawArrayCopy:
    case HirExpr::Kind::RawArrayClear:
        return lowerMemberAccessExpr(expr);
    case HirExpr::Kind::Unary:
    case HirExpr::Kind::IntInv:
    case HirExpr::Kind::NumCast:
    case HirExpr::Kind::CharFromInt:
    case HirExpr::Kind::CharCode:
    case HirExpr::Kind::FloatToBits:
    case HirExpr::Kind::FloatFromBits:
    case HirExpr::Kind::StringLen:
    case HirExpr::Kind::StringTrimIndent:
    case HirExpr::Kind::Panic:
    case HirExpr::Kind::ToString:
    case HirExpr::Kind::HashCode:
    case HirExpr::Kind::AnyToString:
    case HirExpr::Kind::AnyHashCode:
    case HirExpr::Kind::UncheckedRefCast:
        return lowerUnaryOrBuiltinExpr(expr);
    case HirExpr::Kind::Equals:
    case HirExpr::Kind::AnyEquals:
    case HirExpr::Kind::RefEq:
    case HirExpr::Kind::RefNeq:
        return lowerEqualityExpr(expr);
    case HirExpr::Kind::Binary:
        return lowerBinaryExpr(expr);
    case HirExpr::Kind::Call:
    case HirExpr::Kind::StructConstruct:
        return lowerCallOrConstructExpr(expr);
    case HirExpr::Kind::VirtualCall:
        return lowerVirtualCallExpr(expr);
    case HirExpr::Kind::MethodCall:
        return lowerMethodCallExpr(expr);
    case HirExpr::Kind::DataCopyCall:
        return lowerDataCopyCallExpr(expr);
    case HirExpr::Kind::ZeroInit: {
        uint32_t dst = newTemp(expr.type, "");
        emit(LirInst{LirOp::ZeroInit, expr.loc, expr.type, INVALID_TYPE_ID, dst});
        return dst;
    }
    case HirExpr::Kind::TypeWitnessConst: {
        TypeId targetBase = m_hir->types.unwrapNullable(expr.castTargetType);
        bool allowsNull = m_hir->types.isNullable(expr.castTargetType);
        uint32_t dst = newTemp(m_hir->types.typeWitnessType(), "");
        LirInst mw{LirOp::MakeWitness, expr.loc, m_hir->types.canonicalOf(targetBase), INVALID_TYPE_ID, dst};
        mw.immStr = m_hir->types.nameOf(targetBase);
        mw.immBool = allowsNull;
        emit(std::move(mw));
        return dst;
    }
    case HirExpr::Kind::TypeWitnessDeriveNullable: {
        uint32_t inner = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || inner == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(m_hir->types.typeWitnessType(), "");
        emit(LirInst{LirOp::DeriveWitnessNullable, expr.loc, m_hir->types.typeWitnessType(), INVALID_TYPE_ID, dst, inner});
        return dst;
    }
    case HirExpr::Kind::CallbackAlloc: {
        uint32_t cloLocal = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || cloLocal == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t dst = newTemp(expr.type, "");
        LirInst inst{LirOp::CallbackAlloc, expr.loc, expr.type, expr.castTargetType, dst, cloLocal};
        inst.immBool = expr.boolValue;
        emit(std::move(inst));
        return dst;
    }
    case HirExpr::Kind::ObjGuard: {
        uint32_t objLocal = lowerExpr(*expr.object);
        if (!isCurrentOpen() || objLocal == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        if (objLocal != m_guardedReceiver) {
            LirInst g{LirOp::ObjGuard, expr.loc, m_hir->types.unitType(), INVALID_TYPE_ID, INVALID_LIR_ID, objLocal};
            g.immSubKind = 1u;
            g.immStr = memberDisplayName(expr.stringValue);
            emit(std::move(g));
        }
        return INVALID_LIR_ID;
    }
    case HirExpr::Kind::LocalFuncCall:
        return lowerLocalFuncCallExpr(expr);
    case HirExpr::Kind::ClosureCreate:
        return lowerClosureCreateExpr(expr);
    case HirExpr::Kind::ClosureCall:
        return lowerClosureCallExpr(expr);
    case HirExpr::Kind::ArrayInitLambda:
        return lowerArrayInitLambdaExpr(expr);
    case HirExpr::Kind::ArrayInitList:
        return lowerArrayInitListExpr(expr);
    case HirExpr::Kind::If:
        return lowerIf(expr);
    case HirExpr::Kind::When:
        return lowerWhen(expr);
    case HirExpr::Kind::Block:
        return lowerBlock(expr);
    case HirExpr::Kind::InlineBlock:
        return lowerInlineBlockExpr(expr);
    case HirExpr::Kind::InlineReturn:
        return lowerInlineReturnExpr(expr);
    case HirExpr::Kind::Return:
        return lowerReturnExpr(expr);
    case HirExpr::Kind::Break:
    case HirExpr::Kind::Continue:
        return lowerBreakOrContinueExpr(expr);
    }
    return INVALID_LIR_ID;
}

uint32_t Lowering::lowerCallArgsAndEmit(uint32_t targetHirFuncId, const std::vector<HirCallArgInit>& callArgs, const std::vector<TypeId>& paramTypes, bool hasMutatingThis, uint32_t mutatingRecvLocal, TypeId retType, const SourceLoc& loc) {
    std::vector<uint32_t> slotLocals(paramTypes.size(), INVALID_LIR_ID);
    if (hasMutatingThis) {
        slotLocals[0] = mutatingRecvLocal;
    }

    struct MutPtrWriteback {
        ResolvedLValue rlv;
        uint32_t tempLocal = INVALID_LIR_ID;
    };
    std::vector<MutPtrWriteback> mutPtrWritebacks;

    const std::vector<uint32_t>* savedCallSlots = m_curCallParamSlots;
    for (const auto& ca : callArgs) {
        if (ca.isMutPtr) {
            m_curCallParamSlots = savedCallSlots;
            ResolvedLValue rlv = resolveLValueOnce(ca.mutPtrLValue);
            if (!isCurrentOpen()) {
                m_curCallParamSlots = savedCallSlots;
                return INVALID_LIR_ID;
            }
            std::vector<uint32_t> chain;
            uint32_t curVal = readLValueChain(rlv, chain, loc);
            if (!isCurrentOpen()) {
                m_curCallParamSlots = savedCallSlots;
                return INVALID_LIR_ID;
            }
            uint32_t tmp = newTemp(paramTypes[ca.paramIndex], "_mp");
            emitCopy(tmp, curVal, paramTypes[ca.paramIndex], loc);
            slotLocals[ca.paramIndex] = tmp;
            mutPtrWritebacks.push_back(MutPtrWriteback{std::move(rlv), tmp});
            continue;
        }
        m_curCallParamSlots = ca.defaultSlot ? &slotLocals : savedCallSlots;
        uint32_t v = lowerExpr(*ca.value);
        if (!isCurrentOpen()) {
            m_curCallParamSlots = savedCallSlots;
            return INVALID_LIR_ID;
        }
        uint32_t argLocal = ensureUnitLocal(v, paramTypes[ca.paramIndex], loc);
        if (ca.value->type != paramTypes[ca.paramIndex] && ca.value->type != m_hir->types.unitType() && paramTypes[ca.paramIndex] != m_hir->types.unitType()) {
            uint32_t coerced = newTemp(paramTypes[ca.paramIndex], "");
            emitCopy(coerced, argLocal, paramTypes[ca.paramIndex], loc);
            argLocal = coerced;
        }
        slotLocals[ca.paramIndex] = argLocal;
    }
    m_curCallParamSlots = savedCallSlots;

    bool hasResult = retType != m_hir->types.unitType() && retType != m_hir->types.nothingType();
    uint32_t dst = hasResult ? newTemp(retType, "") : INVALID_LIR_ID;
    LirInst inst;
    inst.op = LirOp::Call;
    inst.loc = loc;
    inst.type = retType;
    inst.dst = dst;
    inst.targetId = m_hirFuncToLirId[targetHirFuncId];
    inst.firstArgMutatingRef = (hasMutatingThis && m_hir->functions[targetHirFuncId].isMutating);
    inst.args = std::move(slotLocals);
    emit(std::move(inst));
    for (auto& wb : mutPtrWritebacks) {
        std::vector<uint32_t> freshChain;
        if (wb.rlv.hasHeapSpan && wb.rlv.heapLeafStep + 1u == wb.rlv.steps.size()) {
            computeHeapSpanAddr(wb.rlv, freshChain, loc);
        } else {
            readLValueChain(wb.rlv, freshChain, loc);
        }
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
        writeLValueChain(wb.rlv, freshChain, wb.tempLocal, loc);
        if (!isCurrentOpen()) {
            return INVALID_LIR_ID;
        }
    }
    if (retType == m_hir->types.nothingType()) {
        terminateUnreachable(loc);
    }
    return dst;
}

LirModule Lowering::lower(const HirModule& hir) {
    m_hir = &hir;
    LirModule mod;
    mod.moduleName = hir.moduleName;
    mod.sourceFile = hir.sourceFile;
    mod.types = hir.types;
    m_mod = &mod;

    m_liftedFuncs.clear();
    m_liftedHirToLirId.clear();
    m_localFuncToLirId.clear();
    m_localFuncCaptures.clear();
    m_activeLocalFuncStack.clear();

    // 从不经构造调用分配的编译器内部类：其对象不可能被标记为构造失败，字段访问无须守卫
    m_internalClassTypes.clear();
    for (const auto& [boxType, valueType] : hir.varBoxValueTypes) {
        (void)valueType;
        m_internalClassTypes[hir.types.canonicalOf(boxType)] = true;
    }
    for (const auto& [wrapperType, ifaceType] : hir.samWrapperIfaceTypes) {
        (void)ifaceType;
        m_internalClassTypes[hir.types.canonicalOf(wrapperType)] = true;
    }
    for (uint32_t tid = 0; tid < static_cast<uint32_t>(hir.types.allTypes().size()); ++tid) {
        if (hir.types.get(tid).isClosureEnv) {
            m_internalClassTypes[hir.types.canonicalOf(tid)] = true;
        }
    }

    m_hirFuncToLirId.assign(hir.functions.size(), INVALID_LIR_ID);
    m_numBaseLirFuncs = 0;
    for (size_t fi = 0; fi < hir.functions.size(); ++fi) {
        if (!hir.functions[fi].isBuiltin) {
            m_hirFuncToLirId[fi] = m_numBaseLirFuncs++;
        }
    }

    for (const auto& g : hir.globals) {
        LirGlobal lg;
        lg.id = g.id;
        lg.type = g.type;
        lg.explicitAlign = g.explicitAlign;
        lg.name = g.name;
        lg.isVal = g.isVal;
        lg.isLateinit = g.isLateinit;
        lg.isNative = g.isNative;
        lg.isPrivate = g.isPrivate;
        lg.nativeName = g.nativeName;
        mod.globals.push_back(std::move(lg));
    }
    for (const auto& s : hir.singletons) {
        uint32_t initLirId = (s.initFuncId < m_hirFuncToLirId.size()) ? m_hirFuncToLirId[s.initFuncId] : INVALID_LIR_ID;
        mod.singletons.push_back(LirSingleton{s.id, s.type, s.name, initLirId});
    }
    for (uint32_t tid = 0; tid < static_cast<uint32_t>(hir.types.allTypes().size()); ++tid) {
        const TypeInfo& ti = hir.types.get(tid);
        if (ti.hasBaseVTable) {
            auto mapFn = [&](uint32_t hfid) -> uint32_t { return (hfid < m_hirFuncToLirId.size()) ? m_hirFuncToLirId[hfid] : INVALID_LIR_ID; };
            mod.types.setTypeBaseVTable(tid, mapFn(ti.baseVTable[0]), mapFn(ti.baseVTable[1]), mapFn(ti.baseVTable[2]));
        }
        if (!ti.itable.empty()) {
            std::vector<ITableInfo> mapped;
            mapped.reserve(ti.itable.size());
            for (const auto& iti : ti.itable) {
                ITableInfo outIti;
                outIti.ifaceTypeHash = iti.ifaceTypeHash;
                outIti.methodFuncIds.reserve(iti.methodFuncIds.size());
                for (uint32_t fid : iti.methodFuncIds) {
                    uint32_t lirId = (fid < m_hirFuncToLirId.size()) ? m_hirFuncToLirId[fid] : INVALID_LIR_ID;
                    outIti.methodFuncIds.push_back(lirId);
                }
                mapped.push_back(std::move(outIti));
            }
            mod.types.setTypeITable(tid, std::move(mapped));
        }
    }

    for (size_t fi = 0; fi < hir.functions.size(); ++fi) {
        const auto& hf = hir.functions[fi];
        if (hf.isBuiltin) {
            continue;
        }
        LirFunction lf;
        lf.id = m_hirFuncToLirId[fi];
        lf.name = hf.name;
        lf.sourceFile = hf.sourceFile.empty() ? hir.sourceFile : hf.sourceFile;
        lf.returnType = hf.returnType;
        lf.isPrelude = hf.isPrelude;
        lf.isNative = hf.isNative;
        lf.nativeName = hf.nativeName;
        lf.isExternal = hf.isExternal;
        lf.externalDll = hf.externalDll;
        lf.externalSymbol = hf.externalSymbol;
        lf.externalParamModes = hf.externalParamModes;
        lf.isStructMethod = hf.isStructMethod || hf.isClassMethod;
        lf.isCtor = (hf.name.find(".<") != std::string::npos);
        lf.isClosureEntry = hf.isClosureEntry;
        lf.isTestEntry = hf.isTestEntry;
        lf.isExported = hf.isExported;
        lf.isImported = hf.isImported;
        lf.ownerNamespace = hf.ownerNamespace;
        lf.exportSymbolKey = hf.exportSymbolKey;
        lf.importModule = hf.importModule;
        lf.sigHash = hf.sigHash;
        lf.firstParamIsMutatingRef = hf.isMutating;
        lf.declLine = hf.loc.line;
        if (hf.name == "main" && (hf.ownerNamespace.empty() || hf.ownerNamespace == hir.moduleName) && hf.params.empty() && !hf.isStructMethod && !hf.isClassMethod && !hf.isPrelude && !hf.isNative && !hf.isExternal && !hf.isImported) {
            mod.mainFuncIndex = static_cast<int32_t>(lf.id);
        }

        m_curHirFunc = &hf;
        m_fn = &lf;
        m_tempCounter = 0;
        m_hirLocalMap.assign(hf.localCount + 16, INVALID_LIR_ID);
        m_loopStack.clear();
        m_deferStack.clear();
        m_inlineBlockStack.clear();
        m_guardedReceiver = INVALID_LIR_ID;
        m_ctorSelfLocal = INVALID_LIR_ID;
        m_ctorTracked = false;
        m_inLiftedFunc = false;
        m_guardBlock = INVALID_LIR_ID;
        m_blockGuarded.clear();

        for (size_t pi = 0; pi < hf.params.size(); ++pi) {
            lf.paramTypes.push_back(hf.params[pi].type);
            uint32_t lid = static_cast<uint32_t>(lf.locals.size());
            bool mutThis = (pi == 0 && hf.isMutating);
            lf.locals.push_back(LirLocal{lid, hf.params[pi].type, hf.params[pi].name, true, mutThis});
            if (hf.params[pi].id >= m_hirLocalMap.size()) {
                m_hirLocalMap.resize(hf.params[pi].id + 1, INVALID_LIR_ID);
            }
            m_hirLocalMap[hf.params[pi].id] = lid;
        }

        if (!hf.isNative && !hf.isExternal && !hf.isImported) {
            uint32_t entryBB = newBlock("entry");
            switchToBlock(entryBB);
            // 成员入口先判执行资格再执行（D9）：无论经直接调用、分派、成员引用、宿主入口还是旧实现回退进入，都经过这里
            if (uint8_t gk = memberGuardKind(hf); gk != 0u) {
                uint32_t recv = m_hirLocalMap[hf.params[0].id];
                LirInst g{LirOp::ObjGuard, hf.loc, hir.types.unitType(), INVALID_TYPE_ID, INVALID_LIR_ID, recv};
                g.immSubKind = gk;
                g.immStr = memberDisplayName(hf.name);
                emit(std::move(g));
                if (gk == 1u) {
                    m_guardedReceiver = recv;
                }
            }

            if (hf.isExprBody && hf.body) {
                uint32_t val = lowerExpr(*hf.body);
                if (isCurrentOpen()) {
                    bool hasVal = hf.returnType != hir.types.unitType() && hf.returnType != hir.types.nothingType() && val != INVALID_LIR_ID;
                    terminateReturn(hasVal, val, hf.loc);
                }
            } else if (hf.body) {
                lowerExpr(*hf.body);
                if (isCurrentOpen()) {
                    terminateReturn(false, INVALID_LIR_ID, hf.loc);
                }
            }
        }

        mod.functions.push_back(std::move(lf));
    }

    for (auto& lifted : m_liftedFuncs) {
        mod.functions.push_back(std::move(lifted));
    }
    m_liftedFuncs.clear();

    bool hasStage3Globals = false;
    for (const auto& g : hir.globals) {
        if (!g.isNative) {
            hasStage3Globals = true;
            break;
        }
    }
    if (hasStage3Globals) {
        LirFunction initFn;
        initFn.id = static_cast<uint32_t>(mod.functions.size());
        initFn.name = "<init>";
        initFn.sourceFile = hir.sourceFile;
        initFn.returnType = hir.types.unitType();
        initFn.isInit = true;
        initFn.declLine = 1;

        m_numBaseLirFuncs = initFn.id + 1u;
        m_curHirFunc = nullptr;
        m_fn = &initFn;
        m_tempCounter = 0;
        m_hirLocalMap.clear();
        m_loopStack.clear();
        m_deferStack.clear();
        m_inlineBlockStack.clear();
        m_guardedReceiver = INVALID_LIR_ID;
        m_ctorSelfLocal = INVALID_LIR_ID;
        m_ctorTracked = false;
        m_inLiftedFunc = false;
        m_guardBlock = INVALID_LIR_ID;
        m_blockGuarded.clear();

        uint32_t entryBB = newBlock("entry");
        switchToBlock(entryBB);
        for (const auto& g : hir.globals) {
            if (g.isNative) {
                continue;
            }
            m_hirLocalMap.clear();
            uint32_t initBB = newBlock("g_init_" + std::to_string(g.id));
            uint32_t nextBB = newBlock("g_next_" + std::to_string(g.id));
            if (isCurrentOpen()) {
                uint32_t readyLoc = newTemp(hir.types.booleanType(), "");
                LirInst chk{LirOp::GlobalIsReady, g.loc, hir.types.booleanType(), INVALID_TYPE_ID, readyLoc};
                chk.targetId = g.id;
                emit(std::move(chk));
                terminateBranch(readyLoc, nextBB, initBB, g.loc);
            }
            switchToBlock(initBB);
            if (g.initExpr) {
                if (isCurrentOpen()) {
                    LirInst beg{LirOp::GlobalBeginInit, g.loc, hir.types.unitType(), INVALID_TYPE_ID, INVALID_LIR_ID};
                    beg.targetId = g.id;
                    emit(std::move(beg));
                }
                uint32_t val = lowerExpr(*g.initExpr);
                val = ensureUnitLocal(val, g.type, g.loc);
                if (isCurrentOpen() && val != INVALID_LIR_ID) {
                    LirInst st{LirOp::StoreGlobal, g.loc, g.type, INVALID_TYPE_ID, INVALID_LIR_ID, val};
                    st.targetId = g.id;
                    st.immBool = true;
                    emit(std::move(st));
                }
                if (isCurrentOpen()) {
                    LirInst fin{LirOp::GlobalFinishInit, g.loc, hir.types.unitType(), INVALID_TYPE_ID, INVALID_LIR_ID};
                    fin.targetId = g.id;
                    emit(std::move(fin));
                }
            } else if (isCurrentOpen()) {
                LirInst fin{LirOp::GlobalFinishInit, g.loc, hir.types.unitType(), INVALID_TYPE_ID, INVALID_LIR_ID};
                fin.targetId = g.id;
                emit(std::move(fin));
            }
            if (isCurrentOpen()) {
                terminateJump(nextBB, g.loc);
            }
            switchToBlock(nextBB);
        }
        if (isCurrentOpen()) {
            terminateReturn(false, INVALID_LIR_ID, SourceLoc{1, 1, 0, 0});
        }
        mod.initFuncIndex = static_cast<int32_t>(initFn.id);
        mod.functions.push_back(std::move(initFn));
        for (auto& lifted : m_liftedFuncs) {
            mod.functions.push_back(std::move(lifted));
        }
        m_liftedFuncs.clear();
    }

    mod.requiredDepModules = hir.requiredDepModules;
    for (const auto& c : hir.exportedTypeContracts) {
        mod.exportedTypeContracts.push_back(LirContractEntry{c.moduleName, c.key, c.hash});
    }
    for (const auto& c : hir.importedTypeContracts) {
        mod.importedTypeContracts.push_back(LirContractEntry{c.moduleName, c.key, c.hash});
    }
    for (const auto& c : hir.exportedBodyContracts) {
        mod.exportedBodyContracts.push_back(LirContractEntry{c.moduleName, c.key, c.hash});
    }
    for (const auto& c : hir.importedBodyContracts) {
        mod.importedBodyContracts.push_back(LirContractEntry{c.moduleName, c.key, c.hash});
    }
    mod.hostTypeContracts = hir.hostTypeContracts;
    mod.valueArrayDescs = hir.valueArrayDescs;
    mod.nativeRequirements = hir.nativeRequirements;
    mod.hostExportFuncs = hir.hostExportFuncs;

    // 按实际调用到的跨模块函数按需登记导入表，并将 LirOp::Call 统一改写为 LirOp::CallImport
    for (auto& fn : mod.functions) {
        for (auto& bb : fn.blocks) {
            for (auto& inst : bb.insts) {
                if (inst.op == LirOp::Call && inst.targetId < mod.functions.size() && mod.functions[inst.targetId].isImported) {
                    auto& targetFn = mod.functions[inst.targetId];
                    if (targetFn.importIndex == INVALID_LIR_ID) {
                        targetFn.importIndex = static_cast<uint32_t>(mod.imports.size());
                        mod.imports.push_back(LirImportFunc{targetFn.importIndex, targetFn.id, targetFn.importModule, targetFn.exportSymbolKey, targetFn.sigHash});
                    }
                    inst.op = LirOp::CallImport;
                    inst.targetId = targetFn.importIndex;
                }
            }
        }
    }

    // M6.4：生成独立于模块全局递增编号的热替换迁移身份与结构布局指纹
    {
        auto migFnvBytes = [](const void* data, size_t len, uint64_t seed = 14695981039346656037ULL) -> uint64_t {
            const auto* bytes = static_cast<const uint8_t*>(data);
            uint64_t h = seed;
            for (size_t i = 0; i < len; ++i) {
                h ^= static_cast<uint64_t>(bytes[i]);
                h *= 1099511628211ULL;
            }
            return h;
        };
        auto migFnvStr = [&](const std::string& s, uint64_t seed = 14695981039346656037ULL) -> uint64_t {
            uint64_t h = migFnvBytes(s.data(), s.size(), seed);
            uint8_t sep = 0xFFu;
            return migFnvBytes(&sep, 1u, h);
        };
        auto migFnvU64 = [&](uint64_t v, uint64_t seed = 14695981039346656037ULL) -> uint64_t { return migFnvBytes(&v, sizeof(v), seed); };
        auto normFile = [](std::string p) -> std::string {
            std::replace(p.begin(), p.end(), '\\', '/');
            return p;
        };
        auto stripPrivFileTag = [](const std::string& s) -> std::string {
            std::string out;
            out.reserve(s.size());
            size_t i = 0;
            while (i < s.size()) {
                if (i + 2 < s.size() && s[i] == '$' && s[i + 1] == 'f' && std::isdigit(static_cast<unsigned char>(s[i + 2]))) {
                    size_t j = i + 2;
                    while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j]))) {
                        ++j;
                    }
                    if (j == s.size() || s[j] == '.' || s[j] == '$') {
                        i = j;
                        continue;
                    }
                }
                out.push_back(s[i]);
                ++i;
            }
            return out;
        };

        const size_t totalTypes = mod.types.allTypes().size();
        mod.typeMigrationMetas.assign(totalTypes, LirTypeMigrationMeta{});
        std::vector<uint8_t> localOrAnonAssigned(totalTypes, 0u);

        for (size_t ti = 0; ti < totalTypes; ++ti) {
            TypeId tid = static_cast<TypeId>(ti);
            if (mod.types.canonicalOf(tid) != tid) {
                mod.typeMigrationMetas[ti].migKind = 0u;
                continue;
            }
            const TypeInfo& info = mod.types.get(tid);
            auto& tm = mod.typeMigrationMetas[ti];
            if (hir.varBoxValueTypes.find(tid) != hir.varBoxValueTypes.end()) {
                tm.migKind = 2u; // YK_YKB_TMIG_VAR_BOX
            } else if (hir.samWrapperIfaceTypes.find(tid) != hir.samWrapperIfaceTypes.end()) {
                tm.migKind = 3u; // YK_YKB_TMIG_SAM_WRAPPER
            } else if (info.isAnonymous) {
                tm.migKind = 4u; // YK_YKB_TMIG_ANON_OBJECT
            } else if (info.isClosureEnv) {
                tm.migKind = 5u; // YK_YKB_TMIG_CLOSURE_ENV
            } else if (info.isLocal) {
                tm.migKind = 6u; // YK_YKB_TMIG_LOCAL_NOMINAL
            } else if (info.kind == TypeKind::Class || info.kind == TypeKind::Struct || info.kind == TypeKind::Enum || info.kind == TypeKind::Interface) {
                tm.migKind = 1u; // YK_YKB_TMIG_NOMINAL
                tm.primaryKey = info.mangleName.empty() ? info.name : info.mangleName;
                std::string stripped = stripPrivFileTag(tm.primaryKey);
                if (stripped != tm.primaryKey) {
                    tm.fallbackKey = std::move(stripped);
                }
            } else {
                tm.migKind = 0u; // YK_YKB_TMIG_STRUCTURAL
            }
        }

        struct MigTypeKeyCtx {
            const LirModule* mod = nullptr;
            const HirModule* hir = nullptr;
            bool forBodyHash = false;
            static bool overrideKey(void* rawCtx, TypeId id, bool stripPriv, std::string& outKey) {
                const auto* ctx = static_cast<const MigTypeKeyCtx*>(rawCtx);
                TypeId canon = ctx->mod->types.canonicalOf(id);
                if (auto vbit = ctx->hir->varBoxValueTypes.find(canon); vbit != ctx->hir->varBoxValueTypes.end()) {
                    outKey = "varbox:" + ctx->mod->types.logicalTypeKey(vbit->second, stripPriv, &MigTypeKeyCtx::overrideKey, rawCtx);
                    return true;
                }
                if (auto smit = ctx->hir->samWrapperIfaceTypes.find(canon); smit != ctx->hir->samWrapperIfaceTypes.end()) {
                    outKey = "sam:" + ctx->mod->types.logicalTypeKey(smit->second, stripPriv, &MigTypeKeyCtx::overrideKey, rawCtx);
                    return true;
                }
                if (canon == id && canon < ctx->mod->typeMigrationMetas.size()) {
                    const auto& tm = ctx->mod->typeMigrationMetas[canon];
                    if (ctx->forBodyHash && tm.migKind >= 4u) {
                        // 体哈希内不得掺入编译期全局递增编号（如 __Env_N / anon$N / 局部类型后缀），捕获语义已由 formatCaptureIds 单独覆盖
                        if (tm.migKind == 5u) {
                            outKey = "<closure-env>";
                            return true;
                        }
                        if (tm.migKind == 4u) {
                            outKey = "<anon-obj>";
                            return true;
                        }
                        if (tm.migKind == 6u) {
                            outKey = "local:" + ctx->mod->types.get(canon).name;
                            return true;
                        }
                    }
                    if (tm.migKind >= 4u && !tm.primaryKey.empty()) {
                        if (stripPriv && !tm.fallbackKey.empty()) {
                            outKey = tm.fallbackKey;
                        } else {
                            outKey = stripPriv ? TypeTable::stripPrivateFileTag(tm.primaryKey) : tm.primaryKey;
                        }
                        return true;
                    }
                }
                return false;
            }
        };
        MigTypeKeyCtx keyCtx{&mod, &hir, false};
        MigTypeKeyCtx bodyKeyCtx{&mod, &hir, true};
        auto typePrimaryKey = [&](TypeId tid) { return mod.types.logicalTypeKey(tid, false, &MigTypeKeyCtx::overrideKey, &keyCtx); };
        auto typeFallbackKey = [&](TypeId tid) { return mod.types.logicalTypeKey(tid, true, &MigTypeKeyCtx::overrideKey, &keyCtx); };
        auto bodyTypeKey = [&](TypeId tid) { return mod.types.logicalTypeKey(tid, true, &MigTypeKeyCtx::overrideKey, &bodyKeyCtx); };

        for (size_t ti = 0; ti < totalTypes; ++ti) {
            TypeId tid = static_cast<TypeId>(ti);
            auto& tm = mod.typeMigrationMetas[ti];
            if (tm.migKind == 0u || tm.migKind == 2u || tm.migKind == 3u) {
                tm.primaryKey = typePrimaryKey(tid);
                std::string fb = typeFallbackKey(tid);
                if (fb != tm.primaryKey) {
                    tm.fallbackKey = std::move(fb);
                }
            }
        }

        auto buildHirFuncKeys = [&](const HirFunction& hf) -> std::pair<std::string, std::string> {
            std::string ns = hf.ownerNamespace.empty() ? hir.moduleName : hf.ownerNamespace;
            auto formatWithMode = [&](bool fb) -> std::string {
                std::string prefix;
                if (mod.types.isValid(hf.ownerStructType)) {
                    prefix = (fb ? typeFallbackKey(hf.ownerStructType) : typePrimaryKey(hf.ownerStructType)) + "::" + hf.name;
                } else if (hf.isPrivate) {
                    if (fb) {
                        prefix = "priv:" + ns + "::" + hf.name;
                    } else {
                        prefix = "priv:" + ns + "::" + normFile(hf.sourceFile.empty() ? hir.sourceFile : hf.sourceFile) + "::" + hf.name;
                    }
                } else if (!hf.exportSymbolKey.empty() && !fb) {
                    return hf.exportSymbolKey;
                } else {
                    prefix = ns + "::" + hf.name;
                }
                prefix += "(";
                for (size_t pi = 0; pi < hf.params.size(); ++pi) {
                    if (pi > 0) {
                        prefix += ",";
                    }
                    if (pi == 0 && hf.isMutating) {
                        prefix += "mut&";
                    }
                    if (pi < hf.logicalParamKeys.size()) {
                        prefix += hf.logicalParamKeys[pi];
                    } else {
                        prefix += fb ? typeFallbackKey(hf.params[pi].type) : typePrimaryKey(hf.params[pi].type);
                    }
                }
                prefix += ")->" + (!hf.logicalReturnKey.empty() ? hf.logicalReturnKey : (fb ? typeFallbackKey(hf.returnType) : typePrimaryKey(hf.returnType)));
                return prefix;
            };
            std::string pk = formatWithMode(false);
            std::string fk = formatWithMode(true);
            if (fk == pk) {
                fk.clear();
            }
            return {std::move(pk), std::move(fk)};
        };

        struct MigScopeCtx {
            std::string primaryKey;
            std::string fallbackKey;
            uint64_t outerBodyHash = 0;
        };

        auto formatCaptureIds = [&](const std::vector<HirCaptureIdentity>& cids, bool fb, bool forBody = false) -> std::string {
            std::string s;
            for (size_t i = 0; i < cids.size(); ++i) {
                if (i > 0) {
                    s += ",";
                }
                const auto& c = cids[i];
                s += (c.sourceKind == 2u ? "this:" : (c.sourceKind == 1u ? "param:" : "local:"));
                s += c.varName + "#" + std::to_string(c.shadowRank);
                if (!c.scopePath.empty()) {
                    s += "@" + c.scopePath;
                }
                s += "#" + std::to_string(c.scopeDeclCount);
                s += (c.isBoxed != 0u ? ":varbox:" : ":val:");
                if (!c.logicalSemanticTypeKey.empty()) {
                    s += c.logicalSemanticTypeKey;
                } else {
                    s += forBody ? bodyTypeKey(c.semanticType) : (fb ? typeFallbackKey(c.semanticType) : typePrimaryKey(c.semanticType));
                }
                s += ":";
                if (!c.logicalStorageTypeKey.empty()) {
                    s += c.logicalStorageTypeKey;
                } else {
                    s += forBody ? bodyTypeKey(c.storageType) : (fb ? typeFallbackKey(c.storageType) : typePrimaryKey(c.storageType));
                }
            }
            return s;
        };

        auto hasAmbigCapture = [](const std::vector<HirCaptureIdentity>& cids) -> bool {
            for (const auto& c : cids) {
                if (c.scopeDeclCount > 1u) {
                    return true;
                }
            }
            return false;
        };
        auto hasUnprovenKey = [](const std::string& s) -> bool { return s.find("#inst-dep") != std::string::npos || s.find("#unknown") != std::string::npos || s.find("#invalid") != std::string::npos; };
        auto hasUnprovenCapture = [&](const std::vector<HirCaptureIdentity>& cids) -> bool {
            for (const auto& c : cids) {
                if (c.logicalSemanticTypeKey.empty() && !mod.types.isValid(c.semanticType)) {
                    return true;
                }
                if (c.logicalStorageTypeKey.empty() && !mod.types.isValid(c.storageType)) {
                    return true;
                }
                if (hasUnprovenKey(c.logicalSemanticTypeKey) || hasUnprovenKey(c.logicalStorageTypeKey)) {
                    return true;
                }
            }
            return false;
        };
        auto clampNormalHash = [](uint64_t h) -> uint64_t {
            if (h == 0ULL) {
                return 1ULL;
            }
            if (h == 0xFFFFFFFFFFFFFFFFULL) {
                return 0xFFFFFFFFFFFFFFFEULL;
            }
            return h;
        };
        std::unordered_map<uint32_t, std::pair<std::string, std::string>> localFuncKeyMap;

        struct BodyAlphaCtx {
            std::unordered_map<uint32_t, uint32_t> locals;
            std::unordered_map<uint32_t, uint32_t> localFuncs;
            std::unordered_map<uint32_t, uint32_t> loops;
            // 非空时表示正在归一化绑定引用接收者表达式，自由局部引用按出现次序记为独立槽，具体身份由 captureIdentities 提供
            bool maskFreeRefs = false;
            bool skipNestedBodies = false;
            std::unordered_set<uint32_t> boundLocals;
            std::unordered_map<uint32_t, uint32_t> freeLocals;
            uint32_t mapLocal(uint32_t id) {
                if (maskFreeRefs && !boundLocals.contains(id)) {
                    auto [it, inserted] = freeLocals.emplace(id, static_cast<uint32_t>(freeLocals.size() + 1u));
                    (void)inserted;
                    return 0x80000000u | it->second;
                }
                auto [it, inserted] = locals.emplace(id, static_cast<uint32_t>(locals.size() + 1u));
                (void)inserted;
                return it->second;
            }
            uint32_t mapLocalFunc(uint32_t id) {
                auto [it, inserted] = localFuncs.emplace(id, static_cast<uint32_t>(localFuncs.size() + 1u));
                (void)inserted;
                return it->second;
            }
            uint32_t mapLoop(uint32_t id) {
                auto [it, inserted] = loops.emplace(id, static_cast<uint32_t>(loops.size() + 1u));
                (void)inserted;
                return it->second;
            }
        };

        auto hashCalleeId = [&](uint32_t fid, uint64_t h) -> uint64_t {
            if (fid != INVALID_LIR_ID && fid < hir.functions.size()) {
                auto [ck, cfk] = buildHirFuncKeys(hir.functions[fid]);
                (void)cfk;
                return migFnvStr(ck, h);
            }
            return migFnvU64(fid, h);
        };

        auto hashNormalizedExprImpl = [&](auto&& self, const HirExpr* expr, uint64_t h, BodyAlphaCtx& alpha) -> uint64_t {
            if (expr == nullptr) {
                return migFnvU64(0ULL, h);
            }
            h = migFnvU64(static_cast<uint64_t>(expr->kind) + 1ULL, h);
            h = migFnvStr(bodyTypeKey(expr->type), h);
            switch (expr->kind) {
            case HirExpr::Kind::IntLit:
                h = migFnvU64(expr->rawIntBits, h);
                break;
            case HirExpr::Kind::FloatLit: {
                uint64_t bits = 0;
                std::memcpy(&bits, &expr->floatValue, sizeof(bits));
                h = migFnvU64(bits, h);
                h = migFnvU64(expr->isFloat32 ? 1ULL : 0ULL, h);
                break;
            }
            case HirExpr::Kind::BoolLit:
                h = migFnvU64(expr->boolValue ? 1ULL : 0ULL, h);
                break;
            case HirExpr::Kind::CharLit:
                h = migFnvU64(expr->charValue, h);
                break;
            case HirExpr::Kind::StringLit:
                h = migFnvStr(expr->stringValue, h);
                break;
            case HirExpr::Kind::CallbackAlloc:
            case HirExpr::Kind::ObjGuard:
                h = migFnvStr(expr->stringValue, h);
                break;
            case HirExpr::Kind::LateinitCheck:
                h = migFnvStr(expr->lateinitPropName, h);
                break;
            case HirExpr::Kind::StringTemplate:
                h = migFnvU64(expr->templateParts.size(), h);
                for (const auto& tp : expr->templateParts) {
                    h = migFnvStr(tp, h);
                }
                for (const auto& te : expr->templateExprs) {
                    h = self(self, te.get(), h, alpha);
                }
                break;
            case HirExpr::Kind::ParamRef:
            case HirExpr::Kind::CallArgParamRef:
                h = migFnvU64(expr->symbolId, h);
                break;
            case HirExpr::Kind::LocalRef:
                // 局部符号编号是模块级递增计数器，必须按函数体内部首次出现顺序 alpha 归一化
                h = migFnvU64(alpha.mapLocal(expr->symbolId), h);
                break;
            case HirExpr::Kind::LocalFuncCall:
                if (auto lfit = localFuncKeyMap.find(expr->symbolId); lfit != localFuncKeyMap.end()) {
                    h = migFnvStr(lfit->second.second.empty() ? lfit->second.first : lfit->second.second, h);
                }
                h = migFnvU64(alpha.mapLocalFunc(expr->symbolId), h);
                break;
            case HirExpr::Kind::GlobalRef:
                if (expr->symbolId < mod.globals.size()) {
                    h = migFnvStr(mod.globals[expr->symbolId].migPrimaryKey, h);
                } else {
                    h = migFnvU64(expr->symbolId, h);
                }
                break;
            case HirExpr::Kind::GetSingleton:
                if (expr->symbolId < mod.singletons.size()) {
                    h = migFnvStr(mod.singletons[expr->symbolId].migPrimaryKey, h);
                } else {
                    h = migFnvU64(expr->symbolId, h);
                }
                break;
            case HirExpr::Kind::Call:
            case HirExpr::Kind::MethodCall:
            case HirExpr::Kind::StructConstruct:
            case HirExpr::Kind::PropGetCall:
            case HirExpr::Kind::DataCopyCall:
                h = hashCalleeId(expr->symbolId, h);
                h = migFnvU64(expr->vcallIfaceHash, h);
                h = migFnvU64(expr->vcallSlotIdx, h);
                h = migFnvU64(expr->isVirtualProp ? 1ULL : 0ULL, h);
                break;
            case HirExpr::Kind::VirtualCall:
                h = migFnvU64(expr->vcallIfaceHash, h);
                h = migFnvU64(expr->vcallSlotIdx, h);
                break;
            case HirExpr::Kind::FieldAccess:
            case HirExpr::Kind::ClassFieldAccess:
                h = migFnvU64(expr->fieldIndex, h);
                break;
            case HirExpr::Kind::EnumConstruct:
                h = migFnvU64(expr->enumVariantIndex, h);
                break;
            case HirExpr::Kind::EnumFieldAccess:
                h = migFnvU64(expr->enumVariantIndex, h);
                h = migFnvU64(expr->fieldIndex, h);
                break;
            case HirExpr::Kind::SafeCall:
            case HirExpr::Kind::SafeMemberAccess:
                h = migFnvU64(expr->safeIsMutatingCall ? 1ULL : 0ULL, h);
                if (expr->safeTempLocalId != 0u) {
                    if (alpha.maskFreeRefs) {
                        alpha.boundLocals.insert(expr->safeTempLocalId);
                    }
                    h = migFnvU64(alpha.mapLocal(expr->safeTempLocalId), h);
                }
                break;
            case HirExpr::Kind::Return:
                h = migFnvU64(expr->isNonLocalReturn ? 1ULL : 0ULL, h);
                break;
            case HirExpr::Kind::Break:
            case HirExpr::Kind::Continue:
                h = migFnvU64(alpha.mapLoop(expr->symbolId), h);
                break;
            case HirExpr::Kind::When:
                h = migFnvU64(expr->hasWhenSubject ? 1ULL : 0ULL, h);
                h = migFnvU64(expr->hasWhenSubjectVal ? 1ULL : 0ULL, h);
                if (expr->hasWhenSubjectVal) {
                    if (alpha.maskFreeRefs) {
                        alpha.boundLocals.insert(expr->whenSubjectLocalId);
                    }
                    h = migFnvU64(alpha.mapLocal(expr->whenSubjectLocalId), h);
                }
                break;
            case HirExpr::Kind::ArrayInitLambda:
                if (alpha.maskFreeRefs) {
                    alpha.boundLocals.insert(expr->arrayIdxLocalId);
                }
                h = migFnvU64(alpha.mapLocal(expr->arrayIdxLocalId), h);
                break;
            case HirExpr::Kind::TypeCheck:
            case HirExpr::Kind::TypeCast:
                h = migFnvU64(static_cast<uint64_t>(expr->checkEnumVariantOrdinal + 1), h);
                h = migFnvStr(bodyTypeKey(expr->castTargetType), h);
                h = migFnvU64(expr->isSafeCast ? 1ULL : 0ULL, h);
                h = migFnvU64(expr->isNegatedCheck ? 1ULL : 0ULL, h);
                h = migFnvU64(static_cast<uint64_t>(expr->witnessTypeParamIndex + 1), h);
                h = migFnvU64(expr->witnessSiteNullable ? 1ULL : 0ULL, h);
                break;
            case HirExpr::Kind::TypeWitnessConst:
                h = migFnvStr(bodyTypeKey(expr->castTargetType), h);
                break;
            case HirExpr::Kind::TypeWitnessDeriveNullable:
                h = migFnvU64(static_cast<uint64_t>(expr->witnessTypeParamIndex + 1), h);
                h = migFnvU64(expr->witnessSiteNullable ? 1ULL : 0ULL, h);
                break;
            case HirExpr::Kind::Unary:
                h = migFnvU64(static_cast<uint64_t>(expr->unaryOp), h);
                break;
            case HirExpr::Kind::Binary:
                h = migFnvU64(static_cast<uint64_t>(expr->binaryOp), h);
                break;
            default:
                break;
            }
            if (expr->closureFunc != nullptr) {
                const auto& cf = *expr->closureFunc;
                h = migFnvU64(cf.isFunctionReference ? 1ULL : 0ULL, h);
                if (!cf.logicalClosureTypeSigKey.empty()) {
                    h = migFnvStr(cf.logicalClosureTypeSigKey, h);
                }
                h = migFnvStr(formatCaptureIds(cf.captureIdentities, true, true), h);
                if (!alpha.skipNestedBodies) {
                    h = self(self, cf.body.get(), h, alpha);
                }
            }
            auto hashLV = [&](const HirLValue& lv, uint64_t lh) -> uint64_t {
                lh = migFnvU64(static_cast<uint64_t>(lv.rootKind), lh);
                if (lv.rootKind == HirLValue::RootKind::Global && lv.rootId < mod.globals.size()) {
                    lh = migFnvStr(mod.globals[lv.rootId].migPrimaryKey, lh);
                } else if (lv.rootKind == HirLValue::RootKind::Local) {
                    lh = migFnvU64(alpha.mapLocal(lv.rootId), lh);
                } else {
                    lh = migFnvU64(lv.rootId, lh);
                }
                lh = migFnvStr(bodyTypeKey(lv.rootType), lh);
                lh = self(self, lv.rootExpr.get(), lh, alpha);
                lh = migFnvU64(lv.steps.size(), lh);
                for (const auto& step : lv.steps) {
                    lh = migFnvU64(static_cast<uint64_t>(step.kind), lh);
                    lh = migFnvU64(step.fieldIndex, lh);
                    lh = migFnvU64(step.isVirtual ? 1ULL : 0ULL, lh);
                    lh = migFnvU64(step.vcallIfaceHash, lh);
                    lh = migFnvU64(step.getterSlotIdx, lh);
                    lh = migFnvU64(step.setterSlotIdx, lh);
                    if (step.getterFuncId != INVALID_LIR_ID) {
                        lh = hashCalleeId(step.getterFuncId, lh);
                    }
                    if (step.setterFuncId != INVALID_LIR_ID) {
                        lh = hashCalleeId(step.setterFuncId, lh);
                    }
                    lh = self(self, step.indexExpr.get(), lh, alpha);
                    for (const auto& ia : step.indexArgs) {
                        lh = self(self, ia.get(), lh, alpha);
                    }
                }
                return lh;
            };
            h = self(self, expr->object.get(), h, alpha);
            h = self(self, expr->indexExpr.get(), h, alpha);
            h = self(self, expr->safeAction.get(), h, alpha);
            h = self(self, expr->fallbackExpr.get(), h, alpha);
            for (const auto& ea : expr->enumPayloadArgs) {
                h = self(self, ea.get(), h, alpha);
            }
            h = self(self, expr->operand.get(), h, alpha);
            h = self(self, expr->lhs.get(), h, alpha);
            h = self(self, expr->rhs.get(), h, alpha);
            if (expr->isMutatingCall) {
                h = hashLV(expr->mutatingLValue, h);
            }
            h = migFnvU64(expr->callArgs.size(), h);
            for (const auto& ca : expr->callArgs) {
                h = migFnvU64(ca.paramIndex, h);
                h = self(self, ca.value.get(), h, alpha);
                if (ca.isMutPtr) {
                    h = hashLV(ca.mutPtrLValue, h);
                }
            }
            h = self(self, expr->arrayInitBody.get(), h, alpha);
            for (const auto& ae : expr->arrayElems) {
                h = self(self, ae.get(), h, alpha);
            }
            for (const auto& ce : expr->closureCaptureExprs) {
                h = self(self, ce.get(), h, alpha);
            }
            h = self(self, expr->cond.get(), h, alpha);
            h = self(self, expr->thenBranch.get(), h, alpha);
            h = self(self, expr->elseBranch.get(), h, alpha);
            h = self(self, expr->whenSubject.get(), h, alpha);
            for (const auto& we : expr->whenEntries) {
                h = migFnvU64(we.isElse ? 1ULL : 0ULL, h);
                for (const auto& wc : we.conditions) {
                    h = migFnvU64(static_cast<uint64_t>(wc.kind), h);
                    h = migFnvStr(bodyTypeKey(wc.targetType), h);
                    h = migFnvU64(static_cast<uint64_t>(wc.enumVariantOrdinal + 1), h);
                    h = migFnvU64(static_cast<uint64_t>(wc.witnessTypeParamIndex + 1), h);
                    h = migFnvU64(wc.witnessSiteNullable ? 1ULL : 0ULL, h);
                    h = self(self, wc.expr.get(), h, alpha);
                }
                h = self(self, we.body.get(), h, alpha);
            }
            for (const auto& st : expr->stmts) {
                if (st == nullptr) {
                    h = migFnvU64(0ULL, h);
                    continue;
                }
                h = migFnvU64(static_cast<uint64_t>(st->kind) + 100ULL, h);
                h = migFnvStr(bodyTypeKey(st->varType), h);
                if (st->kind == HirStmt::Kind::Assign) {
                    h = migFnvU64(static_cast<uint64_t>(st->assignOp), h);
                    h = migFnvU64(st->operatorIsVirtual ? 1ULL : 0ULL, h);
                    h = migFnvU64(st->operatorIfaceHash, h);
                    h = migFnvU64(st->operatorSlotIdx, h);
                    if (st->operatorFuncId != INVALID_LIR_ID) {
                        h = hashCalleeId(st->operatorFuncId, h);
                    }
                } else if (st->kind == HirStmt::Kind::IncDec) {
                    h = migFnvU64(st->isIncrement ? 1ULL : 0ULL, h);
                    h = migFnvU64(st->operatorIsVirtual ? 1ULL : 0ULL, h);
                    h = migFnvU64(st->operatorIfaceHash, h);
                    h = migFnvU64(st->operatorSlotIdx, h);
                    if (st->operatorFuncId != INVALID_LIR_ID) {
                        h = hashCalleeId(st->operatorFuncId, h);
                    }
                }
                if (st->kind == HirStmt::Kind::While || st->kind == HirStmt::Kind::DoWhile || st->kind == HirStmt::Kind::For) {
                    h = migFnvU64(alpha.mapLoop(st->loopId), h);
                }
                if (st->kind == HirStmt::Kind::For) {
                    h = migFnvU64(st->forIsDestructure ? 1ULL : 0ULL, h);
                    h = migFnvU64(st->forIsIndexedArray ? 1ULL : 0ULL, h);
                    h = migFnvU64(st->forIsIndexedSlice ? 1ULL : 0ULL, h);
                    h = migFnvU64(st->forIsIndexedList ? 1ULL : 0ULL, h);
                    h = migFnvU64(st->forIsIterator ? 1ULL : 0ULL, h);
                    h = migFnvU64(st->forNextIsMutating ? 1ULL : 0ULL, h);
                    if (st->forListSizeGetterFn != INVALID_LIR_ID) {
                        h = hashCalleeId(st->forListSizeGetterFn, h);
                    }
                    if (st->forListGetFn != INVALID_LIR_ID) {
                        h = hashCalleeId(st->forListGetFn, h);
                    }
                    if (st->forIteratorFn != INVALID_LIR_ID) {
                        h = hashCalleeId(st->forIteratorFn, h);
                    }
                    h = migFnvU64(st->forIteratorVirtual ? 1ULL : 0ULL, h);
                    h = migFnvU64(st->forIteratorIfaceHash, h);
                    h = migFnvU64(st->forIteratorSlotIdx, h);
                    if (st->forHasNextFn != INVALID_LIR_ID) {
                        h = hashCalleeId(st->forHasNextFn, h);
                    }
                    h = migFnvU64(st->forHasNextVirtual ? 1ULL : 0ULL, h);
                    h = migFnvU64(st->forHasNextIfaceHash, h);
                    h = migFnvU64(st->forHasNextSlotIdx, h);
                    if (st->forNextFn != INVALID_LIR_ID) {
                        h = hashCalleeId(st->forNextFn, h);
                    }
                    h = migFnvU64(st->forNextVirtual ? 1ULL : 0ULL, h);
                    h = migFnvU64(st->forNextIfaceHash, h);
                    h = migFnvU64(st->forNextSlotIdx, h);
                }
                if (st->kind == HirStmt::Kind::VarDecl || st->kind == HirStmt::Kind::For) {
                    if (alpha.maskFreeRefs) {
                        alpha.boundLocals.insert(st->varId);
                    }
                    h = migFnvU64(alpha.mapLocal(st->varId), h);
                } else if (st->kind == HirStmt::Kind::DestructureDecl) {
                    for (const auto& di : st->destructureItems) {
                        if (alpha.maskFreeRefs) {
                            alpha.boundLocals.insert(di.varId);
                        }
                        h = migFnvU64(alpha.mapLocal(di.varId), h);
                    }
                }
                if (st->kind == HirStmt::Kind::LocalFunc && st->localFunc != nullptr) {
                    h = migFnvStr(st->localFunc->name, h);
                    h = migFnvU64(alpha.mapLocalFunc(st->localFunc->id), h);
                    h = migFnvStr(formatCaptureIds(st->localFunc->captureIdentities, true, true), h);
                    if (!alpha.skipNestedBodies) {
                        h = self(self, st->localFunc->body.get(), h, alpha);
                    }
                    continue;
                }
                h = self(self, st->value.get(), h, alpha);
                h = hashLV(st->lvalue, h);
                h = self(self, st->iterable.get(), h, alpha);
                h = self(self, st->cond.get(), h, alpha);
                h = self(self, st->body.get(), h, alpha);
                h = self(self, st->expr.get(), h, alpha);
            }
            h = self(self, expr->tailExpr.get(), h, alpha);
            h = self(self, expr->returnValue.get(), h, alpha);
            return h;
        };
        auto finishBodyHash = [&](const HirExpr* expr) -> uint64_t {
            BodyAlphaCtx alpha;
            uint64_t h = hashNormalizedExprImpl(hashNormalizedExprImpl, expr, 14695981039346656037ULL, alpha);
            return (h == 0ULL) ? 1ULL : h;
        };
        // 仅对当前执行体自身（不含嵌套闭包与局部函数体，各自拥有独立条目与标志）求哈希，用于判断普通/成员函数自身是否被改写
        auto finishOwnBodyHash = [&](const HirExpr* expr) -> uint64_t {
            BodyAlphaCtx alpha;
            alpha.skipNestedBodies = true;
            uint64_t h = hashNormalizedExprImpl(hashNormalizedExprImpl, expr, 14695981039346656037ULL, alpha);
            return (h == 0ULL) ? 1ULL : h;
        };

        auto scanHirTree = [&](auto&& self, const HirExpr* expr, MigScopeCtx& scope) -> void {
            if (expr == nullptr) {
                return;
            }
            auto visitType = [&](auto&& vself, TypeId tid) -> void {
                if (!mod.types.isValid(tid)) {
                    return;
                }
                TypeId canon = mod.types.canonicalOf(tid);
                const TypeInfo& ti = mod.types.get(canon);
                if (ti.kind == TypeKind::Nullable || ti.kind == TypeKind::InlineArray || ti.kind == TypeKind::Range || ti.kind == TypeKind::RawArray) {
                    vself(vself, ti.elemType);
                    return;
                }
                if (ti.kind == TypeKind::Function) {
                    for (TypeId pt : ti.funcParamTypes) {
                        vself(vself, pt);
                    }
                    vself(vself, ti.funcReturnType);
                    return;
                }
                if (ti.isClosureEnv || hir.varBoxValueTypes.find(canon) != hir.varBoxValueTypes.end() || hir.samWrapperIfaceTypes.find(canon) != hir.samWrapperIfaceTypes.end()) {
                    return;
                }
                if ((ti.isAnonymous || ti.isLocal) && canon < localOrAnonAssigned.size() && localOrAnonAssigned[canon] == 0u) {
                    localOrAnonAssigned[canon] = 1u;
                    auto& tm = mod.typeMigrationMetas[canon];
                    std::string capPk;
                    std::string capFk;
                    if (auto tcit = hir.typeCaptureIdentities.find(canon); tcit != hir.typeCaptureIdentities.end()) {
                        capPk = formatCaptureIds(tcit->second, false);
                        capFk = formatCaptureIds(tcit->second, true);
                        if (hasAmbigCapture(tcit->second)) {
                            tm.migFlags |= 1u; // YK_YKB_TFLAG_AMBIG_CAPTURE
                        }
                        if (hasUnprovenCapture(tcit->second)) {
                            tm.migFlags |= 2u; // YK_YKB_TFLAG_UNPROVEN_CONTRACT
                        }
                    }
                    if (ti.isAnonymous) {
                        std::string ifacesPk;
                        std::string ifacesFk;
                        for (size_t ii = 0; ii < ti.implementedInterfaces.size(); ++ii) {
                            if (ii > 0) {
                                ifacesPk += "&";
                                ifacesFk += "&";
                            }
                            ifacesPk += typePrimaryKey(ti.implementedInterfaces[ii]);
                            ifacesFk += typeFallbackKey(ti.implementedInterfaces[ii]);
                        }
                        tm.migKind = 4u;
                        tm.primaryKey = "anon:" + scope.primaryKey + "/$obj(" + ifacesPk + ")|caps(" + capPk + ")";
                        std::string baseFk = scope.fallbackKey.empty() ? scope.primaryKey : scope.fallbackKey;
                        std::string candFk = "anon:" + baseFk + "/$obj(" + ifacesFk + ")|caps(" + capFk + ")";
                        if (candFk != tm.primaryKey) {
                            tm.fallbackKey = std::move(candFk);
                        }
                    } else {
                        tm.migKind = 6u;
                        tm.primaryKey = "local:" + scope.primaryKey + "/$type:" + ti.name + "|caps(" + capPk + ")";
                        std::string baseFk = scope.fallbackKey.empty() ? scope.primaryKey : scope.fallbackKey;
                        std::string candFk = "local:" + baseFk + "/$type:" + ti.name + "|caps(" + capFk + ")";
                        if (candFk != tm.primaryKey) {
                            tm.fallbackKey = std::move(candFk);
                        }
                    }
                    uint64_t typeSelfH = migFnvStr(tm.primaryKey);
                    typeSelfH = migFnvStr(capFk, typeSelfH);
                    for (size_t mfi = 0; mfi < hir.functions.size(); ++mfi) {
                        const auto& mhf = hir.functions[mfi];
                        if (mhf.isBuiltin || !mod.types.isValid(mhf.ownerStructType) || mod.types.canonicalOf(mhf.ownerStructType) != canon) {
                            continue;
                        }
                        typeSelfH = migFnvStr(mhf.name, typeSelfH);
                        typeSelfH = migFnvU64(finishBodyHash(mhf.body.get()), typeSelfH);
                    }
                    tm.migSelfBodyHash = (typeSelfH == 0ULL) ? 1ULL : typeSelfH;
                    tm.migOuterBodyHash = scope.outerBodyHash;

                    for (size_t mfi = 0; mfi < hir.functions.size(); ++mfi) {
                        const auto& mhf = hir.functions[mfi];
                        if (mhf.isBuiltin || !mod.types.isValid(mhf.ownerStructType) || mod.types.canonicalOf(mhf.ownerStructType) != canon) {
                            continue;
                        }
                        auto [mpk, mfk] = buildHirFuncKeys(mhf);
                        uint64_t mBodyH = finishBodyHash(mhf.body.get());
                        uint64_t mOwnBodyH = finishOwnBodyHash(mhf.body.get());
                        uint32_t mlirId = m_hirFuncToLirId[mfi];
                        if (mlirId < mod.functions.size()) {
                            mod.functions[mlirId].migClosureKind = 0u;
                            mod.functions[mlirId].migPrimaryKey = mpk;
                            mod.functions[mlirId].migFallbackKey = mfk;
                            mod.functions[mlirId].migOwnerType = canon;
                            mod.functions[mlirId].migSelfBodyHash = mOwnBodyH;
                            mod.functions[mlirId].migOuterBodyHash = tm.migSelfBodyHash;
                        }
                        if (mhf.body != nullptr && !mhf.isImported && !mhf.isNative && !mhf.isExternal) {
                            MigScopeCtx mscope{mpk, mfk, mBodyH};
                            self(self, mhf.body.get(), mscope);
                        }
                    }
                }
            };

            auto scanLV = [&](const HirLValue& lv) {
                visitType(visitType, lv.rootType);
                self(self, lv.rootExpr.get(), scope);
                for (const auto& step : lv.steps) {
                    visitType(visitType, step.resultType);
                    self(self, step.indexExpr.get(), scope);
                    for (const auto& ia : step.indexArgs) {
                        self(self, ia.get(), scope);
                    }
                }
            };

            auto scanSt = [&](const HirStmt* st) -> void {
                if (st == nullptr) {
                    return;
                }
                visitType(visitType, st->varType);
                visitType(visitType, st->forElemType);
                visitType(visitType, st->forIterObjType);
                for (const auto& d : st->destructureItems) {
                    visitType(visitType, d.varType);
                }
                if (st->kind == HirStmt::Kind::LocalFunc && st->localFunc != nullptr) {
                    const HirFunction& lf = *st->localFunc;
                    auto fmtLocalFn = [&](bool fb) {
                        std::string s = lf.name + "(";
                        size_t userN = lf.params.size() >= lf.captures.size() ? (lf.params.size() - lf.captures.size()) : lf.params.size();
                        for (size_t pi = 0; pi < userN; ++pi) {
                            if (pi > 0) {
                                s += ",";
                            }
                            if (pi < lf.logicalParamKeys.size()) {
                                s += lf.logicalParamKeys[pi];
                            } else {
                                s += fb ? typeFallbackKey(lf.params[pi].type) : typePrimaryKey(lf.params[pi].type);
                            }
                        }
                        s += ")->" + (!lf.logicalReturnKey.empty() ? lf.logicalReturnKey : (fb ? typeFallbackKey(lf.returnType) : typePrimaryKey(lf.returnType)));
                        return s;
                    };
                    std::string lsigPk = fmtLocalFn(false);
                    std::string lsigFk = fmtLocalFn(true);
                    std::string lcapPk = formatCaptureIds(lf.captureIdentities, false);
                    std::string lcapFk = formatCaptureIds(lf.captureIdentities, true);
                    std::string lpk = scope.primaryKey + "/$lfn:" + lsigPk + "|caps(" + lcapPk + ")";
                    std::string baseFk = scope.fallbackKey.empty() ? scope.primaryKey : scope.fallbackKey;
                    std::string lfk = baseFk + "/$lfn:" + lsigFk + "|caps(" + lcapFk + ")";
                    if (lfk == lpk) {
                        lfk.clear();
                    }
                    uint64_t lBodyH = finishBodyHash(lf.body.get());
                    localFuncKeyMap[lf.id] = {lpk, lfk};
                    if (auto lit = m_liftedHirToLirId.find(&lf); lit != m_liftedHirToLirId.end() && lit->second < mod.functions.size()) {
                        auto& outFn = mod.functions[lit->second];
                        outFn.migClosureKind = 3u; // YK_YKB_FN_LOCAL
                        outFn.migAmbigCapture = hasAmbigCapture(lf.captureIdentities);
                        outFn.migUnproven = hasUnprovenCapture(lf.captureIdentities);
                        outFn.migPrimaryKey = lpk;
                        outFn.migFallbackKey = lfk;
                        outFn.migSelfBodyHash = lBodyH;
                        outFn.migOuterBodyHash = scope.outerBodyHash;
                    }
                    MigScopeCtx lscope{lpk, lfk, lBodyH};
                    self(self, lf.body.get(), lscope);
                    return;
                }
                self(self, st->value.get(), scope);
                scanLV(st->lvalue);
                self(self, st->iterable.get(), scope);
                self(self, st->cond.get(), scope);
                self(self, st->body.get(), scope);
                self(self, st->expr.get(), scope);
            };

            if ((expr->kind == HirExpr::Kind::Call || expr->kind == HirExpr::Kind::MethodCall || expr->kind == HirExpr::Kind::StructConstruct) && expr->symbolId < hir.functions.size()) {
                visitType(visitType, hir.functions[expr->symbolId].ownerStructType);
            }
            visitType(visitType, expr->type);
            visitType(visitType, expr->castTargetType);

            if (expr->kind == HirExpr::Kind::ClosureCreate && expr->closureFunc != nullptr) {
                for (const auto& ce : expr->closureCaptureExprs) {
                    self(self, ce.get(), scope);
                }
                const HirFunction& cf = *expr->closureFunc;
                std::string sigPk = !cf.logicalClosureTypeSigKey.empty() ? cf.logicalClosureTypeSigKey : typePrimaryKey(expr->type);
                std::string sigFk = !cf.logicalClosureTypeSigKey.empty() ? cf.logicalClosureTypeSigKey : typeFallbackKey(expr->type);
                uint32_t lirId = INVALID_LIR_ID;
                if (auto cit = m_liftedHirToLirId.find(&cf); cit != m_liftedHirToLirId.end()) {
                    lirId = cit->second;
                }
                if (!cf.isFunctionReference) {
                    std::string ccapPk = formatCaptureIds(cf.captureIdentities, false);
                    std::string ccapFk = formatCaptureIds(cf.captureIdentities, true);
                    std::string pk = scope.primaryKey + "/$lam(" + sigPk + ")|caps(" + ccapPk + ")";
                    std::string baseFk = scope.fallbackKey.empty() ? scope.primaryKey : scope.fallbackKey;
                    std::string fk = baseFk + "/$lam(" + sigFk + ")|caps(" + ccapFk + ")";
                    if (fk == pk) {
                        fk.clear();
                    }
                    uint64_t lamBodyH = finishBodyHash(cf.body.get());
                    if (mod.types.isValid(expr->closureEnvType)) {
                        TypeId envCanon = mod.types.canonicalOf(expr->closureEnvType);
                        if (envCanon < mod.typeMigrationMetas.size()) {
                            mod.typeMigrationMetas[envCanon].migKind = 5u;
                            mod.typeMigrationMetas[envCanon].primaryKey = "lamenv:" + pk;
                            mod.typeMigrationMetas[envCanon].fallbackKey = fk.empty() ? std::string{} : ("lamenv:" + fk);
                        }
                    }
                    if (lirId < mod.functions.size()) {
                        auto& outFn = mod.functions[lirId];
                        outFn.migClosureKind = 2u; // YK_YKB_FN_LAMBDA
                        outFn.migAmbigCapture = hasAmbigCapture(cf.captureIdentities);
                        outFn.migUnproven = hasUnprovenCapture(cf.captureIdentities);
                        outFn.migPrimaryKey = pk;
                        outFn.migFallbackKey = fk;
                        outFn.migClosureEnvType = expr->closureEnvType;
                        outFn.migSelfBodyHash = lamBodyH;
                        outFn.migOuterBodyHash = scope.outerBodyHash;
                    }
                    MigScopeCtx cscope{pk, fk, lamBodyH};
                    self(self, cf.body.get(), cscope);
                } else {
                    const HirExpr* inner = cf.body.get();
                    while (inner != nullptr && (inner->kind == HirExpr::Kind::NullableWrap || inner->kind == HirExpr::Kind::UncheckedRefCast || inner->kind == HirExpr::Kind::SmartCastRef)) {
                        inner = inner->operand.get();
                    }
                    bool hasEnv = mod.types.isValid(expr->closureEnvType);
                    // 绑定引用接收者身份由 captureIdentities 与自由引用位置无关的接收者结构共同编码，避免局部重编号抹平 a::get 与 b::get
                    std::string fcapPk = formatCaptureIds(cf.captureIdentities, false);
                    std::string fcapFk = formatCaptureIds(cf.captureIdentities, true);
                    BodyAlphaCtx recvAlpha;
                    recvAlpha.maskFreeRefs = true;
                    uint64_t frefCapH = migFnvStr(fcapFk, 14695981039346656037ULL);
                    for (const auto& ce : expr->closureCaptureExprs) {
                        frefCapH = hashNormalizedExprImpl(hashNormalizedExprImpl, ce.get(), frefCapH, recvAlpha);
                    }
                    std::string capSuffixPk = (expr->closureCaptureExprs.empty() && fcapPk.empty()) ? std::string{} : ("|caps(" + fcapPk + ")|cap=" + std::to_string(frefCapH));
                    std::string capSuffixFk = (expr->closureCaptureExprs.empty() && fcapFk.empty()) ? std::string{} : ("|caps(" + fcapFk + ")|cap=" + std::to_string(frefCapH));
                    std::string pk;
                    std::string fk;
                    if (inner != nullptr && (inner->kind == HirExpr::Kind::Call || inner->kind == HirExpr::Kind::MethodCall) && inner->symbolId < hir.functions.size()) {
                        visitType(visitType, hir.functions[inner->symbolId].ownerStructType);
                        auto [tpk, tfk] = buildHirFuncKeys(hir.functions[inner->symbolId]);
                        std::string tag = hasEnv ? "fref:bound:" : "fref:fn:";
                        pk = tag + tpk + "|sig=" + sigPk + capSuffixPk;
                        std::string bfk = tfk.empty() ? tpk : tfk;
                        fk = tag + bfk + "|sig=" + sigFk + capSuffixFk;
                    } else if (inner != nullptr && inner->kind == HirExpr::Kind::VirtualCall) {
                        pk = "fref:vcall:" + std::to_string(inner->vcallIfaceHash) + ":" + std::to_string(inner->vcallSlotIdx) + "|sig=" + sigPk + capSuffixPk;
                        fk = "fref:vcall:" + std::to_string(inner->vcallIfaceHash) + ":" + std::to_string(inner->vcallSlotIdx) + "|sig=" + sigFk + capSuffixFk;
                    } else if (inner != nullptr && inner->kind == HirExpr::Kind::EnumConstruct) {
                        pk = "fref:enumv:" + typePrimaryKey(inner->type) + ":" + std::to_string(inner->enumVariantIndex) + "|sig=" + sigPk + capSuffixPk;
                        fk = "fref:enumv:" + typeFallbackKey(inner->type) + ":" + std::to_string(inner->enumVariantIndex) + "|sig=" + sigFk + capSuffixFk;
                    } else if (inner != nullptr && inner->kind == HirExpr::Kind::LocalFuncCall) {
                        auto lfit = localFuncKeyMap.find(inner->symbolId);
                        std::string lpk = (lfit != localFuncKeyMap.end()) ? lfit->second.first : ("lfn#" + std::to_string(inner->symbolId));
                        std::string lfk = (lfit != localFuncKeyMap.end() && !lfit->second.second.empty()) ? lfit->second.second : lpk;
                        pk = "fref:lfn:" + lpk + "|sig=" + sigPk + capSuffixPk;
                        fk = "fref:lfn:" + lfk + "|sig=" + sigFk + capSuffixFk;
                    } else {
                        pk = "fref:expr:" + scope.primaryKey + "|sig=" + sigPk + capSuffixPk;
                        std::string bfk = scope.fallbackKey.empty() ? scope.primaryKey : scope.fallbackKey;
                        fk = "fref:expr:" + bfk + "|sig=" + sigFk + capSuffixFk;
                    }
                    if (fk == pk) {
                        fk.clear();
                    }
                    if (hasEnv) {
                        TypeId envCanon = mod.types.canonicalOf(expr->closureEnvType);
                        if (envCanon < mod.typeMigrationMetas.size()) {
                            mod.typeMigrationMetas[envCanon].migKind = 5u;
                            mod.typeMigrationMetas[envCanon].primaryKey = "frefenv:" + pk;
                            mod.typeMigrationMetas[envCanon].fallbackKey = fk.empty() ? std::string{} : ("frefenv:" + fk);
                        }
                    }
                    if (lirId < mod.functions.size()) {
                        auto& outFn = mod.functions[lirId];
                        outFn.migClosureKind = 1u; // YK_YKB_FN_FREF_ADAPTER
                        outFn.migAmbigCapture = hasAmbigCapture(cf.captureIdentities);
                        outFn.migUnproven = hasUnprovenCapture(cf.captureIdentities);
                        outFn.migPrimaryKey = pk;
                        outFn.migFallbackKey = fk;
                        outFn.migClosureEnvType = expr->closureEnvType;
                        outFn.migSelfBodyHash = finishBodyHash(cf.body.get()) ^ frefCapH;
                        outFn.migOuterBodyHash = scope.outerBodyHash;
                    }
                }
                return;
            }

            for (const auto& te : expr->templateExprs) {
                self(self, te.get(), scope);
            }
            self(self, expr->object.get(), scope);
            self(self, expr->indexExpr.get(), scope);
            self(self, expr->safeAction.get(), scope);
            self(self, expr->fallbackExpr.get(), scope);
            for (const auto& ea : expr->enumPayloadArgs) {
                self(self, ea.get(), scope);
            }
            self(self, expr->operand.get(), scope);
            self(self, expr->lhs.get(), scope);
            self(self, expr->rhs.get(), scope);
            if (expr->isMutatingCall) {
                scanLV(expr->mutatingLValue);
            }
            for (const auto& ca : expr->callArgs) {
                self(self, ca.value.get(), scope);
                if (ca.isMutPtr) {
                    scanLV(ca.mutPtrLValue);
                }
            }
            self(self, expr->arrayInitBody.get(), scope);
            for (const auto& ae : expr->arrayElems) {
                self(self, ae.get(), scope);
            }
            for (const auto& ce : expr->closureCaptureExprs) {
                self(self, ce.get(), scope);
            }
            self(self, expr->cond.get(), scope);
            self(self, expr->thenBranch.get(), scope);
            self(self, expr->elseBranch.get(), scope);
            self(self, expr->whenSubject.get(), scope);
            for (const auto& we : expr->whenEntries) {
                for (const auto& wc : we.conditions) {
                    visitType(visitType, wc.targetType);
                    self(self, wc.expr.get(), scope);
                }
                self(self, we.body.get(), scope);
            }
            for (const auto& st : expr->stmts) {
                scanSt(st.get());
            }
            self(self, expr->tailExpr.get(), scope);
            self(self, expr->returnValue.get(), scope);
        };

        // 1. 初值中的闭包可引用后声明的顶层变量，计算体指纹前须备齐所有读写目标的稳定键
        for (size_t gi = 0; gi < hir.globals.size() && gi < mod.globals.size(); ++gi) {
            const auto& hg = hir.globals[gi];
            auto& lg = mod.globals[gi];
            std::string ns = hg.ownerNamespace.empty() ? hir.moduleName : hg.ownerNamespace;
            if (hg.isPrivate) {
                lg.migPrimaryKey = "priv:" + ns + "::" + normFile(hg.sourceFile.empty() ? hir.sourceFile : hg.sourceFile) + "::" + hg.name;
                lg.migFallbackKey = "priv:" + ns + "::" + hg.name;
            } else {
                lg.migPrimaryKey = "pub:" + ns + "::" + hg.name;
                lg.migFallbackKey.clear();
            }
        }
        for (size_t gi = 0; gi < hir.globals.size() && gi < mod.globals.size(); ++gi) {
            const auto& hg = hir.globals[gi];
            const auto& lg = mod.globals[gi];
            if (!hg.isNative && hg.initExpr != nullptr) {
                MigScopeCtx gscope{"ginit:" + lg.migPrimaryKey, lg.migFallbackKey.empty() ? std::string{} : ("ginit:" + lg.migFallbackKey), finishBodyHash(hg.initExpr.get())};
                scanHirTree(scanHirTree, hg.initExpr.get(), gscope);
            }
        }

        // 2. 扫描所有非局部/非匿名宿主的顶层、成员、构造与单例初始化函数
        for (size_t fi = 0; fi < hir.functions.size(); ++fi) {
            const auto& hf = hir.functions[fi];
            if (hf.isBuiltin) {
                continue;
            }
            if (mod.types.isValid(hf.ownerStructType)) {
                TypeId ownerCanon = mod.types.canonicalOf(hf.ownerStructType);
                const TypeInfo& oti = mod.types.get(ownerCanon);
                if (oti.isAnonymous || oti.isLocal) {
                    continue;
                }
            }
            auto [pk, fk] = buildHirFuncKeys(hf);
            uint64_t fBodyH = finishBodyHash(hf.body.get());
            uint64_t fOwnBodyH = finishOwnBodyHash(hf.body.get());
            uint32_t lirId = m_hirFuncToLirId[fi];
            if (lirId < mod.functions.size()) {
                mod.functions[lirId].migClosureKind = 0u;
                mod.functions[lirId].migPrimaryKey = pk;
                mod.functions[lirId].migFallbackKey = fk;
                mod.functions[lirId].migOwnerType = mod.types.isValid(hf.ownerStructType) ? mod.types.canonicalOf(hf.ownerStructType) : INVALID_TYPE_ID;
                mod.functions[lirId].migSelfBodyHash = fOwnBodyH;
            }
            if (hf.body != nullptr && !hf.isImported && !hf.isNative && !hf.isExternal) {
                MigScopeCtx fscope{pk, fk, fBodyH};
                scanHirTree(scanHirTree, hf.body.get(), fscope);
            }
        }

        // 兜底：若存在未被宿主表达式触达的局部/匿名类型成员函数，补充其默认迁移键
        for (size_t fi = 0; fi < hir.functions.size(); ++fi) {
            const auto& hf = hir.functions[fi];
            if (hf.isBuiltin) {
                continue;
            }
            uint32_t lirId = m_hirFuncToLirId[fi];
            if (lirId < mod.functions.size() && mod.functions[lirId].migPrimaryKey.empty()) {
                auto [pk, fk] = buildHirFuncKeys(hf);
                mod.functions[lirId].migClosureKind = 0u;
                mod.functions[lirId].migPrimaryKey = std::move(pk);
                mod.functions[lirId].migFallbackKey = std::move(fk);
                mod.functions[lirId].migOwnerType = mod.types.isValid(hf.ownerStructType) ? mod.types.canonicalOf(hf.ownerStructType) : INVALID_TYPE_ID;
            }
        }
        if (mod.initFuncIndex >= 0 && static_cast<size_t>(mod.initFuncIndex) < mod.functions.size()) {
            mod.functions[static_cast<size_t>(mod.initFuncIndex)].migClosureKind = 0u;
            mod.functions[static_cast<size_t>(mod.initFuncIndex)].migPrimaryKey = mod.moduleName + "::<init>()";
        }

        // 3. 计算独立于合成计数器的结构布局与逻辑契约指纹（泛型规范声明按 #param:<i> 编码被擦除槽，使用位置保留完整逻辑类型）
        auto logicalImplementedIfaces = [&](TypeId tid, const TypeInfo& ti) -> std::vector<std::string> {
            if (auto gdit = hir.genericDeclLogicalKeys.find(tid); gdit != hir.genericDeclLogicalKeys.end()) {
                return gdit->second.implementedIfaceKeys;
            }
            std::vector<std::string> keys;
            keys.reserve(ti.implementedInterfaces.size());
            for (TypeId iid : ti.implementedInterfaces) {
                keys.push_back(typeFallbackKey(iid));
            }
            std::sort(keys.begin(), keys.end());
            keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
            return keys;
        };
        std::vector<uint64_t> layoutMemo(totalTypes, 0ULL);
        std::vector<uint64_t> layoutPhysMemo(totalTypes, 0ULL);
        std::vector<uint64_t> concreteLayoutMemo(totalTypes, 0ULL);
        std::unordered_set<TypeId> layoutVisiting;
        auto computeMigLayoutHashImpl = [&](auto&& self, TypeId tid, bool useGdk, bool includeLogicalKey = true) -> uint64_t {
            if (!mod.types.isValid(tid)) {
                return 0ULL;
            }
            auto& memo = !useGdk ? concreteLayoutMemo : (includeLogicalKey ? layoutMemo : layoutPhysMemo);
            if (tid < memo.size() && memo[tid] != 0ULL) {
                return memo[tid];
            }
            const TypeInfo& ti = mod.types.get(tid);
            if (ti.kind == TypeKind::Interface) {
                uint64_t ih = 0ULL;
                if (useGdk && mod.types.canonicalOf(tid) == tid) {
                    if (auto iit = hir.interfaceContractHashes.find(tid); iit != hir.interfaceContractHashes.end()) {
                        ih = iit->second;
                    }
                }
                if (ih == 0ULL) {
                    ih = migFnvStr("iface:" + typeFallbackKey(tid));
                }
                if (ih == 0ULL) {
                    ih = 1ULL;
                }
                memo[tid] = ih;
                return ih;
            }
            const auto gdit = hir.genericDeclLogicalKeys.find(tid);
            const bool hasGdk = (useGdk && mod.types.canonicalOf(tid) == tid && gdit != hir.genericDeclLogicalKeys.end());
            uint64_t h = migFnvU64(static_cast<uint64_t>(ti.kind));
            h = migFnvU64(ti.size, h);
            h = migFnvU64(ti.align, h);
            h = migFnvU64(ti.heapSize, h);
            h = migFnvU64(ti.heapAlign, h);
            h = migFnvU64(ti.explicitAlign, h);
            h = migFnvU64(ti.hasRefs ? 1ULL : 0ULL, h);
            h = migFnvU64(ti.hasConditionalRefs ? 1ULL : 0ULL, h);
            h = migFnvU64(ti.refOffsets.size(), h);
            for (uint32_t ro : ti.refOffsets) {
                h = migFnvU64(ro, h);
            }
            h = migFnvU64(ti.heapRefOffsets.size(), h);
            for (uint32_t hro : ti.heapRefOffsets) {
                h = migFnvU64(hro, h);
            }
            if (!layoutVisiting.insert(tid).second) {
                return (h == 0ULL) ? 1ULL : h;
            }
            auto isValueComposite = [&](TypeId ft) -> bool {
                if (!mod.types.isValid(ft)) {
                    return false;
                }
                const TypeInfo& fti = mod.types.get(mod.types.canonicalOf(ft));
                return fti.kind == TypeKind::Struct || fti.kind == TypeKind::Enum || fti.kind == TypeKind::InlineArray || (fti.kind == TypeKind::Nullable && fti.isNullableValue);
            };
            if (ti.kind == TypeKind::InlineArray) {
                h = migFnvU64(ti.arrayLen, h);
                h = migFnvU64(ti.elemStride, h);
                if (includeLogicalKey) {
                    h = migFnvStr(typeFallbackKey(ti.elemType), h);
                }
                if (isValueComposite(ti.elemType)) {
                    h = migFnvU64(self(self, ti.elemType, useGdk, includeLogicalKey), h);
                }
            } else if (ti.kind == TypeKind::Nullable && ti.isNullableValue) {
                h = migFnvU64(ti.nullableHasOffset, h);
                if (includeLogicalKey) {
                    h = migFnvStr(typeFallbackKey(ti.elemType), h);
                }
                if (isValueComposite(ti.elemType)) {
                    h = migFnvU64(self(self, ti.elemType, useGdk, includeLogicalKey), h);
                }
            } else if ((ti.kind == TypeKind::Class && ti.isBuiltinArray) || ti.kind == TypeKind::RawArray) {
                TypeId elemTid = (ti.kind == TypeKind::Class && ti.isBuiltinArray) ? mod.types.builtinArrayElemType(tid) : ti.elemType;
                h = migFnvU64(ti.elemStride, h);
                if (includeLogicalKey) {
                    h = migFnvStr(typeFallbackKey(elemTid), h);
                }
                if (isValueComposite(elemTid)) {
                    h = migFnvU64(self(self, elemTid, useGdk, includeLogicalKey), h);
                }
            }
            h = migFnvU64(ti.subFields.size(), h);
            for (size_t sfi = 0; sfi < ti.subFields.size(); ++sfi) {
                const auto& sf = ti.subFields[sfi];
                std::string sfKey = (hasGdk && sfi < gdit->second.subFieldKeys.size()) ? gdit->second.subFieldKeys[sfi] : (includeLogicalKey ? typeFallbackKey(sf.type) : std::string{});
                h = migFnvU64(sf.offset, h);
                h = migFnvU64(sf.count, h);
                h = migFnvU64(sf.stride, h);
                if (hasGdk || includeLogicalKey) {
                    h = migFnvStr(sfKey, h);
                }
                if (isValueComposite(sf.type)) {
                    h = migFnvU64(self(self, hasGdk ? mod.types.canonicalOf(sf.type) : sf.type, useGdk, hasGdk ? false : includeLogicalKey), h);
                }
            }
            h = migFnvU64(ti.fields.size(), h);
            for (size_t fi = 0; fi < ti.fields.size(); ++fi) {
                const auto& f = ti.fields[fi];
                std::string fKey = (hasGdk && fi < gdit->second.fieldKeys.size()) ? gdit->second.fieldKeys[fi] : (includeLogicalKey ? typeFallbackKey(f.type) : std::string{});
                h = migFnvStr(f.name, h);
                h = migFnvStr(fKey, h);
                h = migFnvU64(f.offset, h);
                h = migFnvU64(f.explicitAlign, h);
                if (isValueComposite(f.type)) {
                    h = migFnvU64(self(self, hasGdk ? mod.types.canonicalOf(f.type) : f.type, useGdk, hasGdk ? false : includeLogicalKey), h);
                }
            }
            if (ti.kind == TypeKind::Enum) {
                h = migFnvU64(ti.enumVariants.size(), h);
                for (size_t vi = 0; vi < ti.enumVariants.size(); ++vi) {
                    const auto& ev = ti.enumVariants[vi];
                    h = migFnvStr(ev.name, h);
                    h = migFnvU64(ev.ordinal, h);
                    h = migFnvU64(ev.size, h);
                    h = migFnvU64(ev.refOffsets.size(), h);
                    for (uint32_t ero : ev.refOffsets) {
                        h = migFnvU64(ero, h);
                    }
                    for (size_t efi = 0; efi < ev.fields.size(); ++efi) {
                        const auto& ef = ev.fields[efi];
                        std::string ek = (hasGdk && vi < gdit->second.enumVariantFieldKeys.size() && efi < gdit->second.enumVariantFieldKeys[vi].size()) ? gdit->second.enumVariantFieldKeys[vi][efi]
                                                                                                                                                         : (includeLogicalKey ? typeFallbackKey(ef.type) : std::string{});
                        h = migFnvStr(ef.name, h);
                        h = migFnvStr(ek, h);
                        h = migFnvU64(ef.offsetInEnum, h);
                        if (isValueComposite(ef.type)) {
                            h = migFnvU64(self(self, hasGdk ? mod.types.canonicalOf(ef.type) : ef.type, useGdk, hasGdk ? false : includeLogicalKey), h);
                        }
                    }
                }
            }
            if (ti.kind == TypeKind::Class || ti.kind == TypeKind::Struct || ti.kind == TypeKind::Enum) {
                std::vector<std::string> ifaces;
                if (useGdk) {
                    ifaces = logicalImplementedIfaces(tid, ti);
                } else {
                    for (TypeId iid : ti.implementedInterfaces) {
                        ifaces.push_back(typeFallbackKey(iid));
                    }
                    std::sort(ifaces.begin(), ifaces.end());
                    ifaces.erase(std::unique(ifaces.begin(), ifaces.end()), ifaces.end());
                }
                h = migFnvU64(ifaces.size(), h);
                for (const auto& ik : ifaces) {
                    h = migFnvStr(ik, h);
                }
            }
            layoutVisiting.erase(tid);
            h = clampNormalHash(h);
            memo[tid] = h;
            return h;
        };
        auto computeMigLayoutHash = [&](auto&& self, TypeId tid) -> uint64_t {
            (void)self;
            return computeMigLayoutHashImpl(computeMigLayoutHashImpl, tid, true, true);
        };

        for (size_t ti = 0; ti < totalTypes; ++ti) {
            TypeId tid = static_cast<TypeId>(ti);
            mod.typeMigrationMetas[ti].layoutHash = computeMigLayoutHash(computeMigLayoutHash, tid);
        }

        // 声明模块与空间内表示（D9、D11）：名义类型的声明模块取其限定名的首段（命名空间首段即模块名），局部与合成类型归本模块；
        // 表示哈希复用结构布局指纹（字段、逻辑类型键、偏移、对齐、嵌套值、枚举负载、GC 引用分布），再并入逻辑实现接口集合与种类，普通方法体不参与
        for (size_t ti = 0; ti < totalTypes; ++ti) {
            TypeId tid = static_cast<TypeId>(ti);
            auto& tm = mod.typeMigrationMetas[ti];
            const TypeInfo& info = mod.types.get(mod.types.canonicalOf(tid));
            tm.declModule = mod.moduleName;
            if (tm.migKind == 1u) {
                std::string key = typeFallbackKey(tid);
                size_t dot = key.find('.');
                if (dot != std::string::npos && dot > 0u) {
                    tm.declModule = key.substr(0, dot);
                }
            }
            // 只登记本模块声明或在本模块实例化的类型：仅被引用的上游非泛型类型由声明方登记；
            // 按分派需要拆出的泛型实例不得因存在推断字段跳过登记，若字段依赖具体擦除实参则附加实例级 rep-inst: 表示键
            const char* idPrefix = info.kind == TypeKind::Interface ? "interface:" : info.kind == TypeKind::Struct ? "struct:" : info.kind == TypeKind::Enum ? "enum:" : "class:";
            bool ownIdentity = info.typeHash == TypeTable::computeTypeHash(idPrefix + info.mangleName);
            auto gdit = hir.genericDeclLogicalKeys.find(tid);
            bool splitWithDeclKeys = (!ownIdentity && gdit != hir.genericDeclLogicalKeys.end());
            bool nominal = (tm.migKind == 1u || tm.migKind == 6u) && mod.types.canonicalOf(tid) == tid && (ownIdentity || splitWithDeclKeys) && (tm.declModule == mod.moduleName || !info.genericBaseName.empty()) &&
                           ((info.kind == TypeKind::Class && !info.isBuiltinArray) || info.kind == TypeKind::Struct || info.kind == TypeKind::Enum || info.kind == TypeKind::Interface);
            if (nominal) {
                if (gdit != hir.genericDeclLogicalKeys.end() && (gdit->second.hasUnprovenEvidence || !gdit->second.complete)) {
                    tm.migFlags |= 2u; // YK_YKB_TFLAG_UNPROVEN_CONTRACT
                    tm.repHash = 0xFFFFFFFFFFFFFFFFULL; // YK_TYPE_REP_UNPROVEN
                } else {
                    uint64_t rh = migFnvU64(tm.layoutHash);
                    rh = migFnvU64(static_cast<uint64_t>(info.kind), rh);
                    std::vector<std::string> ifaces = logicalImplementedIfaces(tid, info);
                    rh = migFnvU64(ifaces.size(), rh);
                    for (const auto& ik : ifaces) {
                        rh = migFnvStr(ik, rh);
                    }
                    tm.repHash = clampNormalHash(rh);
                }
            } else if (gdit != hir.genericDeclLogicalKeys.end() && (gdit->second.hasUnprovenEvidence || !gdit->second.complete)) {
                tm.migFlags |= 2u; // YK_YKB_TFLAG_UNPROVEN_CONTRACT
            }
            // 为每个实际实例化的拆分泛型实例及视图生成独立的 rep-inst: 表示契约，不依赖实例化顺序或 ownIdentity
            if (auto gilit = hir.genericInstLogicalFields.find(tid); gilit != hir.genericInstLogicalFields.end()) {
                const auto& instTi = mod.types.get(tid);
                std::string instKey = "rep-inst:" + mod.types.logicalTypeKey(tid, true);
                uint64_t irKeyHash = TypeTable::computeTypeHash(instKey);
                uint64_t concreteLh = migFnvU64(static_cast<uint64_t>(info.kind));
                concreteLh = migFnvU64(info.size, concreteLh);
                concreteLh = migFnvU64(info.align, concreteLh);
                concreteLh = migFnvU64(info.heapSize, concreteLh);
                concreteLh = migFnvU64(info.heapAlign, concreteLh);
                concreteLh = migFnvU64(info.explicitAlign, concreteLh);
                concreteLh = migFnvU64(info.hasRefs ? 1ULL : 0ULL, concreteLh);
                concreteLh = migFnvU64(info.hasConditionalRefs ? 1ULL : 0ULL, concreteLh);
                concreteLh = migFnvU64(info.refOffsets.size(), concreteLh);
                for (uint32_t ro : info.refOffsets) {
                    concreteLh = migFnvU64(ro, concreteLh);
                }
                concreteLh = migFnvU64(info.heapRefOffsets.size(), concreteLh);
                for (uint32_t hro : info.heapRefOffsets) {
                    concreteLh = migFnvU64(hro, concreteLh);
                }
                auto isValComp = [&](TypeId ft) -> bool {
                    if (!mod.types.isValid(ft)) {
                        return false;
                    }
                    const TypeInfo& fti = mod.types.get(mod.types.canonicalOf(ft));
                    return fti.kind == TypeKind::Struct || fti.kind == TypeKind::Enum || fti.kind == TypeKind::InlineArray || (fti.kind == TypeKind::Nullable && fti.isNullableValue);
                };
                concreteLh = migFnvU64(info.subFields.size(), concreteLh);
                for (const auto& sf : info.subFields) {
                    concreteLh = migFnvU64(sf.offset, concreteLh);
                    concreteLh = migFnvU64(sf.count, concreteLh);
                    concreteLh = migFnvU64(sf.stride, concreteLh);
                    concreteLh = migFnvStr(typeFallbackKey(sf.type), concreteLh);
                    if (isValComp(sf.type)) {
                        concreteLh = migFnvU64(computeMigLayoutHashImpl(computeMigLayoutHashImpl, sf.type, false, true), concreteLh);
                    }
                }
                concreteLh = migFnvU64(info.fields.size(), concreteLh);
                for (size_t fi = 0; fi < info.fields.size(); ++fi) {
                    const auto& f = info.fields[fi];
                    TypeId ft = (fi < gilit->second.size() && mod.types.isValid(gilit->second[fi])) ? gilit->second[fi] : f.type;
                    concreteLh = migFnvStr(f.name, concreteLh);
                    concreteLh = migFnvStr(typeFallbackKey(ft), concreteLh);
                    concreteLh = migFnvU64(f.offset, concreteLh);
                    concreteLh = migFnvU64(f.explicitAlign, concreteLh);
                    if (isValComp(ft)) {
                        concreteLh = migFnvU64(computeMigLayoutHashImpl(computeMigLayoutHashImpl, ft, false, true), concreteLh);
                    }
                }
                if (info.kind == TypeKind::Enum) {
                    concreteLh = migFnvU64(info.enumVariants.size(), concreteLh);
                    for (const auto& ev : info.enumVariants) {
                        concreteLh = migFnvStr(ev.name, concreteLh);
                        concreteLh = migFnvU64(ev.ordinal, concreteLh);
                        concreteLh = migFnvU64(ev.size, concreteLh);
                        concreteLh = migFnvU64(ev.refOffsets.size(), concreteLh);
                        for (uint32_t ero : ev.refOffsets) {
                            concreteLh = migFnvU64(ero, concreteLh);
                        }
                        concreteLh = migFnvU64(ev.fields.size(), concreteLh);
                        for (const auto& ef : ev.fields) {
                            concreteLh = migFnvStr(ef.name, concreteLh);
                            concreteLh = migFnvStr(typeFallbackKey(ef.type), concreteLh);
                            concreteLh = migFnvU64(ef.offsetInEnum, concreteLh);
                            if (isValComp(ef.type)) {
                                concreteLh = migFnvU64(computeMigLayoutHashImpl(computeMigLayoutHashImpl, ef.type, false, true), concreteLh);
                            }
                        }
                    }
                }
                std::vector<std::string> concreteIfaces;
                for (TypeId iid : instTi.implementedInterfaces) {
                    concreteIfaces.push_back(typeFallbackKey(iid));
                }
                std::sort(concreteIfaces.begin(), concreteIfaces.end());
                concreteIfaces.erase(std::unique(concreteIfaces.begin(), concreteIfaces.end()), concreteIfaces.end());
                concreteLh = migFnvU64(concreteIfaces.size(), concreteLh);
                for (const auto& ik : concreteIfaces) {
                    concreteLh = migFnvStr(ik, concreteLh);
                }
                uint64_t irh = migFnvU64(concreteLh);
                irh = migFnvU64(static_cast<uint64_t>(info.kind), irh);
                irh = migFnvU64(concreteIfaces.size(), irh);
                for (const auto& ik : concreteIfaces) {
                    irh = migFnvStr(ik, irh);
                }
                tm.instRepKeyHash = clampNormalHash(irKeyHash);
                tm.instRepHash = ((tm.migFlags & 2u) != 0u) ? 0xFFFFFFFFFFFFFFFFULL : clampNormalHash(irh);
                tm.instRepName = std::move(instKey);
            }
        }

        for (auto& lg : mod.globals) {
            lg.migTypeKey = typeFallbackKey(lg.type);
            lg.migLayoutHash = computeMigLayoutHash(computeMigLayoutHash, lg.type);
            lg.migUnproven = !mod.types.isValid(lg.type) || lg.migTypeKey.empty() || hasUnprovenKey(lg.migTypeKey);
        }

        for (auto& ls : mod.singletons) {
            ls.migPrimaryKey = typePrimaryKey(ls.type);
            std::string fb = typeFallbackKey(ls.type);
            if (fb != ls.migPrimaryKey) {
                ls.migFallbackKey = std::move(fb);
            }
        }

        std::unordered_map<uint32_t, const std::vector<HirWitnessSlot>*> lirWitnessSlots;
        std::unordered_map<uint32_t, const HirFunction*> lirToHirFn;
        for (size_t fi = 0; fi < hir.functions.size(); ++fi) {
            uint32_t lid = m_hirFuncToLirId[fi];
            if (lid < mod.functions.size()) {
                lirToHirFn.emplace(lid, &hir.functions[fi]);
                if (!hir.functions[fi].witnessSlots.empty()) {
                    lirWitnessSlots.emplace(lid, &hir.functions[fi].witnessSlots);
                }
            }
        }
        for (const auto& [hfnPtr, lid] : m_liftedHirToLirId) {
            if (hfnPtr != nullptr && lid < mod.functions.size()) {
                lirToHirFn.emplace(lid, hfnPtr);
                if (!hfnPtr->witnessSlots.empty()) {
                    lirWitnessSlots.emplace(lid, &hfnPtr->witnessSlots);
                }
            }
        }
        for (size_t li = 0; li < mod.functions.size(); ++li) {
            auto& fn = mod.functions[li];
            const HirFunction* hfn = nullptr;
            if (auto hfit = lirToHirFn.find(static_cast<uint32_t>(li)); hfit != lirToHirFn.end()) {
                hfn = hfit->second;
            }
            size_t sigStart = (fn.isClosureEntry && !fn.paramTypes.empty()) ? 1u : 0u;
            uint64_t ch = migFnvU64(fn.firstParamIsMutatingRef ? 1ULL : 0ULL);
            ch = migFnvU64(static_cast<uint64_t>(fn.paramTypes.size() - sigStart), ch);
            for (size_t pi = sigStart; pi < fn.paramTypes.size(); ++pi) {
                size_t logicalIdx = pi - sigStart;
                if (hfn != nullptr && logicalIdx < hfn->logicalParamKeys.size()) {
                    ch = migFnvStr(hfn->logicalParamKeys[logicalIdx], ch);
                } else {
                    ch = migFnvStr(typeFallbackKey(fn.paramTypes[pi]), ch);
                }
                ch = migFnvU64(computeMigLayoutHash(computeMigLayoutHash, fn.paramTypes[pi]), ch);
            }
            if (hfn != nullptr && !hfn->logicalReturnKey.empty()) {
                ch = migFnvStr(hfn->logicalReturnKey, ch);
            } else {
                ch = migFnvStr(typeFallbackKey(fn.returnType), ch);
            }
            ch = migFnvU64(computeMigLayoutHash(computeMigLayoutHash, fn.returnType), ch);
            if (hfn != nullptr && !hfn->logicalClosureTypeSigKey.empty()) {
                ch = migFnvStr(hfn->logicalClosureTypeSigKey, ch);
            } else if (!fn.closureTypeSig.empty()) {
                ch = migFnvStr(fn.closureTypeSig, ch);
            }
            if (auto wit = lirWitnessSlots.find(static_cast<uint32_t>(li)); wit != lirWitnessSlots.end()) {
                ch = migFnvU64(static_cast<uint64_t>(wit->second->size()), ch);
                for (const auto& ws : *wit->second) {
                    ch = migFnvU64(ws.physicalParamIndex, ch);
                    ch = migFnvU64(ws.logicalTypeParamIndex, ch);
                    ch = migFnvU64(ws.derivationRule, ch);
                }
            }
            fn.migCallSigHash = clampNormalHash(ch);

            uint64_t vh = migFnvU64(fn.paramTypes.size() > 0u ? static_cast<uint64_t>(fn.paramTypes.size() - 1u) : 0ULL);
            for (size_t pi = 1u; pi < fn.paramTypes.size(); ++pi) {
                if (hfn != nullptr && pi < hfn->logicalParamKeys.size()) {
                    vh = migFnvStr(hfn->logicalParamKeys[pi], vh);
                } else {
                    vh = migFnvStr(typeFallbackKey(fn.paramTypes[pi]), vh);
                }
                vh = migFnvU64(computeMigLayoutHash(computeMigLayoutHash, fn.paramTypes[pi]), vh);
            }
            if (hfn != nullptr && !hfn->logicalReturnKey.empty()) {
                vh = migFnvStr(hfn->logicalReturnKey, vh);
            } else {
                vh = migFnvStr(typeFallbackKey(fn.returnType), vh);
            }
            vh = migFnvU64(computeMigLayoutHash(computeMigLayoutHash, fn.returnType), vh);
            if (auto wit = lirWitnessSlots.find(static_cast<uint32_t>(li)); wit != lirWitnessSlots.end()) {
                vh = migFnvU64(static_cast<uint64_t>(wit->second->size()), vh);
                for (const auto& ws : *wit->second) {
                    vh = migFnvU64(ws.physicalParamIndex, vh);
                    vh = migFnvU64(ws.logicalTypeParamIndex, vh);
                    vh = migFnvU64(ws.derivationRule, vh);
                }
            }
            fn.migVSlotSigHash = clampNormalHash(vh);
            if (hasUnprovenKey(fn.migPrimaryKey) || hasUnprovenKey(fn.migFallbackKey) || hasUnprovenKey(fn.closureTypeSig)) {
                fn.migUnproven = true;
            }
            if (hfn != nullptr) {
                for (const auto& pk : hfn->logicalParamKeys) {
                    if (hasUnprovenKey(pk)) {
                        fn.migUnproven = true;
                        break;
                    }
                }
                if (hasUnprovenKey(hfn->logicalReturnKey) || hasUnprovenKey(hfn->logicalClosureTypeSigKey) || hasUnprovenCapture(hfn->captureIdentities)) {
                    fn.migUnproven = true;
                }
                if (hfn->hasUnprovenBodyRelation) {
                    fn.migUnprovenBody = true;
                    if (hfn->bodyRequirementHash == UINT64_MAX) {
                        fn.migSelfBodyHash = 0;
                    } else if (fn.migSelfBodyHash && hfn->bodyRequirementHash) {
                        fn.migSelfBodyHash = migFnvU64(hfn->bodyRequirementHash, fn.migSelfBodyHash);
                    }
                }
            }

            if (mod.types.isValid(fn.migClosureEnvType)) {
                fn.migClosureEnvLayoutHash = computeMigLayoutHash(computeMigLayoutHash, fn.migClosureEnvType);
            } else {
                fn.migClosureEnvLayoutHash = 0ULL;
            }
        }
    }

    m_curHirFunc = nullptr;
    m_fn = nullptr;
    m_mod = nullptr;
    m_hir = nullptr;
    return mod;
}

std::string dumpLir(const LirModule& mod) {
    std::ostringstream out;
    out << "module " << mod.moduleName << "\n";
    for (const auto& g : mod.globals) {
        out << "global #" << g.id << " " << g.name << ": " << mod.types.nameOf(g.type) << "\n";
    }
    for (const auto& fn : mod.functions) {
        out << "fn #" << fn.id << " " << fn.name << "(";
        for (size_t i = 0; i < fn.paramTypes.size(); ++i) {
            if (i > 0) {
                out << ", ";
            }
            out << mod.types.nameOf(fn.paramTypes[i]);
        }
        out << "): " << mod.types.nameOf(fn.returnType) << "\n";
        for (const auto& bb : fn.blocks) {
            out << "  " << bb.label << ":\n";
            for (const auto& inst : bb.insts) {
                out << "    ";
                if (inst.dst != INVALID_LIR_ID) {
                    out << "%" << inst.dst << " = ";
                }
                out << opName(inst.op);
                if (inst.type != INVALID_TYPE_ID) {
                    out << "." << mod.types.nameOf(inst.type);
                }
                switch (inst.op) {
                case LirOp::ConstInt:
                    out << " " << inst.immU64;
                    break;
                case LirOp::ConstFloat:
                    out << " " << inst.immF64;
                    break;
                case LirOp::ConstBool:
                    out << " " << (inst.immBool ? "true" : "false");
                    break;
                case LirOp::ConstChar:
                    out << " '" << inst.immChar << "'";
                    break;
                case LirOp::ConstString:
                    out << " \"" << inst.immStr << "\"";
                    break;
                case LirOp::ZeroInit:
                    break;
                case LirOp::Copy:
                case LirOp::Neg:
                case LirOp::Not:
                case LirOp::Inv:
                case LirOp::NumCast:
                case LirOp::CharFromInt:
                case LirOp::CharCode:
                case LirOp::FloatToBits:
                case LirOp::FloatFromBits:
                case LirOp::StrLen:
                case LirOp::StrHash:
                case LirOp::StrTrimIndent:
                case LirOp::Panic:
                case LirOp::FmtScalar:
                case LirOp::HashScalar:
                    out << " %" << inst.lhs;
                    break;
                case LirOp::LoadGlobal:
                case LirOp::GlobalBeginInit:
                case LirOp::GlobalFinishInit:
                case LirOp::GlobalIsReady:
                    out << " @" << inst.targetId;
                    break;
                case LirOp::StoreGlobal:
                    out << " @" << inst.targetId << ", %" << inst.lhs;
                    break;
                case LirOp::FieldGet:
                case LirOp::ClassFieldGet:
                    out << " %" << inst.lhs << "." << inst.targetId;
                    break;
                case LirOp::FieldSet:
                case LirOp::ClassFieldSet:
                    out << " %" << inst.lhs << "." << inst.targetId << ", %" << inst.rhs;
                    break;
                case LirOp::GetSingleton:
                    out << " singleton#" << inst.targetId;
                    break;
                case LirOp::VCall:
                    out << " slot#" << inst.immU64 << "(";
                    for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                        if (ai > 0) {
                            out << ", ";
                        }
                        out << "%" << inst.args[ai];
                    }
                    out << ")";
                    break;
                case LirOp::BoundsCheck:
                    out << " %" << inst.lhs << ", " << inst.immU64;
                    break;
                case LirOp::ArraySet:
                    out << " %" << inst.lhs << "[%" << inst.rhs << "], %" << (inst.args.empty() ? 0 : inst.args[0]);
                    break;
                case LirOp::Call:
                    out << " fn#" << inst.targetId << "(";
                    for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                        if (ai > 0) {
                            out << ", ";
                        }
                        out << "%" << inst.args[ai];
                    }
                    out << ")";
                    break;
                case LirOp::CallImport:
                    out << " import#" << inst.targetId << "(";
                    for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                        if (ai > 0) {
                            out << ", ";
                        }
                        out << "%" << inst.args[ai];
                    }
                    out << ")";
                    break;
                case LirOp::ClosureNew:
                    out << " fn#" << inst.targetId << ", env=%" << inst.lhs;
                    break;
                case LirOp::CallClosure:
                    out << " %" << inst.lhs << "(";
                    for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                        if (ai > 0) {
                            out << ", ";
                        }
                        out << "%" << inst.args[ai];
                    }
                    out << ")";
                    break;
                default:
                    out << " %" << inst.lhs << ", %" << inst.rhs;
                    break;
                }
                out << "\n";
            }
            out << "    ";
            switch (bb.term.kind) {
            case LirTerm::Kind::Jump:
                out << "jmp " << fn.blocks[bb.term.targetTrue].label;
                break;
            case LirTerm::Kind::Branch:
                out << "br %" << bb.term.valueLocal << ", " << fn.blocks[bb.term.targetTrue].label << ", " << fn.blocks[bb.term.targetFalse].label;
                break;
            case LirTerm::Kind::Return:
                out << "ret";
                if (bb.term.hasReturnValue) {
                    out << " %" << bb.term.valueLocal;
                }
                break;
            case LirTerm::Kind::Unreachable:
                out << "unreachable";
                break;
            }
            out << "\n";
        }
    }
    return out.str();
}

} // namespace yk
