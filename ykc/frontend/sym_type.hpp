#pragma once

#include "common/types.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace yk {

using SymTypeId = uint32_t;
constexpr SymTypeId INVALID_SYM_TYPE_ID = 0u;

enum class SymTypeKind : uint8_t {
    Invalid = 0,
    Concrete,
    TypeParam,
    Nullable,
    InlineArray,
    Range,
    RawArray,
    BuiltinArray,
    Function,
    Generic,
    VarBox,
    Sam,
    InstDependent,
    Unknown
};

struct SymTypeNode {
    SymTypeKind kind = SymTypeKind::Invalid;
    TypeId concreteType = INVALID_TYPE_ID;
    bool isOwnerParam = false;
    bool isReceiverFunc = false;
    uint32_t paramIndex = 0u;
    uint32_t arrayLen = 0u;
    SymTypeId elem = INVALID_SYM_TYPE_ID;
    std::string declMangle;
    std::vector<SymTypeId> args;
    SymTypeId ret = INVALID_SYM_TYPE_ID;
};

// 声明级逻辑类型驻留表：在正式类型检查期间直接保留形参来源、固定类型实参与实例依赖标记，替代事后隔离占位试检
class SymTypeTable {
public:
    SymTypeTable() {
        m_nodes.push_back(SymTypeNode{});
        SymTypeNode dep;
        dep.kind = SymTypeKind::InstDependent;
        m_instDep = static_cast<SymTypeId>(m_nodes.size());
        m_nodes.push_back(std::move(dep));
        SymTypeNode unk;
        unk.kind = SymTypeKind::Unknown;
        m_unknown = static_cast<SymTypeId>(m_nodes.size());
        m_nodes.push_back(std::move(unk));
    }

    SymTypeId invalid() const {
        return INVALID_SYM_TYPE_ID;
    }
    SymTypeId instDependent() const {
        return m_instDep;
    }
    SymTypeId unknown() const {
        return m_unknown;
    }
    bool isValid(SymTypeId id) const {
        return id != INVALID_SYM_TYPE_ID && id < m_nodes.size() && m_nodes[id].kind != SymTypeKind::Invalid;
    }
    bool isInstDependent(SymTypeId id) const {
        return isValid(id) && m_nodes[id].kind == SymTypeKind::InstDependent;
    }
    bool isUnknown(SymTypeId id) const {
        return isValid(id) && m_nodes[id].kind == SymTypeKind::Unknown;
    }
    const SymTypeNode& get(SymTypeId id) const {
        return m_nodes[isValid(id) ? id : 0u];
    }

    SymTypeId internTypeParam(bool isOwner, uint32_t index) {
        std::string key = std::string(isOwner ? "O:" : "F:") + std::to_string(index);
        if (auto it = m_intern.find(key); it != m_intern.end()) {
            return it->second;
        }
        SymTypeNode n;
        n.kind = SymTypeKind::TypeParam;
        n.isOwnerParam = isOwner;
        n.paramIndex = index;
        return addNode(std::move(key), std::move(n));
    }

    SymTypeId internConcreteLeaf(TypeId tid) {
        if (tid == INVALID_TYPE_ID) {
            return INVALID_SYM_TYPE_ID;
        }
        std::string key = "C:" + std::to_string(tid);
        if (auto it = m_intern.find(key); it != m_intern.end()) {
            return it->second;
        }
        SymTypeNode n;
        n.kind = SymTypeKind::Concrete;
        n.concreteType = tid;
        return addNode(std::move(key), std::move(n));
    }

    SymTypeId internNullable(SymTypeId elem) {
        if (!isValid(elem)) {
            return INVALID_SYM_TYPE_ID;
        }
        // 不得把 InstDependent 或 Unknown 的可空包装塌缩回自身，否则会丢失可空性差异
        if (m_nodes[elem].kind == SymTypeKind::Nullable) {
            return elem;
        }
        std::string key = "N:" + std::to_string(elem);
        if (auto it = m_intern.find(key); it != m_intern.end()) {
            return it->second;
        }
        SymTypeNode n;
        n.kind = SymTypeKind::Nullable;
        n.elem = elem;
        return addNode(std::move(key), std::move(n));
    }

    SymTypeId unwrapNullable(SymTypeId id) const {
        if (!isValid(id)) {
            return INVALID_SYM_TYPE_ID;
        }
        return m_nodes[id].kind == SymTypeKind::Nullable ? m_nodes[id].elem : id;
    }

