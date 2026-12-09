#include "frontend/typechecker.hpp"

#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "yk_prelude_embed.hpp"

#include <cmath>
#include <cstring>
#include <limits>

namespace yk {

TypeChecker::TypeChecker(std::string moduleName, std::string sourceFile, DiagnosticEngine& diag) : m_moduleName(std::move(moduleName)), m_sourceFile(std::move(sourceFile)), m_currentFile(m_sourceFile), m_diag(diag) {}

void TypeChecker::diagError(const std::string& file, const SourceLoc& loc, std::string msg) {
    m_diag.error(file.empty() ? m_sourceFile : file, loc, std::move(msg));
}

uint32_t TypeChecker::nextLoopId() {
    return m_nextLoopId++;
}

uint32_t TypeChecker::allocLocalId() {
    if (!m_state.activeLocalFuncs.empty()) {
        return m_localFuncs[m_state.activeLocalFuncs.back().localFuncId]->nextLocalId++;
    }
    return m_state.nextLocalId++;
}

void TypeChecker::pushScope() {
    m_state.scopes.emplace_back();
    m_state.localFuncScopes.emplace_back();
}

void TypeChecker::popScope() {
    if (!m_state.scopes.empty()) {
        m_state.scopes.pop_back();
    }
    if (!m_state.localFuncScopes.empty()) {
        m_state.localFuncScopes.pop_back();
    }
}

bool TypeChecker::declareLocal(const std::string& name, LocalBinding binding, const SourceLoc& loc) {
    if (m_state.scopes.empty() || name == "<invalid>") {
        return false;
    }
    auto& top = m_state.scopes.back();
    if (top.find(name) != top.end()) {
        diagError(m_currentFile, loc, "redeclaration of local variable '" + name + "' in the same scope");
        return false;
    }
    top.emplace(name, binding);
    return true;
}

const TypeChecker::LocalBinding* TypeChecker::lookupLocal(const std::string& name, bool* outCrossedLocalFunc, uint32_t* outCapturedId) {
    if (outCrossedLocalFunc != nullptr) {
        *outCrossedLocalFunc = false;
    }
    if (outCapturedId != nullptr) {
        *outCapturedId = INVALID_LIR_ID;
    }

    for (size_t idx = m_state.scopes.size(); idx > 0; --idx) {
        size_t scopeIdx = idx - 1;
        auto found = m_state.scopes[scopeIdx].find(name);
        if (found == m_state.scopes[scopeIdx].end()) {
            continue;
        }
        const LocalBinding& binding = found->second;
        if (m_state.activeLocalFuncs.empty()) {
            return &binding;
        }
        size_t innermostBarrier = m_state.activeLocalFuncs.back().barrierScopeDepth;
        if (scopeIdx >= innermostBarrier) {
            return &binding;
        }

        // 跨越了至少一层局部函数边界
        if (outCrossedLocalFunc != nullptr) {
            *outCrossedLocalFunc = true;
        }
        if (!binding.isVal && !binding.isParam) {
            return &binding;
        }

        uint32_t curVarId = binding.id;
        bool curIsParam = binding.isParam;
        uint64_t originKey = (static_cast<uint64_t>(scopeIdx) << 32u) | static_cast<uint64_t>(binding.id);

        for (size_t k = 0; k < m_state.activeLocalFuncs.size(); ++k) {
            const auto& ctx = m_state.activeLocalFuncs[k];
            if (ctx.barrierScopeDepth <= scopeIdx) {
                continue;
            }
            auto& lf = m_localFuncs[ctx.localFuncId];
            auto capIt = lf->outerKeyToCaptureId.find(originKey);
            if (capIt != lf->outerKeyToCaptureId.end()) {
                curVarId = capIt->second;
                curIsParam = true;
                continue;
            }
            uint32_t capParamId = lf->nextLocalId++;
            uint32_t capParamIdx = static_cast<uint32_t>(lf->paramTypes.size() + lf->captures.size());
            HirCapture cap;
            cap.outerVarId = curVarId;
            cap.outerIsParam = curIsParam;
            cap.type = binding.type;
            cap.innerParamIndex = capParamIdx;
            lf->captures.push_back(cap);
            lf->outerKeyToCaptureId.emplace(originKey, capParamId);
            if (lf->hirFunc != nullptr) {
                lf->hirFunc->captures.push_back(cap);
                lf->hirFunc->localCount = lf->nextLocalId;
                HirParam hp;
                hp.id = capParamId;
                hp.name = "__cap_" + name;
                hp.type = binding.type;
                lf->hirFunc->params.push_back(std::move(hp));
            }
            curVarId = capParamId;
            curIsParam = true;
        }
        if (outCapturedId != nullptr) {
            *outCapturedId = curVarId;
        }
        return &binding;
    }
    return nullptr;
}

const std::vector<uint32_t>* TypeChecker::lookupLocalFuncOverloads(const std::string& name) const {
    for (size_t idx = m_state.localFuncScopes.size(); idx > 0; --idx) {
        auto it = m_state.localFuncScopes[idx - 1].find(name);
        if (it != m_state.localFuncScopes[idx - 1].end()) {
            return &it->second;
        }
    }
    return nullptr;
}

const TypeChecker::LocalFuncInfo* TypeChecker::lookupLocalFunc(const std::string& name) const {
    const auto* ov = lookupLocalFuncOverloads(name);
    if (ov == nullptr || ov->empty()) {
        return nullptr;
    }
    return m_localFuncs[ov->front()].get();
}

const TypeChecker::GlobalInfo* TypeChecker::lookupGlobal(const std::string& name) const {
    auto it = m_globals.find(name);
    if (it == m_globals.end()) {
        return nullptr;
    }
    return &it->second;
}

uint32_t TypeChecker::parseAlignAnnotation(const std::vector<AstAnnotation>& anns, const std::string& file) {
    uint32_t alignVal = 0;
    for (const auto& ann : anns) {
        if (ann.name != "Align") {
            continue;
        }
        if (ann.args.size() != 1 || !ann.args[0].name.empty() || !ann.args[0].value) {
            diagError(file, ann.loc, "@Align expects exactly 1 integer argument");
            continue;
        }
        ConstVal cv;
        if (!evalConstExpr(*ann.args[0].value, m_types.intType(), cv, file) || cv.kind != ConstVal::Kind::Int) {
            diagError(file, ann.loc, "@Align argument must be a compile-time integer constant");
            continue;
        }
        int64_t n = static_cast<int64_t>(cv.intBits);
        if (n <= 0 || (n & (n - 1)) != 0 || n > 4096) {
            diagError(file, ann.loc, "@Align alignment must be a positive power of 2 (<= 4096)");
            continue;
        }
        alignVal = static_cast<uint32_t>(n);
    }
    return alignVal;
}

bool TypeChecker::evalConstExpr(const AstExpr& expr, TypeId expectedType, ConstVal& out, const std::string& file) {
    switch (expr.kind) {
    case AstExpr::Kind::IntLit: {
        uint64_t bits = 0;
        std::string err;
        TypeId target = m_types.isInteger(expectedType) ? expectedType : INVALID_TYPE_ID;
        if (target == INVALID_TYPE_ID) {
            if (expr.intSuffix == IntSuffix::Long) {
                target = m_types.longType();
            } else if (expr.intSuffix == IntSuffix::UnsignedLong) {
                target = m_types.ulongType();
            } else if (expr.intSuffix == IntSuffix::Unsigned) {
                target = (expr.intMagnitude <= 4294967295ULL) ? m_types.uintType() : m_types.ulongType();
            } else if (!expr.hasNegSign) {
                target = (expr.intMagnitude <= 2147483647ULL) ? m_types.intType() : m_types.longType();
            } else {
                target = (expr.intMagnitude <= 2147483648ULL) ? m_types.intType() : m_types.longType();
            }
        }
        if (!checkLiteralFitsType(expr, target, bits, err)) {
            return false;
        }
        out.kind = ConstVal::Kind::Int;
        out.type = target;
        out.intBits = bits;
        return true;
    }
    case AstExpr::Kind::FloatLit: {
        if (expr.floatOverflow) {
            return false;
        }
        TypeId target = expr.isFloat32 ? m_types.floatType() : m_types.doubleType();
        if (m_types.isValid(expectedType) && expectedType != target) {
            return false;
        }
        out.kind = ConstVal::Kind::Float;
        out.type = target;
        out.floatVal = expr.floatValue;
        return true;
    }
    case AstExpr::Kind::BoolLit:
        out.kind = ConstVal::Kind::Bool;
        out.type = m_types.booleanType();
        out.boolVal = expr.boolValue;
        return true;
    case AstExpr::Kind::CharLit:
        out.kind = ConstVal::Kind::Char;
        out.type = m_types.charType();
        out.charVal = expr.charValue;
        return true;
    case AstExpr::Kind::StringLit:
        out.kind = ConstVal::Kind::String;
        out.type = m_types.stringType();
        out.strVal = expr.stringValue;
        return true;
    case AstExpr::Kind::Ident: {
        auto it = m_constVals.find(expr.name);
        if (it != m_constVals.end()) {
            out = it->second;
            return true;
        }
        return false;
    }
    case AstExpr::Kind::MemberAccess:
        if (expr.object && expr.object->kind == AstExpr::Kind::Ident) {
            if (lookupBoundaryConstant(expr.object->name, expr.name, out)) {
                return true;
            }
        }
        return false;
    case AstExpr::Kind::Unary: {
        ConstVal inner;
        if (!evalConstExpr(*expr.operand, expectedType, inner, file)) {
            return false;
        }
        if (expr.unaryOp == UnaryOp::Not && inner.kind == ConstVal::Kind::Bool) {
            out = inner;
            out.boolVal = !inner.boolVal;
            return true;
        }
        if (expr.unaryOp == UnaryOp::Plus && (inner.kind == ConstVal::Kind::Int || inner.kind == ConstVal::Kind::Float)) {
            if (inner.kind == ConstVal::Kind::Int && m_types.isUnsignedInt(inner.type)) {
                return false;
            }
            out = inner;
            return true;
        }
        if (expr.unaryOp == UnaryOp::Minus) {
            if (inner.kind == ConstVal::Kind::Float) {
                out = inner;
                out.floatVal = -inner.floatVal;
                return true;
            }
            if (inner.kind == ConstVal::Kind::Int && m_types.isSignedInt(inner.type)) {
                out = inner;
                uint32_t w = m_types.intBitWidth(inner.type);
                uint64_t mask = (w == 64u) ? UINT64_MAX : ((1ULL << w) - 1ULL);
                out.intBits = (0ULL - inner.intBits) & mask;
                return true;
            }
        }
        return false;
    }
    case AstExpr::Kind::Binary: {
        ConstVal lv;
        ConstVal rv;
        if (!evalConstExpr(*expr.lhs, expectedType, lv, file) || !evalConstExpr(*expr.rhs, lv.type, rv, file)) {
            return false;
        }
        if (lv.kind == ConstVal::Kind::String && rv.kind == ConstVal::Kind::String && expr.binaryOp == BinaryOp::Add) {
            out.kind = ConstVal::Kind::String;
            out.type = m_types.stringType();
            out.strVal = lv.strVal + rv.strVal;
            return true;
        }
        if (lv.kind == ConstVal::Kind::Int && rv.kind == ConstVal::Kind::Int && lv.type == rv.type) {
            uint32_t w = m_types.intBitWidth(lv.type);
            uint64_t mask = (w == 64u) ? UINT64_MAX : ((1ULL << w) - 1ULL);
            out.kind = ConstVal::Kind::Int;
            out.type = lv.type;
            if (expr.binaryOp == BinaryOp::Add) {
                out.intBits = (lv.intBits + rv.intBits) & mask;
                return true;
            }
            if (expr.binaryOp == BinaryOp::Sub) {
                out.intBits = (lv.intBits - rv.intBits) & mask;
                return true;
            }
            if (expr.binaryOp == BinaryOp::Mul) {
                out.intBits = (lv.intBits * rv.intBits) & mask;
                return true;
            }
            if (expr.binaryOp == BinaryOp::Div || expr.binaryOp == BinaryOp::Rem) {
                if ((rv.intBits & mask) == 0) {
                    return false;
                }
                if (m_types.isSignedInt(lv.type)) {
                    auto signExt = [&](uint64_t raw) -> int64_t {
                        if (w == 8u) {
                            return static_cast<int8_t>(raw);
                        }
                        if (w == 16u) {
                            return static_cast<int16_t>(raw);
                        }
                        if (w == 32u) {
                            return static_cast<int32_t>(raw);
                        }
                        return static_cast<int64_t>(raw);
                    };
                    int64_t a = signExt(lv.intBits);
                    int64_t b = signExt(rv.intBits);
                    int64_t minV = (w == 8u) ? -128LL : ((w == 16u) ? -32768LL : ((w == 32u) ? INT32_MIN : INT64_MIN));
                    if (a == minV && b == -1) {
                        out.intBits = (expr.binaryOp == BinaryOp::Div) ? (static_cast<uint64_t>(minV) & mask) : 0ULL;
                    } else {
                        int64_t r = (expr.binaryOp == BinaryOp::Div) ? (a / b) : (a % b);
                        out.intBits = static_cast<uint64_t>(r) & mask;
                    }
                } else {
                    uint64_t a = lv.intBits & mask;
                    uint64_t b = rv.intBits & mask;
                    out.intBits = ((expr.binaryOp == BinaryOp::Div) ? (a / b) : (a % b)) & mask;
                }
                return true;
            }
        }
        return false;
    }
    default:
        return false;
    }
}

TypeId TypeChecker::resolveTypeName(const AstTypeName& tn, const std::string& file) {
    if (tn.name == "InlineArray") {
        if (tn.typeArgs.size() != 1 || !tn.arrayLenExpr) {
            diagError(file, tn.loc, "InlineArray expects 1 element type and 1 integer length: InlineArray<T, N>");
            return m_types.invalidType();
        }
        TypeId elemType = resolveTypeName(tn.typeArgs[0], file);
        if (!m_types.isValid(elemType)) {
            return m_types.invalidType();
        }
        if (elemType == m_types.unitType() || elemType == m_types.nothingType()) {
            diagError(file, tn.loc, "InlineArray element type cannot be '" + m_types.nameOf(elemType) + "'");
            return m_types.invalidType();
        }
        ConstVal lenVal;
        if (!evalConstExpr(*tn.arrayLenExpr, m_types.intType(), lenVal, file) || lenVal.kind != ConstVal::Kind::Int) {
            diagError(file, tn.loc, "InlineArray length N must be a compile-time Int constant");
            return m_types.invalidType();
        }
        int32_t n = static_cast<int32_t>(static_cast<uint32_t>(lenVal.intBits));
        if (n < 1) {
            diagError(file, tn.loc, "InlineArray length N must be >= 1");
            return m_types.invalidType();
        }
        return m_types.internArray(elemType, static_cast<uint32_t>(n));
    }

    if (!tn.typeArgs.empty()) {
        diagError(file, tn.loc, "generic type arguments on '" + tn.name + "' are not supported in M1");
        return m_types.invalidType();
    }

    TypeId builtin = m_types.lookupBuiltin(tn.name);
    if (builtin != INVALID_TYPE_ID) {
        return builtin;
    }
    auto stIt = m_structByName.find(tn.name);
    if (stIt != m_structByName.end()) {
        return stIt->second;
    }
    if (tn.name != "<invalid>") {
        diagError(file, tn.loc, "unknown type '" + tn.name + "'");
    }
    return m_types.invalidType();
}

bool TypeChecker::lookupBoundaryConstant(const std::string& typeName, const std::string& memberName, ConstVal& outVal) const {
    TypeId tid = m_types.lookupBuiltin(typeName);
    if (tid == INVALID_TYPE_ID) {
        return false;
    }
    TypeKind k = m_types.get(tid).kind;
    auto setInt = [&](uint64_t bits) {
        outVal.kind = ConstVal::Kind::Int;
        outVal.type = tid;
        outVal.intBits = bits;
        return true;
    };
    auto setF32Bits = [&](uint32_t bits) {
        float fv = 0.0f;
        std::memcpy(&fv, &bits, sizeof(fv));
        outVal.kind = ConstVal::Kind::Float;
        outVal.type = tid;
        outVal.floatVal = static_cast<double>(fv);
        return true;
    };
    auto setF64Bits = [&](uint64_t bits) {
        double dv = 0.0;
        std::memcpy(&dv, &bits, sizeof(dv));
        outVal.kind = ConstVal::Kind::Float;
        outVal.type = tid;
        outVal.floatVal = dv;
        return true;
    };

    switch (k) {
    case TypeKind::I8:
        if (memberName == "MIN_VALUE") {
            return setInt(static_cast<uint64_t>(static_cast<uint8_t>(-128)));
        }
        if (memberName == "MAX_VALUE") {
            return setInt(127ULL);
        }
        break;
    case TypeKind::I16:
        if (memberName == "MIN_VALUE") {
            return setInt(static_cast<uint64_t>(static_cast<uint16_t>(-32768)));
        }
        if (memberName == "MAX_VALUE") {
            return setInt(32767ULL);
        }
        break;
    case TypeKind::I32:
        if (memberName == "MIN_VALUE") {
            return setInt(static_cast<uint64_t>(static_cast<uint32_t>(INT32_MIN)));
        }
        if (memberName == "MAX_VALUE") {
            return setInt(static_cast<uint64_t>(static_cast<uint32_t>(INT32_MAX)));
        }
        break;
    case TypeKind::I64:
    case TypeKind::NInt:
        if (memberName == "MIN_VALUE") {
            return setInt(static_cast<uint64_t>(INT64_MIN));
        }
        if (memberName == "MAX_VALUE") {
            return setInt(static_cast<uint64_t>(INT64_MAX));
        }
        break;
    case TypeKind::U8:
        if (memberName == "MIN_VALUE") {
            return setInt(0ULL);
        }
        if (memberName == "MAX_VALUE") {
            return setInt(255ULL);
        }
        break;
    case TypeKind::U16:
        if (memberName == "MIN_VALUE") {
            return setInt(0ULL);
        }
        if (memberName == "MAX_VALUE") {
            return setInt(65535ULL);
        }
        break;
    case TypeKind::U32:
        if (memberName == "MIN_VALUE") {
            return setInt(0ULL);
        }
        if (memberName == "MAX_VALUE") {
            return setInt(UINT32_MAX);
        }
        break;
    case TypeKind::U64:
    case TypeKind::NUInt:
        if (memberName == "MIN_VALUE") {
            return setInt(0ULL);
        }
        if (memberName == "MAX_VALUE") {
            return setInt(UINT64_MAX);
        }
        break;
    case TypeKind::F32:
        if (memberName == "MIN_VALUE") {
            return setF32Bits(0x00000001u);
        }
        if (memberName == "MAX_VALUE") {
            return setF32Bits(0x7F7FFFFFu);
        }
        if (memberName == "NaN") {
            return setF32Bits(0x7FC00000u);
        }
        if (memberName == "POSITIVE_INFINITY") {
            return setF32Bits(0x7F800000u);
        }
        if (memberName == "NEGATIVE_INFINITY") {
            return setF32Bits(0xFF800000u);
        }
        break;
    case TypeKind::F64:
        if (memberName == "MIN_VALUE") {
            return setF64Bits(0x0000000000000001ULL);
        }
        if (memberName == "MAX_VALUE") {
            return setF64Bits(0x7FEFFFFFFFFFFFFFULL);
        }
        if (memberName == "NaN") {
            return setF64Bits(0x7FF8000000000000ULL);
        }
        if (memberName == "POSITIVE_INFINITY") {
            return setF64Bits(0x7FF0000000000000ULL);
        }
        if (memberName == "NEGATIVE_INFINITY") {
            return setF64Bits(0xFFF0000000000000ULL);
        }
        break;
    default:
        break;
    }
    return false;
}

bool TypeChecker::checkLiteralFitsType(const AstExpr& litExpr, TypeId targetType, uint64_t& outBits, std::string& outErr) {
    if (litExpr.kind == AstExpr::Kind::BoolLit) {
        if (targetType == m_types.booleanType()) {
            outBits = litExpr.boolValue ? 1ULL : 0ULL;
            return true;
        }
        return false;
    }
    if (litExpr.kind == AstExpr::Kind::CharLit) {
        if (targetType == m_types.charType()) {
            outBits = litExpr.charValue;
            return true;
        }
        return false;
    }
    if (litExpr.kind == AstExpr::Kind::FloatLit) {
        if (litExpr.floatOverflow) {
            outErr = "floating-point literal out of range";
            return false;
        }
        if (litExpr.isFloat32 && targetType == m_types.floatType()) {
            return true;
        }
        if (!litExpr.isFloat32 && targetType == m_types.doubleType()) {
            return true;
        }
        return false;
    }
    if (litExpr.kind != AstExpr::Kind::IntLit) {
        return false;
    }
    if (litExpr.intOverflow) {
        outErr = "integer literal out of range";
        return false;
    }

    TypeKind tk = m_types.get(targetType).kind;
    bool isSignedTarget = m_types.isSignedInt(targetType);
    bool isUnsignedTarget = m_types.isUnsignedInt(targetType);
    if (!isSignedTarget && !isUnsignedTarget) {
        return false;
    }

    if (litExpr.intSuffix == IntSuffix::Long && tk != TypeKind::I64) {
        outErr = "Long literal cannot be assigned to '" + m_types.nameOf(targetType) + "'";
        return false;
    }
    if (litExpr.intSuffix == IntSuffix::UnsignedLong && tk != TypeKind::U64) {
        outErr = "ULong literal cannot be assigned to '" + m_types.nameOf(targetType) + "'";
        return false;
    }
    if (litExpr.intSuffix == IntSuffix::Unsigned && !isUnsignedTarget) {
        outErr = "unsigned literal cannot be assigned to signed type '" + m_types.nameOf(targetType) + "'";
        return false;
    }
    if (litExpr.intSuffix == IntSuffix::None && isUnsignedTarget) {
        outErr = "unsuffixed integer literal cannot be assigned to unsigned type '" + m_types.nameOf(targetType) + "' (use 'u' suffix)";
        return false;
    }
    if (litExpr.hasNegSign && isUnsignedTarget) {
        outErr = "negative literal cannot be unsigned";
        return false;
    }

    uint32_t width = m_types.intBitWidth(targetType);
    uint64_t mask = (width == 64u) ? UINT64_MAX : ((1ULL << width) - 1ULL);
    if (isUnsignedTarget) {
        if (litExpr.intMagnitude > mask) {
            outErr = "integer literal out of range for '" + m_types.nameOf(targetType) + "'";
            return false;
        }
        outBits = litExpr.intMagnitude & mask;
        return true;
    }

    uint64_t maxPos = (width == 64u) ? static_cast<uint64_t>(INT64_MAX) : ((1ULL << (width - 1u)) - 1ULL);
    uint64_t maxNegAbs = (width == 64u) ? (static_cast<uint64_t>(INT64_MAX) + 1ULL) : (1ULL << (width - 1u));
    if (litExpr.hasNegSign) {
        if (litExpr.intMagnitude > maxNegAbs) {
            outErr = "integer literal out of range for '" + m_types.nameOf(targetType) + "'";
            return false;
        }
        outBits = (0ULL - litExpr.intMagnitude) & mask;
        return true;
    }
    if (litExpr.intMagnitude > maxPos) {
        outErr = "integer literal out of range for '" + m_types.nameOf(targetType) + "'";
        return false;
    }
    outBits = litExpr.intMagnitude & mask;
    return true;
}

int TypeChecker::scoreLiteralSpecificity(const AstExpr& expr, TypeId candidateParamType) const {
    if (expr.kind == AstExpr::Kind::IntLit) {
        if (expr.intSuffix == IntSuffix::None) {
            TypeKind k = m_types.get(candidateParamType).kind;
            if (k == TypeKind::I32) {
                return 8;
            }
            if (k == TypeKind::I64) {
                return 6;
            }
            if (k == TypeKind::I8 || k == TypeKind::I16 || k == TypeKind::NInt) {
                return 4;
            }
            return 0;
        }
        if (expr.intSuffix == IntSuffix::Unsigned) {
            TypeKind k = m_types.get(candidateParamType).kind;
            if (k == TypeKind::U32) {
                return 8;
            }
            if (k == TypeKind::U64) {
                return 6;
            }
            if (k == TypeKind::U8 || k == TypeKind::U16 || k == TypeKind::NUInt) {
                return 4;
            }
            return 0;
        }
        return 10;
    }
    return 10;
}

bool TypeChecker::dfsStructCycle(TypeId cur, std::unordered_map<TypeId, int>& state, const std::string& file, const SourceLoc& loc) {
    state[cur] = 1;
    const TypeInfo& info = m_types.get(cur);
    for (const auto& f : info.fields) {
        TypeId ft = f.type;
        while (m_types.get(ft).kind == TypeKind::InlineArray) {
            ft = m_types.get(ft).elemType;
        }
        if (m_types.get(ft).kind == TypeKind::Struct) {
            int st = state[ft];
            if (st == 1) {
                diagError(file, loc, "recursive value type '" + info.name + "' is not allowed");
                return false;
            }
            if (st == 0 && !dfsStructCycle(ft, state, file, loc)) {
                return false;
            }
        }
    }
    state[cur] = 2;
    return true;
}

bool TypeChecker::checkNoStructCycles() {
    std::unordered_map<TypeId, int> state;
    bool ok = true;
    for (TypeId sid : m_structOrder) {
        if (state[sid] == 0) {
            const auto& meta = m_structs[sid];
            const auto& stAst = *m_allStructs[meta.astIndex];
            if (!dfsStructCycle(sid, state, m_structFiles[meta.astIndex], stAst.loc)) {
                ok = false;
            }
        }
    }
    return ok;
}

void TypeChecker::collectAndCheckStructs(HirModule& mod) {
    // 第一步：为全部 struct 预留 TypeId
    for (size_t i = 0; i < m_allStructs.size(); ++i) {
        const auto& st = *m_allStructs[i];
        const std::string& file = m_structFiles[i];
        if (st.name == "<invalid>") {
            continue;
        }
        if (m_types.lookupBuiltin(st.name) != INVALID_TYPE_ID || m_structByName.find(st.name) != m_structByName.end()) {
            diagError(file, st.loc, "redeclaration of type '" + st.name + "'");
            continue;
        }
        uint32_t explicitAlign = parseAlignAnnotation(st.annotations, file);
        TypeId sid = m_types.reserveStruct(st.name, st.isData, explicitAlign);
        m_structByName.emplace(st.name, sid);
        m_structOrder.push_back(sid);
        StructMeta meta;
        meta.typeId = sid;
        meta.astIndex = i;
        meta.visibility = st.visibility;
        meta.isData = st.isData;
        meta.hasPrimaryCtor = st.hasPrimaryCtor;
        m_structs.emplace(sid, std::move(meta));
    }

    // 第二步：收集顶层变量与 const val
    for (size_t i = 0; i < m_allGlobals.size(); ++i) {
        const auto& g = *m_allGlobals[i];
        const std::string& file = m_globalFiles[i];
        GlobalInfo info;
        info.id = static_cast<uint32_t>(mod.globals.size());
        info.isVal = g.isVal;
        info.isConst = g.isConst;
        info.visibility = g.visibility;
        info.loc = g.loc;
        info.type = g.hasTypeAnnot ? resolveTypeName(g.typeAnnot, file) : m_types.invalidType();
        if (g.name != "<invalid>" && m_globals.find(g.name) != m_globals.end()) {
            diagError(file, g.loc, "redeclaration of top-level variable '" + g.name + "'");
        } else if (g.name != "<invalid>") {
            m_globals.emplace(g.name, info);
        }
        if (g.isConst && g.initExpr) {
            ConstVal cv;
            if (evalConstExpr(*g.initExpr, info.type, cv, file)) {
                if (m_types.isValid(info.type) && cv.type != info.type) {
                    diagError(file, g.loc, "type mismatch in 'const val': expected '" + m_types.nameOf(info.type) + "', got '" + m_types.nameOf(cv.type) + "'");
                } else {
                    info.type = cv.type;
                    if (g.name != "<invalid>") {
                        m_constVals[g.name] = cv;
                        m_globals[g.name].type = cv.type;
                    }
                }
            } else {
                diagError(file, g.loc, "'const val' initializer must be a compile-time constant expression");
            }
        }
        HirGlobalVar hg;
        hg.id = info.id;
        hg.loc = g.loc;
        hg.isVal = g.isVal;
        hg.isConst = g.isConst;
        hg.name = g.name;
        hg.type = info.type;
        mod.globals.push_back(std::move(hg));
    }

    // 第三步：收集 struct 字段与初步布局
    for (TypeId sid : m_structOrder) {
        auto& meta = m_structs[sid];
        const auto& st = *m_allStructs[meta.astIndex];
        const std::string& file = m_structFiles[meta.astIndex];
        std::vector<StructFieldInfo> fields;
        std::unordered_map<std::string, uint32_t> seenNames;

        if (st.isData) {
            if (!st.hasPrimaryCtor || st.primaryParams.empty()) {
                diagError(file, st.loc, "'data struct' must have at least one primary constructor parameter");
            }
            for (const auto& pp : st.primaryParams) {
                if (!pp.hasValVar) {
                    diagError(file, pp.loc, "primary constructor parameters of 'data struct' must be marked 'val' or 'var'");
                }
            }
        }

        meta.primaryParamCount = st.primaryParams.size();
        for (const auto& pp : st.primaryParams) {
            TypeId pt = resolveTypeName(pp.type, file);
            if (pp.hasValVar) {
                if (seenNames.find(pp.name) != seenNames.end()) {
                    diagError(file, pp.loc, "duplicate field '" + pp.name + "' in struct '" + st.name + "'");
                } else {
                    uint32_t fidx = static_cast<uint32_t>(fields.size());
                    seenNames.emplace(pp.name, fidx);
                    meta.fieldIndexByName.emplace(pp.name, fidx);
                    uint32_t fAlign = parseAlignAnnotation(pp.annotations, file);
                    fields.push_back(StructFieldInfo{pp.name, pt, 0u, fAlign, pp.isVal, true});
                    meta.primaryParamIsField.push_back(true);
                }
            } else {
                meta.primaryParamIsField.push_back(false);
            }
        }

        for (const auto& bf : st.bodyFields) {
            TypeId ft = bf.hasTypeAnnot ? resolveTypeName(bf.typeAnnot, file) : m_types.invalidType();
            if (!bf.hasTypeAnnot && bf.initExpr) {
                ConstVal cv;
                if (evalConstExpr(*bf.initExpr, INVALID_TYPE_ID, cv, file)) {
                    ft = cv.type;
                }
            }
            if (seenNames.find(bf.name) != seenNames.end()) {
                diagError(file, bf.loc, "duplicate field '" + bf.name + "' in struct '" + st.name + "'");
            } else {
                uint32_t fidx = static_cast<uint32_t>(fields.size());
                seenNames.emplace(bf.name, fidx);
                meta.fieldIndexByName.emplace(bf.name, fidx);
                uint32_t fAlign = parseAlignAnnotation(bf.annotations, file);
                fields.push_back(StructFieldInfo{bf.name, ft, 0u, fAlign, bf.isVal, false});
            }
        }
        m_types.finalizeStructLayout(sid, std::move(fields));
    }

    // 推断未写类型的体字段
    for (TypeId sid : m_structOrder) {
        auto& meta = m_structs[sid];
        const auto& st = *m_allStructs[meta.astIndex];
        const std::string& file = m_structFiles[meta.astIndex];
        std::vector<StructFieldInfo> updated = m_types.get(sid).fields;
        bool changed = false;
        for (const auto& bf : st.bodyFields) {
            auto it = meta.fieldIndexByName.find(bf.name);
            if (it == meta.fieldIndexByName.end()) {
                continue;
            }
            uint32_t fidx = it->second;
            if (!m_types.isValid(updated[fidx].type) && bf.initExpr) {
                FuncCheckState saved = std::move(m_state);
                m_state = FuncCheckState{};
                pushScope();
                for (const auto& pp : st.primaryParams) {
                    LocalBinding lb;
                    lb.id = m_state.nextLocalId++;
                    lb.isParam = true;
                    lb.isVal = true;
                    lb.type = resolveTypeName(pp.type, file);
                    declareLocal(pp.name, lb, pp.loc);
                }
                auto inf = checkExpr(*bf.initExpr, INVALID_TYPE_ID, false);
                popScope();
                m_state = std::move(saved);
                if (m_types.isValid(inf->type) && inf->type != m_types.nothingType()) {
                    updated[fidx].type = inf->type;
                    changed = true;
                } else {
                    diagError(file, bf.loc, "cannot infer type for struct field '" + bf.name + "'");
                }
            }
        }
        if (changed) {
            m_types.finalizeStructLayout(sid, std::move(updated));
        }
    }

    if (checkNoStructCycles()) {
        for (size_t pass = 0; pass < m_structOrder.size(); ++pass) {
            for (TypeId sid : m_structOrder) {
                m_types.finalizeStructLayout(sid, m_types.get(sid).fields);
            }
        }
    }

    auto registerFuncSig = [&](FuncSig sig, HirFunction hf) -> uint32_t {
        uint32_t id = static_cast<uint32_t>(m_funcSigs.size());
        sig.id = id;
        hf.id = id;
        m_funcSigs.push_back(std::move(sig));
        mod.functions.push_back(std::move(hf));
        return id;
    };

    // 第四步：注册 struct 构造与方法
    for (TypeId sid : m_structOrder) {
        auto& meta = m_structs[sid];
        const auto& st = *m_allStructs[meta.astIndex];
        const std::string& file = m_structFiles[meta.astIndex];

        if (st.hasPrimaryCtor || st.secondaryCtors.empty()) {
            FuncSig csig;
            csig.name = st.name + ".<init>";
            csig.sourceFile = file;
            csig.isCtor = true;
            csig.ownerStructType = sid;
            csig.returnType = sid;
            csig.returnTypeKnown = true;
            csig.loc = st.loc;
            HirFunction chf;
            chf.loc = st.loc;
            chf.sourceFile = file;
            chf.name = csig.name;
            chf.returnType = sid;
            chf.isCtor = true;
            chf.ownerStructType = sid;
            for (size_t pi = 0; pi < st.primaryParams.size(); ++pi) {
                TypeId pt = resolveTypeName(st.primaryParams[pi].type, file);
                csig.paramNames.push_back(st.primaryParams[pi].name);
                csig.paramTypes.push_back(pt);
                csig.paramDefaults.push_back(st.primaryParams[pi].defaultValue.get());
                chf.params.push_back(HirParam{static_cast<uint32_t>(pi), st.primaryParams[pi].loc, st.primaryParams[pi].name, pt});
            }
            meta.primaryCtorFuncId = registerFuncSig(std::move(csig), std::move(chf));
        }

        for (size_t si = 0; si < st.secondaryCtors.size(); ++si) {
            const auto& sc = st.secondaryCtors[si];
            FuncSig csig;
            csig.name = st.name + ".<ctor" + std::to_string(si) + ">";
            csig.sourceFile = file;
            csig.isCtor = true;
            csig.ownerStructType = sid;
            csig.returnType = sid;
            csig.returnTypeKnown = true;
            csig.loc = sc.loc;
            HirFunction chf;
            chf.loc = sc.loc;
            chf.sourceFile = file;
            chf.name = csig.name;
            chf.returnType = sid;
            chf.isCtor = true;
            chf.ownerStructType = sid;
            for (size_t pi = 0; pi < sc.params.size(); ++pi) {
                TypeId pt = resolveTypeName(sc.params[pi].type, file);
                csig.paramNames.push_back(sc.params[pi].name);
                csig.paramTypes.push_back(pt);
                csig.paramDefaults.push_back(sc.params[pi].defaultValue.get());
                chf.params.push_back(HirParam{static_cast<uint32_t>(pi), sc.params[pi].loc, sc.params[pi].name, pt});
            }
            meta.secondaryCtorFuncIds.push_back(registerFuncSig(std::move(csig), std::move(chf)));
        }

        for (const auto& m : st.methods) {
            for (const auto& ann : m.annotations) {
                if (ann.name == "Native") {
                    diagError(file, ann.loc, "@Native is not allowed on struct methods");
                }
            }
            FuncSig msig;
            msig.name = st.name + "." + m.name;
            msig.sourceFile = file;
            msig.visibility = m.visibility;
            msig.isMutating = m.isMutating;
            msig.isOperator = m.isOperator;
            msig.isStructMethod = true;
            msig.ownerStructType = sid;
            msig.loc = m.loc;
            msig.astDecl = &m;
            msig.paramNames.push_back("this");
            msig.paramTypes.push_back(sid);
            msig.paramDefaults.push_back(nullptr);

            HirFunction mhf;
            mhf.loc = m.loc;
            mhf.sourceFile = file;
            mhf.name = msig.name;
            mhf.isStructMethod = true;
            mhf.isMutating = m.isMutating;
            mhf.ownerStructType = sid;
            mhf.isExprBody = m.isExprBody;
            mhf.params.push_back(HirParam{0u, m.loc, "this", sid});

            for (size_t pi = 0; pi < m.params.size(); ++pi) {
                TypeId pt = resolveTypeName(m.params[pi].type, file);
                msig.paramNames.push_back(m.params[pi].name);
                msig.paramTypes.push_back(pt);
                msig.paramDefaults.push_back(m.params[pi].defaultValue.get());
                mhf.params.push_back(HirParam{static_cast<uint32_t>(pi + 1), m.params[pi].loc, m.params[pi].name, pt});
            }
            if (m.hasReturnType) {
                msig.returnType = resolveTypeName(m.returnType, file);
                msig.returnTypeKnown = true;
            } else if (!m.isExprBody) {
                msig.returnType = m_types.unitType();
                msig.returnTypeKnown = true;
            }
            mhf.returnType = msig.returnType;

            uint32_t mid = registerFuncSig(std::move(msig), std::move(mhf));
            auto& overList = meta.methodOverloads[m.name];
            for (uint32_t prev : overList) {
                if (m_funcSigs[prev].paramTypes == m_funcSigs[mid].paramTypes) {
                    diagError(file, m.loc, "conflicting overloads for method '" + m.name + "' on struct '" + st.name + "'");
                    break;
                }
            }
            overList.push_back(mid);
            if (m.name == "equals" && m.params.size() == 1 && m_funcSigs[mid].paramTypes[1] == sid) {
                meta.equalsFuncId = mid;
            } else if (m.name == "hashCode" && m.params.empty()) {
                meta.hashCodeFuncId = mid;
            } else if (m.name == "toString" && m.params.empty()) {
                meta.toStringFuncId = mid;
            }
        }
    }

    // 第五步：注册顶层函数（prelude + 用户函数）
    for (size_t i = 0; i < m_allFuncs.size(); ++i) {
        const auto& f = *m_allFuncs[i];
        const std::string& file = m_funcFiles[i];
        FuncSig sig;
        sig.name = f.name;
        sig.sourceFile = file;
        sig.visibility = f.visibility;
        sig.isPrelude = f.isPrelude;
        sig.isOperator = f.isOperator;
        sig.isInfix = f.isInfix;
        sig.loc = f.loc;
        sig.astDecl = &f;

        HirFunction hf;
        hf.loc = f.loc;
        hf.sourceFile = file;
        hf.name = f.name;
        hf.isPrelude = f.isPrelude;
        hf.isExprBody = f.isExprBody;

        // 解析 @Native("name") 注解
        for (const auto& ann : f.annotations) {
            if (ann.name != "Native") {
                continue;
            }
            if (sig.isNative) {
                diagError(file, ann.loc, "duplicate @Native annotation on function '" + f.name + "'");
                continue;
            }
            if (ann.args.size() != 1 || !ann.args[0].name.empty() || !ann.args[0].value || ann.args[0].value->kind != AstExpr::Kind::StringLit || ann.args[0].value->stringValue.empty()) {
                diagError(file, ann.loc, "@Native expects exactly 1 non-empty string literal argument");
            } else {
                sig.isNative = true;
                sig.nativeName = ann.args[0].value->stringValue;
                hf.isNative = true;
                hf.nativeName = sig.nativeName;
            }
            if (f.body != nullptr) {
                diagError(file, f.loc, "@Native function '" + f.name + "' must not have a body");
            }
        }

        auto isAllowedNativeType = [&](TypeId tid, bool isReturn) -> bool {
            if (!m_types.isValid(tid)) {
                return true;
            }
            TypeKind tk = m_types.get(tid).kind;
            if (tk == TypeKind::Range) {
                return false;
            }
            if (tk == TypeKind::Nothing) {
                return isReturn;
            }
            if (tk == TypeKind::Unit) {
                return isReturn;
            }
            return true;
        };

        for (size_t pi = 0; pi < f.params.size(); ++pi) {
            TypeId pt = resolveTypeName(f.params[pi].type, file);
            if (sig.isNative && !isAllowedNativeType(pt, false)) {
                diagError(file, f.params[pi].loc, "unsupported parameter type '" + m_types.nameOf(pt) + "' in @Native function");
            }
            sig.paramNames.push_back(f.params[pi].name);
            sig.paramTypes.push_back(pt);
            sig.paramDefaults.push_back(f.params[pi].defaultValue.get());
            hf.params.push_back(HirParam{static_cast<uint32_t>(pi), f.params[pi].loc, f.params[pi].name, pt});
        }
        if (f.hasReturnType) {
            sig.returnType = resolveTypeName(f.returnType, file);
            sig.returnTypeKnown = true;
        } else if (!f.isExprBody) {
            sig.returnType = m_types.unitType();
            sig.returnTypeKnown = true;
        }
        if (sig.isNative && !isAllowedNativeType(sig.returnType, true)) {
            diagError(file, f.loc, "unsupported return type '" + m_types.nameOf(sig.returnType) + "' in @Native function");
        }
        if (!sig.isNative && f.body == nullptr) {
            if (f.isPrelude && f.name == "panic") {
                sig.isBuiltin = true;
                hf.isBuiltin = true;
            } else {
                diagError(file, f.loc, "function '" + f.name + "' must have a body");
            }
        }
        hf.returnType = sig.returnType;

        if (!f.isPrelude) {
            auto overIt = m_funcOverloads.find(f.name);
            if (overIt != m_funcOverloads.end()) {
                for (uint32_t prevId : overIt->second) {
                    if (m_funcSigs[prevId].isPrelude && m_funcSigs[prevId].paramTypes == sig.paramTypes) {
                        diagError(file, f.loc, "cannot redeclare prelude function '" + f.name + "'");
                        break;
                    }
                    if (m_funcSigs[prevId].paramTypes == sig.paramTypes) {
                        diagError(file, f.loc, "conflicting overloads for function '" + f.name + "'");
                        break;
                    }
                }
            }
            if (f.name == "main") {
                if (!f.params.empty()) {
                    diagError(file, f.loc, "'main' must not take any parameters");
                }
                if (sig.returnTypeKnown && sig.returnType != m_types.unitType() && sig.returnType != m_types.intType() && m_types.isValid(sig.returnType)) {
                    diagError(file, f.loc, "'main' must return 'Unit' or 'Int'");
                }
            }
        }

        uint32_t fid = registerFuncSig(std::move(sig), std::move(hf));
        if (f.name != "<invalid>") {
            m_funcOverloads[f.name].push_back(fid);
        }
    }
}

void TypeChecker::synthesizeStructSpecialMembers(StructMeta& meta, HirModule& mod) {
    const TypeInfo& sInfo = m_types.get(meta.typeId);
    const std::string& file = m_structFiles[meta.astIndex];
    const auto& stAst = *m_allStructs[meta.astIndex];

    auto addSynthFunc = [&](const std::string& name, std::vector<HirParam> params, TypeId retType, std::unique_ptr<HirExpr> body, uint32_t localCount) -> uint32_t {
        uint32_t id = static_cast<uint32_t>(m_funcSigs.size());
        FuncSig sig;
        sig.id = id;
        sig.name = sInfo.name + "." + name;
        sig.sourceFile = file;
        sig.isStructMethod = true;
        sig.ownerStructType = meta.typeId;
        sig.returnType = retType;
        sig.returnTypeKnown = true;
        sig.loc = stAst.loc;
        for (const auto& p : params) {
            sig.paramNames.push_back(p.name);
            sig.paramTypes.push_back(p.type);
            sig.paramDefaults.push_back(nullptr);
        }
        m_funcSigs.push_back(std::move(sig));
        m_funcChecked.push_back(true);

        HirFunction hf;
        hf.id = id;
        hf.loc = stAst.loc;
        hf.sourceFile = file;
        hf.name = sInfo.name + "." + name;
        hf.params = std::move(params);
        hf.returnType = retType;
        hf.isStructMethod = true;
        hf.ownerStructType = meta.typeId;
        hf.body = std::move(body);
        hf.localCount = localCount;
        mod.functions.push_back(std::move(hf));
        return id;
    };

    auto makeThisRef = [&](const SourceLoc& loc) {
        auto e = std::make_unique<HirExpr>();
        e->kind = HirExpr::Kind::ParamRef;
        e->loc = loc;
        e->type = meta.typeId;
        e->symbolId = 0;
        return e;
    };

    if (meta.equalsFuncId == INVALID_LIR_ID) {
        std::vector<HirParam> params = {
            HirParam{0u, stAst.loc, "this", meta.typeId},
            HirParam{1u, stAst.loc, "other", meta.typeId},
        };
        auto blk = std::make_unique<HirExpr>();
        blk->kind = HirExpr::Kind::Block;
        blk->loc = stAst.loc;
        blk->type = m_types.unitType();

        for (uint32_t fi = 0; fi < static_cast<uint32_t>(sInfo.fields.size()); ++fi) {
            const auto& fld = sInfo.fields[fi];
            auto lhsFld = std::make_unique<HirExpr>();
            lhsFld->kind = HirExpr::Kind::FieldAccess;
            lhsFld->loc = stAst.loc;
            lhsFld->type = fld.type;
            lhsFld->object = makeThisRef(stAst.loc);
            lhsFld->fieldIndex = fi;

            auto otherRef = std::make_unique<HirExpr>();
            otherRef->kind = HirExpr::Kind::ParamRef;
            otherRef->loc = stAst.loc;
            otherRef->type = meta.typeId;
            otherRef->symbolId = 1u;

            auto rhsFld = std::make_unique<HirExpr>();
            rhsFld->kind = HirExpr::Kind::FieldAccess;
            rhsFld->loc = stAst.loc;
            rhsFld->type = fld.type;
            rhsFld->object = std::move(otherRef);
            rhsFld->fieldIndex = fi;

            auto eq = std::make_unique<HirExpr>();
            eq->kind = HirExpr::Kind::Equals;
            eq->loc = stAst.loc;
            eq->type = m_types.booleanType();
            eq->lhs = std::move(lhsFld);
            eq->rhs = std::move(rhsFld);

            auto notEq = std::make_unique<HirExpr>();
            notEq->kind = HirExpr::Kind::Unary;
            notEq->loc = stAst.loc;
            notEq->type = m_types.booleanType();
            notEq->unaryOp = UnaryOp::Not;
            notEq->operand = std::move(eq);

            auto retFalse = std::make_unique<HirExpr>();
            retFalse->kind = HirExpr::Kind::Return;
            retFalse->loc = stAst.loc;
            retFalse->type = m_types.nothingType();
            auto fb = std::make_unique<HirExpr>();
            fb->kind = HirExpr::Kind::BoolLit;
            fb->type = m_types.booleanType();
            fb->boolValue = false;
            retFalse->returnValue = std::move(fb);

            auto ifNot = std::make_unique<HirExpr>();
            ifNot->kind = HirExpr::Kind::If;
            ifNot->loc = stAst.loc;
            ifNot->type = m_types.unitType();
            ifNot->cond = std::move(notEq);
            ifNot->thenBranch = std::move(retFalse);

            auto st = std::make_unique<HirStmt>();
            st->kind = HirStmt::Kind::Expr;
            st->loc = stAst.loc;
            st->expr = std::move(ifNot);
            blk->stmts.push_back(std::move(st));
        }

        auto retTrue = std::make_unique<HirExpr>();
        retTrue->kind = HirExpr::Kind::Return;
        retTrue->loc = stAst.loc;
        retTrue->type = m_types.nothingType();
        auto tb = std::make_unique<HirExpr>();
        tb->kind = HirExpr::Kind::BoolLit;
        tb->type = m_types.booleanType();
        tb->boolValue = true;
        retTrue->returnValue = std::move(tb);

        auto retStmt = std::make_unique<HirStmt>();
        retStmt->kind = HirStmt::Kind::Expr;
        retStmt->loc = stAst.loc;
        retStmt->expr = std::move(retTrue);
        blk->stmts.push_back(std::move(retStmt));

        meta.equalsFuncId = addSynthFunc("equals", std::move(params), m_types.booleanType(), std::move(blk), 2u);
        meta.methodOverloads["equals"].push_back(meta.equalsFuncId);
    }

    if (meta.hashCodeFuncId == INVALID_LIR_ID) {
        std::vector<HirParam> params = {HirParam{0u, stAst.loc, "this", meta.typeId}};
        auto blk = std::make_unique<HirExpr>();
        blk->kind = HirExpr::Kind::Block;
        blk->loc = stAst.loc;
        blk->type = m_types.unitType();

        auto hDecl = std::make_unique<HirStmt>();
        hDecl->kind = HirStmt::Kind::VarDecl;
        hDecl->loc = stAst.loc;
        hDecl->varId = 1u;
        hDecl->isVal = false;
        hDecl->varType = m_types.intType();
        hDecl->varName = "_h";
        auto zero = std::make_unique<HirExpr>();
        zero->kind = HirExpr::Kind::IntLit;
        zero->type = m_types.intType();
        zero->rawIntBits = 0;
        hDecl->value = std::move(zero);
        blk->stmts.push_back(std::move(hDecl));

        for (uint32_t fi = 0; fi < static_cast<uint32_t>(sInfo.fields.size()); ++fi) {
            const auto& fld = sInfo.fields[fi];
            auto hRef = std::make_unique<HirExpr>();
            hRef->kind = HirExpr::Kind::LocalRef;
            hRef->type = m_types.intType();
            hRef->symbolId = 1u;

            auto c31 = std::make_unique<HirExpr>();
            c31->kind = HirExpr::Kind::IntLit;
            c31->type = m_types.intType();
            c31->rawIntBits = 31ULL;

            auto mul = std::make_unique<HirExpr>();
            mul->kind = HirExpr::Kind::Binary;
            mul->binaryOp = HirBinaryOp::Mul;
            mul->type = m_types.intType();
            mul->lhs = std::move(hRef);
            mul->rhs = std::move(c31);

            auto fldAcc = std::make_unique<HirExpr>();
            fldAcc->kind = HirExpr::Kind::FieldAccess;
            fldAcc->type = fld.type;
            fldAcc->object = makeThisRef(stAst.loc);
            fldAcc->fieldIndex = fi;

            auto fldHash = std::make_unique<HirExpr>();
            fldHash->kind = HirExpr::Kind::HashCode;
            fldHash->type = m_types.intType();
            fldHash->operand = std::move(fldAcc);

            auto add = std::make_unique<HirExpr>();
            add->kind = HirExpr::Kind::Binary;
            add->binaryOp = HirBinaryOp::Add;
            add->type = m_types.intType();
            add->lhs = std::move(mul);
            add->rhs = std::move(fldHash);

            auto assign = std::make_unique<HirStmt>();
            assign->kind = HirStmt::Kind::Assign;
            assign->assignOp = AssignOp::Assign;
            assign->lvalue.rootKind = HirLValue::RootKind::Local;
            assign->lvalue.rootId = 1u;
            assign->lvalue.rootType = m_types.intType();
            assign->value = std::move(add);
            blk->stmts.push_back(std::move(assign));
        }

        auto retH = std::make_unique<HirExpr>();
        retH->kind = HirExpr::Kind::Return;
        retH->type = m_types.nothingType();
        auto hOut = std::make_unique<HirExpr>();
        hOut->kind = HirExpr::Kind::LocalRef;
        hOut->type = m_types.intType();
        hOut->symbolId = 1u;
        retH->returnValue = std::move(hOut);

        auto retStmt = std::make_unique<HirStmt>();
        retStmt->kind = HirStmt::Kind::Expr;
        retStmt->expr = std::move(retH);
        blk->stmts.push_back(std::move(retStmt));

        meta.hashCodeFuncId = addSynthFunc("hashCode", std::move(params), m_types.intType(), std::move(blk), 2u);
        meta.methodOverloads["hashCode"].push_back(meta.hashCodeFuncId);
    }

    if (meta.toStringFuncId == INVALID_LIR_ID) {
        std::vector<HirParam> params = {HirParam{0u, stAst.loc, "this", meta.typeId}};
        auto blk = std::make_unique<HirExpr>();
        blk->kind = HirExpr::Kind::Block;
        blk->loc = stAst.loc;
        blk->type = m_types.unitType();

        auto tmpl = std::make_unique<HirExpr>();
        tmpl->kind = HirExpr::Kind::StringTemplate;
        tmpl->loc = stAst.loc;
        tmpl->type = m_types.stringType();
        if (sInfo.fields.empty()) {
            tmpl->templateParts.push_back(sInfo.name + "()");
        } else {
            for (uint32_t fi = 0; fi < static_cast<uint32_t>(sInfo.fields.size()); ++fi) {
                const auto& fld = sInfo.fields[fi];
                if (fi == 0) {
                    tmpl->templateParts.push_back(sInfo.name + "(" + fld.name + "=");
                } else {
                    tmpl->templateParts.push_back(", " + fld.name + "=");
                }
                auto fldAcc = std::make_unique<HirExpr>();
                fldAcc->kind = HirExpr::Kind::FieldAccess;
                fldAcc->loc = stAst.loc;
                fldAcc->type = fld.type;
                fldAcc->object = makeThisRef(stAst.loc);
                fldAcc->fieldIndex = fi;

                auto toStr = std::make_unique<HirExpr>();
                toStr->kind = HirExpr::Kind::ToString;
                toStr->loc = stAst.loc;
                toStr->type = m_types.stringType();
                toStr->operand = std::move(fldAcc);
                tmpl->templateExprs.push_back(std::move(toStr));
            }
            tmpl->templateParts.push_back(")");
        }

        auto retS = std::make_unique<HirExpr>();
        retS->kind = HirExpr::Kind::Return;
        retS->loc = stAst.loc;
        retS->type = m_types.nothingType();
        retS->returnValue = std::move(tmpl);
        auto retStmt = std::make_unique<HirStmt>();
        retStmt->kind = HirStmt::Kind::Expr;
        retStmt->loc = stAst.loc;
        retStmt->expr = std::move(retS);
        blk->stmts.push_back(std::move(retStmt));

        meta.toStringFuncId = addSynthFunc("toString", std::move(params), m_types.stringType(), std::move(blk), 1u);
        meta.methodOverloads["toString"].push_back(meta.toStringFuncId);
    }

    if (meta.isData) {
        for (size_t pi = 0; pi < meta.primaryParamCount; ++pi) {
            if (pi >= meta.primaryParamIsField.size() || !meta.primaryParamIsField[pi] || pi >= sInfo.fields.size()) {
                continue;
            }
            std::string compName = "component" + std::to_string(pi + 1);
            if (meta.methodOverloads.find(compName) != meta.methodOverloads.end()) {
                continue;
            }
            TypeId fType = sInfo.fields[pi].type;
            std::vector<HirParam> params = {HirParam{0u, stAst.loc, "this", meta.typeId}};
            auto blk = std::make_unique<HirExpr>();
            blk->kind = HirExpr::Kind::Block;
            blk->type = m_types.unitType();

            auto fldAcc = std::make_unique<HirExpr>();
            fldAcc->kind = HirExpr::Kind::FieldAccess;
            fldAcc->type = fType;
            fldAcc->object = makeThisRef(stAst.loc);
            fldAcc->fieldIndex = static_cast<uint32_t>(pi);

            auto ret = std::make_unique<HirExpr>();
            ret->kind = HirExpr::Kind::Return;
            ret->type = m_types.nothingType();
            ret->returnValue = std::move(fldAcc);
            auto st = std::make_unique<HirStmt>();
            st->kind = HirStmt::Kind::Expr;
            st->expr = std::move(ret);
            blk->stmts.push_back(std::move(st));

            uint32_t cid = addSynthFunc(compName, std::move(params), fType, std::move(blk), 1u);
            meta.methodOverloads[compName].push_back(cid);
            meta.componentFuncIds.push_back(cid);
        }
    }
}

void TypeChecker::checkGlobal(const AstGlobalVarDecl& astGlobal, uint32_t globalId, const std::string& file, HirModule& mod) {
    FuncCheckState saved = std::move(m_state);
    m_state = FuncCheckState{};
    m_state.inGlobalInit = true;
    std::string savedFile = m_currentFile;
    m_currentFile = file;

    TypeId annotType = mod.globals[globalId].type;
    if (astGlobal.initExpr) {
        auto initHir = checkExpr(*astGlobal.initExpr, annotType, false);
        TypeId finalType = annotType;
        if (!m_types.isValid(annotType)) {
            finalType = initHir->type;
            if (finalType == m_types.nothingType()) {
                diagError(file, astGlobal.loc, "cannot infer variable type from 'Nothing'");
                finalType = m_types.invalidType();
            }
        } else if (m_types.isValid(initHir->type) && initHir->type != annotType && initHir->type != m_types.nothingType()) {
            diagError(file, astGlobal.initExpr->loc, "type mismatch: expected '" + m_types.nameOf(annotType) + "', got '" + m_types.nameOf(initHir->type) + "'");
        }
        mod.globals[globalId].type = finalType;
        mod.globals[globalId].initExpr = std::move(initHir);
        auto it = m_globals.find(astGlobal.name);
        if (it != m_globals.end()) {
            it->second.type = finalType;
            it->second.initialized = true;
        }
    }
    m_currentFile = savedFile;
    m_state = std::move(saved);
}

void TypeChecker::checkStructPrimaryCtor(StructMeta& meta, HirModule& mod) {
    if (meta.primaryCtorFuncId == INVALID_LIR_ID) {
        return;
    }
    uint32_t funcId = meta.primaryCtorFuncId;
    if (m_funcChecked[funcId]) {
        return;
    }
    m_funcChecked[funcId] = true;

    const auto& st = *m_allStructs[meta.astIndex];
    const std::string& file = m_structFiles[meta.astIndex];
    const TypeInfo& sInfo = m_types.get(meta.typeId);

    FuncCheckState saved = std::move(m_state);
    std::string savedFile = m_currentFile;
    m_state = FuncCheckState{};
    m_currentFile = file;
    pushScope();
    m_state.currentReturnType = meta.typeId;
    m_state.currentStructType = meta.typeId;
    m_state.inStructCtorOrInit = true;
    m_state.inStructMutating = true;

    const auto& sig = m_funcSigs[funcId];
    for (size_t pi = 0; pi < st.primaryParams.size(); ++pi) {
        uint32_t pid = m_state.nextLocalId++;
        if (!st.primaryParams[pi].hasValVar) {
            LocalBinding lb;
            lb.id = pid;
            lb.isParam = true;
            lb.isVal = true;
            lb.type = sig.paramTypes[pi];
            declareLocal(st.primaryParams[pi].name, lb, st.primaryParams[pi].loc);
        }
    }

    uint32_t selfLocalId = m_state.nextLocalId++;
    m_state.ctorSelfLocalId = selfLocalId;

    auto bodyBlk = std::make_unique<HirExpr>();
    bodyBlk->kind = HirExpr::Kind::Block;
    bodyBlk->loc = st.loc;
    bodyBlk->type = m_types.unitType();

    auto selfDecl = std::make_unique<HirStmt>();
    selfDecl->kind = HirStmt::Kind::VarDecl;
    selfDecl->loc = st.loc;
    selfDecl->varId = selfLocalId;
    selfDecl->isVal = false;
    selfDecl->varType = meta.typeId;
    selfDecl->varName = "__self";
    bodyBlk->stmts.push_back(std::move(selfDecl));

    uint32_t fldCounter = 0;
    for (size_t pi = 0; pi < st.primaryParams.size(); ++pi) {
        if (st.primaryParams[pi].hasValVar) {
            auto assign = std::make_unique<HirStmt>();
            assign->kind = HirStmt::Kind::Assign;
            assign->loc = st.primaryParams[pi].loc;
            assign->assignOp = AssignOp::Assign;
            assign->lvalue.rootKind = HirLValue::RootKind::Local;
            assign->lvalue.rootId = selfLocalId;
            assign->lvalue.rootType = meta.typeId;
            HirLValueStep step;
            step.kind = HirLValueStep::Kind::Field;
            step.fieldIndex = fldCounter++;
            step.resultType = sig.paramTypes[pi];
            assign->lvalue.steps.push_back(std::move(step));

            auto pRef = std::make_unique<HirExpr>();
            pRef->kind = HirExpr::Kind::ParamRef;
            pRef->loc = st.primaryParams[pi].loc;
            pRef->symbolId = static_cast<uint32_t>(pi);
            pRef->type = sig.paramTypes[pi];
            assign->value = std::move(pRef);
            bodyBlk->stmts.push_back(std::move(assign));
        }
    }

    for (const auto& item : st.initOrder) {
        if (item.kind == AstStructMemberItem::Kind::Field) {
            const auto& bf = st.bodyFields[item.index];
            auto it = meta.fieldIndexByName.find(bf.name);
            if (it == meta.fieldIndexByName.end() || !bf.initExpr) {
                continue;
            }
            uint32_t fidx = it->second;
            TypeId fType = sInfo.fields[fidx].type;
            auto initVal = checkExpr(*bf.initExpr, fType, false);
            if (m_types.isValid(fType) && m_types.isValid(initVal->type) && initVal->type != fType && initVal->type != m_types.nothingType()) {
                diagError(file, bf.initExpr->loc, "type mismatch in field '" + bf.name + "': expected '" + m_types.nameOf(fType) + "', got '" + m_types.nameOf(initVal->type) + "'");
            }
            auto assign = std::make_unique<HirStmt>();
            assign->kind = HirStmt::Kind::Assign;
            assign->loc = bf.loc;
            assign->assignOp = AssignOp::Assign;
            assign->lvalue.rootKind = HirLValue::RootKind::Local;
            assign->lvalue.rootId = selfLocalId;
            assign->lvalue.rootType = meta.typeId;
            HirLValueStep step;
            step.kind = HirLValueStep::Kind::Field;
            step.fieldIndex = fidx;
            step.resultType = fType;
            assign->lvalue.steps.push_back(std::move(step));
            assign->value = std::move(initVal);
            bodyBlk->stmts.push_back(std::move(assign));
        } else {
            auto blkHir = checkBlock(*st.initBlocks[item.index], m_types.unitType(), true);
            auto stExpr = std::make_unique<HirStmt>();
            stExpr->kind = HirStmt::Kind::Expr;
            stExpr->loc = st.initBlocks[item.index]->loc;
            stExpr->expr = std::move(blkHir);
            bodyBlk->stmts.push_back(std::move(stExpr));
        }
    }

    auto ret = std::make_unique<HirExpr>();
    ret->kind = HirExpr::Kind::Return;
    ret->loc = st.loc;
    ret->type = m_types.nothingType();
    auto selfRef = std::make_unique<HirExpr>();
    selfRef->kind = HirExpr::Kind::LocalRef;
    selfRef->type = meta.typeId;
    selfRef->symbolId = selfLocalId;
    ret->returnValue = std::move(selfRef);
    auto retSt = std::make_unique<HirStmt>();
    retSt->kind = HirStmt::Kind::Expr;
    retSt->expr = std::move(ret);
    bodyBlk->stmts.push_back(std::move(retSt));

    mod.functions[funcId].body = std::move(bodyBlk);
    mod.functions[funcId].localCount = m_state.nextLocalId;

    popScope();
    m_currentFile = savedFile;
    m_state = std::move(saved);
}

void TypeChecker::checkStructSecondaryCtor(StructMeta& meta, size_t secIdx, uint32_t funcId, HirModule& mod) {
    if (m_funcChecked[funcId]) {
        return;
    }
    m_funcChecked[funcId] = true;

    const auto& st = *m_allStructs[meta.astIndex];
    const auto& sc = st.secondaryCtors[secIdx];
    const std::string& file = m_structFiles[meta.astIndex];
    const TypeInfo& sInfo = m_types.get(meta.typeId);

    FuncCheckState saved = std::move(m_state);
    std::string savedFile = m_currentFile;
    m_state = FuncCheckState{};
    m_currentFile = file;
    pushScope();
    m_state.currentReturnType = meta.typeId;
    m_state.currentStructType = meta.typeId;
    m_state.inStructCtorOrInit = true;
    m_state.inStructMutating = true;

    const auto& sig = m_funcSigs[funcId];
    for (size_t pi = 0; pi < sc.params.size(); ++pi) {
        LocalBinding lb;
        lb.id = m_state.nextLocalId++;
        lb.isParam = true;
        lb.isVal = true;
        lb.type = sig.paramTypes[pi];
        declareLocal(sc.params[pi].name, lb, sc.params[pi].loc);
    }

    uint32_t selfLocalId = m_state.nextLocalId++;
    m_state.ctorSelfLocalId = selfLocalId;

    auto bodyBlk = std::make_unique<HirExpr>();
    bodyBlk->kind = HirExpr::Kind::Block;
    bodyBlk->loc = sc.loc;
    bodyBlk->type = m_types.unitType();

    auto selfDecl = std::make_unique<HirStmt>();
    selfDecl->kind = HirStmt::Kind::VarDecl;
    selfDecl->loc = sc.loc;
    selfDecl->varId = selfLocalId;
    selfDecl->isVal = false;
    selfDecl->varType = meta.typeId;
    selfDecl->varName = "__self";

    if (sc.hasDelegateThis) {
        std::vector<uint32_t> cands;
        if (meta.primaryCtorFuncId != INVALID_LIR_ID) {
            cands.push_back(meta.primaryCtorFuncId);
        }
        for (uint32_t sid : meta.secondaryCtorFuncIds) {
            if (sid != funcId) {
                cands.push_back(sid);
            }
        }
        uint32_t matchedId = INVALID_LIR_ID;
        std::vector<uint32_t> evalOrder;
        if (matchOverload(cands, sc.delegateArgs, nullptr, matchedId, evalOrder, sc.loc, st.name) == 0) {
            const auto& dsig = m_funcSigs[matchedId];
            auto delCall = std::make_unique<HirExpr>();
            delCall->kind = HirExpr::Kind::Call;
            delCall->loc = sc.loc;
            delCall->type = meta.typeId;
            delCall->symbolId = matchedId;
            delCall->callArgs = checkAndOrderCallArgs(sc.delegateArgs, dsig.paramTypes, dsig.paramNames, dsig.paramDefaults, false);
            selfDecl->value = std::move(delCall);
        }
        bodyBlk->stmts.push_back(std::move(selfDecl));
    } else {
        bodyBlk->stmts.push_back(std::move(selfDecl));
        if (st.hasPrimaryCtor) {
            diagError(file, sc.loc, "secondary constructor must delegate to primary constructor via ': this(...)'");
        } else {
            for (const auto& item : st.initOrder) {
                if (item.kind == AstStructMemberItem::Kind::Field) {
                    const auto& bf = st.bodyFields[item.index];
                    auto it = meta.fieldIndexByName.find(bf.name);
                    if (it == meta.fieldIndexByName.end() || !bf.initExpr) {
                        continue;
                    }
                    uint32_t fidx = it->second;
                    TypeId fType = sInfo.fields[fidx].type;
                    auto initVal = checkExpr(*bf.initExpr, fType, false);
                    auto assign = std::make_unique<HirStmt>();
                    assign->kind = HirStmt::Kind::Assign;
                    assign->loc = bf.loc;
                    assign->assignOp = AssignOp::Assign;
                    assign->lvalue.rootKind = HirLValue::RootKind::Local;
                    assign->lvalue.rootId = selfLocalId;
                    assign->lvalue.rootType = meta.typeId;
                    HirLValueStep step;
                    step.kind = HirLValueStep::Kind::Field;
                    step.fieldIndex = fidx;
                    step.resultType = fType;
                    assign->lvalue.steps.push_back(std::move(step));
                    assign->value = std::move(initVal);
                    bodyBlk->stmts.push_back(std::move(assign));
                } else {
                    auto blkHir = checkBlock(*st.initBlocks[item.index], m_types.unitType(), true);
                    auto stExpr = std::make_unique<HirStmt>();
                    stExpr->kind = HirStmt::Kind::Expr;
                    stExpr->expr = std::move(blkHir);
                    bodyBlk->stmts.push_back(std::move(stExpr));
                }
            }
        }
    }

    if (sc.body) {
        auto userBody = checkBlock(*sc.body, m_types.unitType(), true);
        auto stExpr = std::make_unique<HirStmt>();
        stExpr->kind = HirStmt::Kind::Expr;
        stExpr->loc = sc.body->loc;
        stExpr->expr = std::move(userBody);
        bodyBlk->stmts.push_back(std::move(stExpr));
    }

    auto ret = std::make_unique<HirExpr>();
    ret->kind = HirExpr::Kind::Return;
    ret->loc = sc.loc;
    ret->type = m_types.nothingType();
    auto selfRef = std::make_unique<HirExpr>();
    selfRef->kind = HirExpr::Kind::LocalRef;
    selfRef->type = meta.typeId;
    selfRef->symbolId = selfLocalId;
    ret->returnValue = std::move(selfRef);
    auto retSt = std::make_unique<HirStmt>();
    retSt->kind = HirStmt::Kind::Expr;
    retSt->expr = std::move(ret);
    bodyBlk->stmts.push_back(std::move(retSt));

    mod.functions[funcId].body = std::move(bodyBlk);
    mod.functions[funcId].localCount = m_state.nextLocalId;

    popScope();
    m_currentFile = savedFile;
    m_state = std::move(saved);
}

void TypeChecker::checkFunction(uint32_t funcId, HirModule& mod) {
    if (funcId >= m_funcChecked.size() || m_funcChecked[funcId]) {
        return;
    }
    auto& sig = m_funcSigs[funcId];
    if (sig.astDecl == nullptr || sig.checking) {
        return;
    }
    sig.checking = true;

    const AstFuncDecl& astFunc = *sig.astDecl;
    const std::string& file = sig.sourceFile.empty() ? m_sourceFile : sig.sourceFile;

    FuncCheckState saved = std::move(m_state);
    std::string savedFile = m_currentFile;
    m_state = FuncCheckState{};
    m_currentFile = file;
    pushScope();

    if (sig.isStructMethod) {
        m_state.currentStructType = sig.ownerStructType;
        m_state.inStructMutating = sig.isMutating;
        LocalBinding thisLb;
        thisLb.id = m_state.nextLocalId++;
        thisLb.isParam = true;
        thisLb.isVal = !sig.isMutating;
        thisLb.type = sig.ownerStructType;
        declareLocal("this", thisLb, astFunc.loc);
    }

    size_t paramStart = sig.isStructMethod ? 1 : 0;
    for (size_t pi = 0; pi < astFunc.params.size(); ++pi) {
        LocalBinding lb;
        lb.id = m_state.nextLocalId++;
        lb.isParam = true;
        lb.isVal = true;
        lb.type = sig.paramTypes[paramStart + pi];
        declareLocal(astFunc.params[pi].name, lb, astFunc.params[pi].loc);
    }

    m_state.currentReturnType = sig.returnTypeKnown ? sig.returnType : m_types.invalidType();

    if (sig.isNative || sig.isBuiltin) {
        mod.functions[funcId].localCount = m_state.nextLocalId;
        popScope();
        m_currentFile = savedFile;
        m_state = std::move(saved);
        sig.checking = false;
        m_funcChecked[funcId] = true;
        return;
    }

    if (astFunc.isExprBody) {
        TypeId expected = sig.returnTypeKnown ? sig.returnType : m_types.invalidType();
        auto bodyHir = checkExpr(*astFunc.body, expected, false);
        if (!sig.returnTypeKnown) {
            if (m_types.isValid(bodyHir->type) && bodyHir->type != m_types.nothingType()) {
                sig.returnType = bodyHir->type;
            } else if (bodyHir->type == m_types.nothingType()) {
                diagError(file, astFunc.loc, "cannot infer return type of expression-body function from 'Nothing'");
                sig.returnType = m_types.invalidType();
            } else {
                sig.returnType = m_types.invalidType();
            }
            sig.returnTypeKnown = true;
            if (!astFunc.isPrelude && astFunc.visibility == AstVisibility::Public && !astFunc.hasReturnType && m_types.isValid(sig.returnType) && sig.returnType != m_types.unitType()) {
                diagError(file, astFunc.loc, "'public' expression-body function must declare explicit return type (unless 'Unit')");
            }
            if (astFunc.name == "main" && !sig.isStructMethod && sig.returnType != m_types.unitType() && sig.returnType != m_types.intType() && m_types.isValid(sig.returnType)) {
                diagError(file, astFunc.loc, "'main' must return 'Unit' or 'Int'");
            }
        } else if (m_types.isValid(bodyHir->type) && m_types.isValid(sig.returnType) && sig.returnType != m_types.unitType()) {
            if (bodyHir->type != sig.returnType && bodyHir->type != m_types.nothingType()) {
                diagError(file, astFunc.body->loc, "return type mismatch: expected '" + m_types.nameOf(sig.returnType) + "', got '" + m_types.nameOf(bodyHir->type) + "'");
            }
        }
        mod.functions[funcId].returnType = sig.returnType;
        mod.functions[funcId].body = std::move(bodyHir);
    } else if (astFunc.body) {
        auto bodyHir = checkBlock(*astFunc.body, m_types.unitType(), true);
        if (m_types.isValid(sig.returnType) && sig.returnType != m_types.unitType() && sig.returnType != m_types.nothingType()) {
            if (!exprAlwaysDiverges(*bodyHir)) {
                diagError(file, astFunc.loc, "not all code paths return a value in function '" + astFunc.name + "'");
            }
        }
        mod.functions[funcId].returnType = sig.returnType;
        mod.functions[funcId].body = std::move(bodyHir);
    }

    mod.functions[funcId].localCount = m_state.nextLocalId;
    popScope();
    m_currentFile = savedFile;
    m_state = std::move(saved);
    sig.checking = false;
    m_funcChecked[funcId] = true;
}

HirModule TypeChecker::check(const AstModule& userAst) {
    HirModule mod;
    mod.moduleName = m_moduleName;
    mod.sourceFile = m_sourceFile;
    m_hirMod = &mod;

    m_allGlobals.clear();
    m_allStructs.clear();
    m_allFuncs.clear();
    m_globalFiles.clear();
    m_structFiles.clear();
    m_funcFiles.clear();

    DiagnosticEngine preDiag("std/prelude/Prelude.yk");
    Lexer preLex(builtinPreludeSource(), preDiag);
    Parser preParser(preLex.tokenize(), preDiag, true);
    m_preludeAst = preParser.parseModule();
    for (const auto& d : preDiag.items()) {
        diagError("std/prelude/Prelude.yk", SourceLoc{d.line, d.column, 0, 0}, d.message);
    }
    for (auto& f : m_preludeAst.functions) {
        f.isPrelude = true;
        f.sourceFile = "std/prelude/Prelude.yk";
    }

    for (const auto& g : m_preludeAst.globals) {
        m_allGlobals.push_back(&g);
        m_globalFiles.push_back("std/prelude/Prelude.yk");
    }
    for (const auto& s : m_preludeAst.structs) {
        m_allStructs.push_back(&s);
        m_structFiles.push_back("std/prelude/Prelude.yk");
    }
    for (const auto& f : m_preludeAst.functions) {
        m_allFuncs.push_back(&f);
        m_funcFiles.push_back("std/prelude/Prelude.yk");
    }

    for (const auto& g : userAst.globals) {
        m_allGlobals.push_back(&g);
        m_globalFiles.push_back(m_sourceFile);
    }
    for (const auto& s : userAst.structs) {
        m_allStructs.push_back(&s);
        m_structFiles.push_back(m_sourceFile);
    }
    for (const auto& f : userAst.functions) {
        m_allFuncs.push_back(&f);
        m_funcFiles.push_back(m_sourceFile);
    }

    collectAndCheckStructs(mod);
    m_funcChecked.assign(m_funcSigs.size(), false);

    for (TypeId sid : m_structOrder) {
        synthesizeStructSpecialMembers(m_structs[sid], mod);
    }

    for (size_t i = 0; i < m_allGlobals.size(); ++i) {
        checkGlobal(*m_allGlobals[i], static_cast<uint32_t>(i), m_globalFiles[i], mod);
    }

    for (TypeId sid : m_structOrder) {
        auto& meta = m_structs[sid];
        checkStructPrimaryCtor(meta, mod);
        for (size_t si = 0; si < meta.secondaryCtorFuncIds.size(); ++si) {
            checkStructSecondaryCtor(meta, si, meta.secondaryCtorFuncIds[si], mod);
        }
    }

    for (uint32_t fid = 0; fid < static_cast<uint32_t>(m_funcSigs.size()); ++fid) {
        if (!m_funcChecked[fid] && m_funcSigs[fid].astDecl != nullptr) {
            checkFunction(fid, mod);
        }
    }

    m_hirMod = nullptr;
    mod.types = m_types;
    return mod;
}

} // namespace yk