    SymTypeId internInlineArray(SymTypeId elem, uint32_t len) {
        if (!isValid(elem)) {
            return INVALID_SYM_TYPE_ID;
        }
        std::string key = "IA:" + std::to_string(elem) + ":" + std::to_string(len);
        if (auto it = m_intern.find(key); it != m_intern.end()) {
            return it->second;
        }
        SymTypeNode n;
        n.kind = SymTypeKind::InlineArray;
        n.elem = elem;
        n.arrayLen = len;
        return addNode(std::move(key), std::move(n));
    }

    SymTypeId internRange(SymTypeId elem) {
        if (!isValid(elem)) {
            return INVALID_SYM_TYPE_ID;
        }
        std::string key = "R:" + std::to_string(elem);
        if (auto it = m_intern.find(key); it != m_intern.end()) {
            return it->second;
        }
        SymTypeNode n;
        n.kind = SymTypeKind::Range;
        n.elem = elem;
        return addNode(std::move(key), std::move(n));
    }

    SymTypeId internRawArray(SymTypeId elem) {
        if (!isValid(elem)) {
            return INVALID_SYM_TYPE_ID;
        }
        std::string key = "RA:" + std::to_string(elem);
        if (auto it = m_intern.find(key); it != m_intern.end()) {
            return it->second;
        }
        SymTypeNode n;
        n.kind = SymTypeKind::RawArray;
        n.elem = elem;
        return addNode(std::move(key), std::move(n));
    }

    SymTypeId internBuiltinArray(SymTypeId elem) {
        if (!isValid(elem)) {
            return INVALID_SYM_TYPE_ID;
        }
        std::string key = "BA:" + std::to_string(elem);
        if (auto it = m_intern.find(key); it != m_intern.end()) {
            return it->second;
        }
        SymTypeNode n;
        n.kind = SymTypeKind::BuiltinArray;
        n.elem = elem;
        return addNode(std::move(key), std::move(n));
    }

    SymTypeId internFunction(bool isReceiver, const std::vector<SymTypeId>& params, SymTypeId ret) {
        if (!isValid(ret)) {
            return INVALID_SYM_TYPE_ID;
        }
        std::string key = isReceiver ? "FR:" : "FN:";
        for (SymTypeId p : params) {
            if (!isValid(p)) {
                return INVALID_SYM_TYPE_ID;
            }
            key += std::to_string(p) + ",";
        }
        key += "->" + std::to_string(ret);
        if (auto it = m_intern.find(key); it != m_intern.end()) {
            return it->second;
        }
        SymTypeNode n;
        n.kind = SymTypeKind::Function;
        n.isReceiverFunc = isReceiver;
        n.args = params;
        n.ret = ret;
        return addNode(std::move(key), std::move(n));
    }

    SymTypeId internGeneric(const std::string& rawDeclMangle, const std::vector<SymTypeId>& args) {
        std::string declMangle = TypeTable::stripPrivateFileTag(rawDeclMangle);
        if (declMangle == "std.Array" && args.size() == 1u) {
            return internBuiltinArray(args[0]);
        }
        std::string key = "G:" + declMangle + "<";
        for (size_t i = 0; i < args.size(); ++i) {
            if (!isValid(args[i])) {
                return INVALID_SYM_TYPE_ID;
            }
            if (i > 0) {
                key += ",";
            }
            key += std::to_string(args[i]);
        }
        key += ">";
        if (auto it = m_intern.find(key); it != m_intern.end()) {
            return it->second;
        }
        SymTypeNode n;
        n.kind = SymTypeKind::Generic;
        n.declMangle = std::move(declMangle);
        n.args = args;
        return addNode(std::move(key), std::move(n));
    }

    SymTypeId internVarBox(SymTypeId elem) {
        if (!isValid(elem)) {
            return INVALID_SYM_TYPE_ID;
        }
        std::string key = "VB:" + std::to_string(elem);
        if (auto it = m_intern.find(key); it != m_intern.end()) {
            return it->second;
        }
        SymTypeNode n;
        n.kind = SymTypeKind::VarBox;
        n.elem = elem;
        return addNode(std::move(key), std::move(n));
    }

    SymTypeId internSam(SymTypeId elem) {
        if (!isValid(elem)) {
            return INVALID_SYM_TYPE_ID;
        }
        std::string key = "SM:" + std::to_string(elem);
        if (auto it = m_intern.find(key); it != m_intern.end()) {
            return it->second;
        }
        SymTypeNode n;
        n.kind = SymTypeKind::Sam;
        n.elem = elem;
        return addNode(std::move(key), std::move(n));
    }

    bool dependsOnTypeParam(SymTypeId id) const {
        if (!isValid(id)) {
            return false;
        }
        const auto& n = m_nodes[id];
        switch (n.kind) {
        case SymTypeKind::TypeParam:
            return true;
        case SymTypeKind::Nullable:
        case SymTypeKind::InlineArray:
        case SymTypeKind::Range:
        case SymTypeKind::RawArray:
        case SymTypeKind::BuiltinArray:
        case SymTypeKind::VarBox:
        case SymTypeKind::Sam:
            return dependsOnTypeParam(n.elem);
        case SymTypeKind::Function:
            for (SymTypeId p : n.args) {
                if (dependsOnTypeParam(p)) {
                    return true;
                }
            }
            return dependsOnTypeParam(n.ret);
        case SymTypeKind::Generic:
            for (SymTypeId a : n.args) {
                if (dependsOnTypeParam(a)) {
                    return true;
                }
            }
            return false;
        default:
            return false;
        }
    }

    bool containsInstDependent(SymTypeId id) const {
        if (!isValid(id)) {
            return false;
        }
        const auto& n = m_nodes[id];
        switch (n.kind) {
        case SymTypeKind::InstDependent:
            return true;
        case SymTypeKind::Nullable:
        case SymTypeKind::InlineArray:
        case SymTypeKind::Range:
        case SymTypeKind::RawArray:
        case SymTypeKind::BuiltinArray:
        case SymTypeKind::VarBox:
        case SymTypeKind::Sam:
            return containsInstDependent(n.elem);
        case SymTypeKind::Function:
            for (SymTypeId p : n.args) {
                if (containsInstDependent(p)) {
                    return true;
                }
            }
            return containsInstDependent(n.ret);
        case SymTypeKind::Generic:
            for (SymTypeId a : n.args) {
                if (containsInstDependent(a)) {
                    return true;
                }
            }
            return false;
        default:
            return false;
        }
    }

    bool containsUnknown(SymTypeId id) const {
        if (!isValid(id)) {
            return true;
        }
        const auto& n = m_nodes[id];
        switch (n.kind) {
        case SymTypeKind::Unknown:
        case SymTypeKind::Invalid:
            return true;
        case SymTypeKind::Nullable:
        case SymTypeKind::InlineArray:
        case SymTypeKind::Range:
        case SymTypeKind::RawArray:
        case SymTypeKind::BuiltinArray:
        case SymTypeKind::VarBox:
        case SymTypeKind::Sam:
            return containsUnknown(n.elem);
        case SymTypeKind::Function:
            for (SymTypeId p : n.args) {
                if (containsUnknown(p)) {
                    return true;
                }
            }
            return containsUnknown(n.ret);
        case SymTypeKind::Generic:
            for (SymTypeId a : n.args) {
                if (containsUnknown(a)) {
                    return true;
                }
            }
            return false;
        default:
            return false;
        }
    }

    bool containsUnproven(SymTypeId id) const {
        return containsUnknown(id) || containsInstDependent(id);
    }

    SymTypeId substitute(SymTypeId id, const std::vector<SymTypeId>& ownerArgs, const std::vector<SymTypeId>& funcArgs) {
        if (!isValid(id)) {
            return m_unknown;
        }
        const SymTypeNode n = m_nodes[id];
        switch (n.kind) {
        case SymTypeKind::Concrete:
        case SymTypeKind::InstDependent:
        case SymTypeKind::Unknown:
            return id;
        case SymTypeKind::TypeParam:
            if (n.isOwnerParam) {
                if (ownerArgs.empty()) {
                    return id;
                }
                return (n.paramIndex < ownerArgs.size() && isValid(ownerArgs[n.paramIndex])) ? ownerArgs[n.paramIndex] : m_unknown;
            }
            return (n.paramIndex < funcArgs.size() && isValid(funcArgs[n.paramIndex])) ? funcArgs[n.paramIndex] : m_unknown;
        case SymTypeKind::Nullable: {
            SymTypeId e = substitute(n.elem, ownerArgs, funcArgs);
            return isValid(e) ? internNullable(e) : m_unknown;
        }
        case SymTypeKind::InlineArray: {
            SymTypeId e = substitute(n.elem, ownerArgs, funcArgs);
            return isValid(e) ? internInlineArray(e, n.arrayLen) : m_unknown;
        }
        case SymTypeKind::Range: {
            SymTypeId e = substitute(n.elem, ownerArgs, funcArgs);
            return isValid(e) ? internRange(e) : m_unknown;
        }
        case SymTypeKind::RawArray: {
            SymTypeId e = substitute(n.elem, ownerArgs, funcArgs);
            return isValid(e) ? internRawArray(e) : m_unknown;
        }
        case SymTypeKind::BuiltinArray: {
            SymTypeId e = substitute(n.elem, ownerArgs, funcArgs);
            return isValid(e) ? internBuiltinArray(e) : m_unknown;
        }
        case SymTypeKind::VarBox: {
            SymTypeId e = substitute(n.elem, ownerArgs, funcArgs);
            return isValid(e) ? internVarBox(e) : m_unknown;
        }
        case SymTypeKind::Sam: {
            SymTypeId e = substitute(n.elem, ownerArgs, funcArgs);
            return isValid(e) ? internSam(e) : m_unknown;
        }
        case SymTypeKind::Function: {
            std::vector<SymTypeId> ps;
            ps.reserve(n.args.size());
            for (SymTypeId p : n.args) {
                SymTypeId sp = substitute(p, ownerArgs, funcArgs);
                if (!isValid(sp)) {
                    return m_unknown;
                }
                ps.push_back(sp);
            }
            SymTypeId sr = substitute(n.ret, ownerArgs, funcArgs);
            return isValid(sr) ? internFunction(n.isReceiverFunc, ps, sr) : m_unknown;
        }
        case SymTypeKind::Generic: {
            std::vector<SymTypeId> as;
            as.reserve(n.args.size());
            for (SymTypeId a : n.args) {
                SymTypeId sa = substitute(a, ownerArgs, funcArgs);
                if (!isValid(sa)) {
                    return m_unknown;
                }
                as.push_back(sa);
            }
            return internGeneric(n.declMangle, as);
        }
        default:
            return m_unknown;
        }
    }

    // 统一将具体 TypeId 拆解为结构化 SymTypeId（含嵌套泛型与可空），确保 Concrete 与解析节点同形等价
    SymTypeId fromTypeId(const TypeTable& types, TypeId tid, const std::unordered_map<TypeId, TypeId>* varBoxToVal = nullptr, const std::unordered_map<TypeId, TypeId>* samToIface = nullptr) {
        std::unordered_set<TypeId> visiting;
        return fromTypeIdImpl(types, tid, varBoxToVal, samToIface, visiting);
    }

    std::string format(SymTypeId id, bool forFuncSig, const TypeTable& types) const {
        if (!isValid(id)) {
            return "#invalid";
        }
        const auto& n = m_nodes[id];
        switch (n.kind) {
        case SymTypeKind::Concrete:
            return types.logicalTypeKey(n.concreteType, true);
        case SymTypeKind::TypeParam:
            if (forFuncSig) {
                return std::string(n.isOwnerParam ? "#tp:O" : "#tp:F") + std::to_string(n.paramIndex);
            }
            return std::string(n.isOwnerParam ? "#param:" : "#fparam:") + std::to_string(n.paramIndex);
        case SymTypeKind::Nullable:
            return format(n.elem, forFuncSig, types) + "?";
        case SymTypeKind::InlineArray:
            return "InlineArray<" + format(n.elem, forFuncSig, types) + "," + std::to_string(n.arrayLen) + ">";
        case SymTypeKind::Range:
            return "Range<" + format(n.elem, forFuncSig, types) + ">";
        case SymTypeKind::RawArray:
            return "RawArray<" + format(n.elem, forFuncSig, types) + ">";
        case SymTypeKind::BuiltinArray:
            return "std.Array<" + format(n.elem, forFuncSig, types) + ">";
        case SymTypeKind::Function: {
            std::string s = n.isReceiverFunc ? "recv(" : "(";
            for (size_t i = 0; i < n.args.size(); ++i) {
                if (i > 0) {
                    s += ",";
                }
                s += format(n.args[i], forFuncSig, types);
            }
            s += ")->" + format(n.ret, forFuncSig, types);
            return "(" + s + ")";
        }
        case SymTypeKind::Generic: {
            std::string s = n.declMangle + "<";
            for (size_t i = 0; i < n.args.size(); ++i) {
                if (i > 0) {
                    s += ",";
                }
                s += format(n.args[i], forFuncSig, types);
            }
            s += ">";
            return s;
        }
        case SymTypeKind::VarBox:
            return "$VarBox<" + format(n.elem, forFuncSig, types) + ">";
        case SymTypeKind::Sam:
            return "$Sam<" + format(n.elem, forFuncSig, types) + ">";
        case SymTypeKind::InstDependent:
            return "#inst-dep";
        case SymTypeKind::Unknown:
            return "#unknown";
        default:
            return "#invalid";
        }
    }

private:
    SymTypeId addNode(std::string key, SymTypeNode node) {
        SymTypeId id = static_cast<SymTypeId>(m_nodes.size());
        m_intern.emplace(std::move(key), id);
        m_nodes.push_back(std::move(node));
        return id;
    }

    SymTypeId fromTypeIdImpl(const TypeTable& types, TypeId tid, const std::unordered_map<TypeId, TypeId>* varBoxToVal, const std::unordered_map<TypeId, TypeId>* samToIface, std::unordered_set<TypeId>& visiting) {
        if (!types.isValid(tid)) {
            return INVALID_SYM_TYPE_ID;
        }
        if (varBoxToVal != nullptr) {
            if (auto vit = varBoxToVal->find(tid); vit != varBoxToVal->end()) {
                SymTypeId inner = fromTypeIdImpl(types, vit->second, varBoxToVal, samToIface, visiting);
                return isValid(inner) ? internVarBox(inner) : INVALID_SYM_TYPE_ID;
            }
        }
        if (samToIface != nullptr) {
            if (auto sit = samToIface->find(tid); sit != samToIface->end()) {
                SymTypeId inner = fromTypeIdImpl(types, sit->second, varBoxToVal, samToIface, visiting);
                return isValid(inner) ? internSam(inner) : INVALID_SYM_TYPE_ID;
            }
        }
        const TypeInfo& ti = types.get(tid);
        switch (ti.kind) {
        case TypeKind::Nullable:
            return internNullable(fromTypeIdImpl(types, ti.elemType, varBoxToVal, samToIface, visiting));
        case TypeKind::InlineArray:
            return internInlineArray(fromTypeIdImpl(types, ti.elemType, varBoxToVal, samToIface, visiting), ti.arrayLen);
        case TypeKind::Range:
            return internRange(fromTypeIdImpl(types, ti.elemType, varBoxToVal, samToIface, visiting));
        case TypeKind::RawArray:
            return internRawArray(fromTypeIdImpl(types, ti.elemType, varBoxToVal, samToIface, visiting));
        case TypeKind::Function: {
            std::vector<SymTypeId> ps;
            ps.reserve(ti.funcParamTypes.size());
            for (TypeId p : ti.funcParamTypes) {
                ps.push_back(fromTypeIdImpl(types, p, varBoxToVal, samToIface, visiting));
            }
            return internFunction(ti.isReceiverFunc, ps, fromTypeIdImpl(types, ti.funcReturnType, varBoxToVal, samToIface, visiting));
        }
        default:
            break;
        }
        if (ti.kind == TypeKind::Class && ti.isBuiltinArray) {
            return internBuiltinArray(fromTypeIdImpl(types, types.builtinArrayElemType(tid), varBoxToVal, samToIface, visiting));
        }
        if (!ti.genericBaseName.empty() && !ti.genericDisplayArgs.empty()) {
            if (!visiting.insert(tid).second) {
                return internConcreteLeaf(tid);
            }
            std::string base = !ti.genericDeclMangle.empty() ? ti.genericDeclMangle : (!ti.mangleName.empty() ? ti.mangleName.substr(0, ti.mangleName.find('$')) : ti.genericBaseName);
            std::vector<SymTypeId> as;
            as.reserve(ti.genericDisplayArgs.size());
            bool ok = true;
            for (TypeId ga : ti.genericDisplayArgs) {
                SymTypeId sa = fromTypeIdImpl(types, ga, varBoxToVal, samToIface, visiting);
                if (!isValid(sa)) {
                    ok = false;
                    break;
                }
                as.push_back(sa);
            }
            visiting.erase(tid);
            if (!ok) {
                return INVALID_SYM_TYPE_ID;
            }
            return internGeneric(base, as);
        }
        return internConcreteLeaf(tid);
    }

    std::vector<SymTypeNode> m_nodes;
    std::unordered_map<std::string, SymTypeId> m_intern;
    SymTypeId m_instDep = INVALID_SYM_TYPE_ID;
    SymTypeId m_unknown = INVALID_SYM_TYPE_ID;
};

} // namespace yk
