#pragma once

#include "common/types.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace yk {

using SymTypeId = uint32_t;
constexpr SymTypeId INVALID_SYM_TYPE_ID = 0u;

// 形参所属声明的身份，由类型检查器按 AST 声明分配；形参由“声明 + 位置”共同确定，不同声明的同编号形参不是同一形参
using SymDeclId = uint32_t;
constexpr SymDeclId INVALID_SYM_DECL_ID = 0u;

enum class SymTypeKind : uint8_t {
    Invalid = 0,
    Concrete,
    TypeParam,
    Nullable,
    // 只包裹可能绑定可空类型的形参，表示其去空后的类型；形参自身与去空形态在契约中不是同一类型
    NonNull,
    // 只包裹可能为空的形参，表示用 == 与 null 比较后的类型；语言不因此收窄 AnyRef、接口与函数类型，形参绑定为它们时仍是原类型，不等同于 NonNull
    NullChecked,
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
    // 形参的上界排除了可空实参，去空后就是自身
    bool isNonNullParam = false;
    bool isReceiverFunc = false;
    bool isSuspendFunc = false;
    SymDeclId paramDecl = INVALID_SYM_DECL_ID;
    uint32_t paramIndex = 0u;
    uint32_t arrayLen = 0u;
    SymTypeId elem = INVALID_SYM_TYPE_ID;
    std::string declMangle;
    std::vector<SymTypeId> args;
    SymTypeId ret = INVALID_SYM_TYPE_ID;
};

// 契约所属的声明环境，由外到内列出仍然有效的形参声明
struct SymDeclFrame {
    SymDeclId decl = INVALID_SYM_DECL_ID;
    bool isOwner = false;
};
using SymDeclScope = std::vector<SymDeclFrame>;

// 替换环境：显式登记哪些声明的形参必须被替换，实参列表为空不再兼任“保持原样”
//   未登记的声明：形参属于仍然有效的外层环境，保留其原有身份（部分替换）
//   已登记且实参有效：替换为该实参
//   已登记但缺少该位置的实参：结果为 Unknown，不得退回被调声明的形参
class SymTypeSubst {
public:
    SymTypeSubst() = default;
    SymTypeSubst(SymDeclId decl, std::vector<SymTypeId> args) {
        bind(decl, std::move(args));
    }
    void bind(SymDeclId decl, std::vector<SymTypeId> args) {
        if (decl != INVALID_SYM_DECL_ID) {
            m_bindings.emplace_back(decl, std::move(args));
        }
    }
    bool empty() const {
        return m_bindings.empty();
    }
    // 返回空指针表示该声明未登记
    const std::vector<SymTypeId>* find(SymDeclId decl) const {
        for (const auto& [d, args] : m_bindings) {
            if (d == decl) {
                return &args;
            }
        }
        return nullptr;
    }

private:
    std::vector<std::pair<SymDeclId, std::vector<SymTypeId>>> m_bindings;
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

    // 判断去掉可空层的具体类型或泛型类型是否不因 == null 而收窄，由类型检查器按语言规则给出
    void setNullCheckRule(std::function<bool(const SymTypeNode&)> isOpaque) {
        m_isNullCheckOpaque = std::move(isOpaque);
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
    bool isNullable(SymTypeId id) const {
        return isValid(id) && m_nodes[id].kind == SymTypeKind::Nullable;
    }
    const SymTypeNode& get(SymTypeId id) const {
        return m_nodes[isValid(id) ? id : 0u];
    }

    // isNonNull 由声明的上界决定；未知上界的调用方省略即可，不会撤销已登记的结论
    SymTypeId internTypeParam(SymDeclId decl, bool isOwner, uint32_t index, bool isNonNull = false) {
        if (decl == INVALID_SYM_DECL_ID) {
            return m_unknown;
        }
        std::string key = std::string(isOwner ? "O:" : "F:") + std::to_string(decl) + ":" + std::to_string(index);
        if (auto it = m_intern.find(key); it != m_intern.end()) {
            m_nodes[it->second].isNonNullParam |= isNonNull;
            return it->second;
        }
        SymTypeNode n;
        n.kind = SymTypeKind::TypeParam;
        n.isOwnerParam = isOwner;
        n.isNonNullParam = isNonNull;
        n.paramDecl = decl;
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
        if (m_nodes[elem].kind == SymTypeKind::NonNull || m_nodes[elem].kind == SymTypeKind::NullChecked) {
            return internNullable(m_nodes[elem].elem);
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

    SymTypeId unwrapNonNull(SymTypeId id) const {
        return isValid(id) && m_nodes[id].kind == SymTypeKind::NonNull ? m_nodes[id].elem : id;
    }

    // 值经过空检查后的类型；与只剥外层 ? 的 unwrapNullable 不同，形参本身可能绑定可空类型时须另作标记
    SymTypeId nonNull(SymTypeId id) {
        const SymTypeId core = unwrapNullable(isNullChecked(id) ? m_nodes[id].elem : id);
        if (!isValid(core) || m_nodes[core].kind != SymTypeKind::TypeParam || m_nodes[core].isNonNullParam) {
            return core;
        }
        std::string key = "NN:" + std::to_string(core);
        if (auto it = m_intern.find(key); it != m_intern.end()) {
            return it->second;
        }
        SymTypeNode n;
        n.kind = SymTypeKind::NonNull;
        n.elem = core;
        return addNode(std::move(key), std::move(n));
    }

    // 值用 == 与 null 比较并确认非空后的类型
    SymTypeId nullChecked(SymTypeId id) {
        const SymTypeId core = unwrapNullable(id);
        if (!isValid(core) || isNullChecked(id) || id == nonNull(id)) {
            return id;
        }
        if (const SymTypeKind kind = m_nodes[core].kind; kind != SymTypeKind::TypeParam) {
            const bool isNamed = kind == SymTypeKind::Concrete || kind == SymTypeKind::Generic;
            return kind == SymTypeKind::Function || (isNamed && m_isNullCheckOpaque && m_isNullCheckOpaque(SymTypeNode(m_nodes[core]))) ? id : core;
        }
        std::string key = "NC:" + std::to_string(id);
        if (auto it = m_intern.find(key); it != m_intern.end()) {
            return it->second;
        }
        SymTypeNode n;
        n.kind = SymTypeKind::NullChecked;
        n.elem = id;
        return addNode(std::move(key), std::move(n));
    }

    bool isNullChecked(SymTypeId id) const {
        return isValid(id) && m_nodes[id].kind == SymTypeKind::NullChecked;
    }

    // 两个类型是否只在可空性上不同
    bool isSameCore(SymTypeId a, SymTypeId b) {
        return isValid(a) && isValid(b) && nonNull(a) == nonNull(b);
    }

    // 只在可空性上不同的两个类型中较窄与较宽的一个；宽窄随实例变化时为 Unknown
    SymTypeId narrower(SymTypeId a, SymTypeId b) const {
        return a == b ? a : (nullRank(a) == nullRank(b) ? m_unknown : (nullRank(a) < nullRank(b) ? a : b));
    }
    SymTypeId wider(SymTypeId a, SymTypeId b) const {
        return a == b ? a : (nullRank(a) == nullRank(b) ? m_unknown : (nullRank(a) > nullRank(b) ? a : b));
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

    SymTypeId internFunction(bool isReceiver, const std::vector<SymTypeId>& params, SymTypeId ret, bool isSuspend = false) {
        if (!isValid(ret)) {
            return INVALID_SYM_TYPE_ID;
        }
        std::string key = std::string(isSuspend ? "S" : "") + (isReceiver ? "FR:" : "FN:");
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
        n.isSuspendFunc = isSuspend;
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
        case SymTypeKind::NonNull:
        case SymTypeKind::NullChecked:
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
        case SymTypeKind::NonNull:
        case SymTypeKind::NullChecked:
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
        case SymTypeKind::NonNull:
        case SymTypeKind::NullChecked:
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

    // 类型的任一层是否就是 part
    bool mentions(SymTypeId id, SymTypeId part) const {
        if (!isValid(id)) {
            return false;
        }
        if (id == part) {
            return true;
        }
        const auto& n = m_nodes[id];
        for (SymTypeId a : n.args) {
            if (mentions(a, part)) {
                return true;
            }
        }
        return mentions(n.elem, part) || mentions(n.ret, part);
    }

    // 收集类型中出现的形参所属声明（去重，按首次出现排序）
    void collectParamDecls(SymTypeId id, std::vector<SymDeclId>& out) const {
        if (!isValid(id)) {
            return;
        }
        const auto& n = m_nodes[id];
        if (n.kind == SymTypeKind::TypeParam) {
            for (SymDeclId d : out) {
                if (d == n.paramDecl) {
                    return;
                }
            }
            out.push_back(n.paramDecl);
            return;
        }
        collectParamDecls(n.elem, out);
        for (SymTypeId a : n.args) {
            collectParamDecls(a, out);
        }
        collectParamDecls(n.ret, out);
    }

    // 类型中的每个形参是否都由给定声明环境引入；契约只能引用这样的形参
    bool isClosedOver(SymTypeId id, const SymDeclScope& scope) const {
        if (!dependsOnTypeParam(id)) {
            return true;
        }
        std::vector<SymDeclId> decls;
        collectParamDecls(id, decls);
        for (SymDeclId d : decls) {
            bool found = false;
            for (const auto& f : scope) {
                found = found || f.decl == d;
            }
            if (!found) {
                return false;
            }
        }
        return true;
    }

    SymTypeId substitute(SymTypeId id, const SymTypeSubst& subst) {
        if (!isValid(id)) {
            return m_unknown;
        }
        if (subst.empty()) {
            return id;
        }
        const SymTypeNode n = m_nodes[id];
        switch (n.kind) {
        case SymTypeKind::Concrete:
        case SymTypeKind::InstDependent:
        case SymTypeKind::Unknown:
            return id;
        case SymTypeKind::TypeParam: {
            const std::vector<SymTypeId>* args = subst.find(n.paramDecl);
            if (args == nullptr) {
                return id;
            }
            return (n.paramIndex < args->size() && isValid((*args)[n.paramIndex])) ? (*args)[n.paramIndex] : m_unknown;
        }
        case SymTypeKind::Nullable:
            return orUnknown(internNullable(substitute(n.elem, subst)));
        case SymTypeKind::NonNull:
            return orUnknown(nonNull(substitute(n.elem, subst)));
        case SymTypeKind::NullChecked:
            return orUnknown(nullChecked(substitute(n.elem, subst)));
        case SymTypeKind::InlineArray:
            return orUnknown(internInlineArray(substitute(n.elem, subst), n.arrayLen));
        case SymTypeKind::Range:
            return orUnknown(internRange(substitute(n.elem, subst)));
        case SymTypeKind::RawArray:
            return orUnknown(internRawArray(substitute(n.elem, subst)));
        case SymTypeKind::BuiltinArray:
            return orUnknown(internBuiltinArray(substitute(n.elem, subst)));
        case SymTypeKind::VarBox:
            return orUnknown(internVarBox(substitute(n.elem, subst)));
        case SymTypeKind::Sam:
            return orUnknown(internSam(substitute(n.elem, subst)));
        case SymTypeKind::Function: {
            const std::vector<SymTypeId> ps = substituteAll(n.args, subst);
            return orUnknown(internFunction(n.isReceiverFunc, ps, substitute(n.ret, subst), n.isSuspendFunc));
        }
        case SymTypeKind::Generic:
            return orUnknown(internGeneric(n.declMangle, substituteAll(n.args, subst)));
        default:
            return m_unknown;
        }
    }

    // 统一将具体 TypeId 拆解为结构化 SymTypeId（含嵌套泛型与可空），确保 Concrete 与解析节点同形等价
    SymTypeId fromTypeId(const TypeTable& types, TypeId tid, const std::unordered_map<TypeId, TypeId>* varBoxToVal = nullptr, const std::unordered_map<TypeId, TypeId>* samToIface = nullptr) {
        std::unordered_set<TypeId> visiting;
        return fromTypeIdImpl(types, tid, varBoxToVal, samToIface, visiting);
    }

    // scope 为契约所属的声明环境；其外的形参已经脱离原声明，输出 #unknown 而不是伪装成本环境的同编号形参
    std::string format(SymTypeId id, bool forFuncSig, const TypeTable& types, const SymDeclScope& scope) const {
        if (!isValid(id)) {
            return "#invalid";
        }
        const auto& n = m_nodes[id];
        switch (n.kind) {
        case SymTypeKind::Concrete:
            return types.logicalTypeKey(n.concreteType, true);
        case SymTypeKind::TypeParam:
            return formatTypeParam(n, forFuncSig, scope);
        case SymTypeKind::Nullable:
            return format(n.elem, forFuncSig, types, scope) + "?";
        case SymTypeKind::NonNull:
            return format(n.elem, forFuncSig, types, scope) + "!";
        case SymTypeKind::NullChecked:
            return format(n.elem, forFuncSig, types, scope) + "~";
        case SymTypeKind::InlineArray:
            return "InlineArray<" + format(n.elem, forFuncSig, types, scope) + "," + std::to_string(n.arrayLen) + ">";
        case SymTypeKind::Range:
            return "Range<" + format(n.elem, forFuncSig, types, scope) + ">";
        case SymTypeKind::RawArray:
            return "RawArray<" + format(n.elem, forFuncSig, types, scope) + ">";
        case SymTypeKind::BuiltinArray:
            return "std.Array<" + format(n.elem, forFuncSig, types, scope) + ">";
        case SymTypeKind::Function: {
            std::string s = std::string(n.isSuspendFunc ? "suspend " : "") + (n.isReceiverFunc ? "recv(" : "(");
            for (size_t i = 0; i < n.args.size(); ++i) {
                if (i > 0) {
                    s += ",";
                }
                s += format(n.args[i], forFuncSig, types, scope);
            }
            s += ")->" + format(n.ret, forFuncSig, types, scope);
            return "(" + s + ")";
        }
        case SymTypeKind::Generic: {
            std::string s = n.declMangle + "<";
            for (size_t i = 0; i < n.args.size(); ++i) {
                if (i > 0) {
                    s += ",";
                }
                s += format(n.args[i], forFuncSig, types, scope);
            }
            s += ">";
            return s;
        }
        case SymTypeKind::VarBox:
            return "$VarBox<" + format(n.elem, forFuncSig, types, scope) + ">";
        case SymTypeKind::Sam:
            return "$Sam<" + format(n.elem, forFuncSig, types, scope) + ">";
        case SymTypeKind::InstDependent:
            return "#inst-dep";
        case SymTypeKind::Unknown:
            return "#unknown";
        default:
            return "#invalid";
        }
    }

private:
    // 同一核心类型按可空性由窄到宽排序；A 与比较后的 A? 孰宽取决于实例，因此同级
    int nullRank(SymTypeId id) const {
        const SymTypeNode& n = get(id);
        switch (n.kind) {
        case SymTypeKind::NullChecked:
            return isNullable(n.elem) ? 2 : 1;
        case SymTypeKind::TypeParam:
            return n.isNonNullParam ? 0 : 2;
        case SymTypeKind::Nullable:
            return 3;
        default:
            return 0;
        }
    }

    SymTypeId orUnknown(SymTypeId id) const {
        return isValid(id) ? id : m_unknown;
    }

    std::vector<SymTypeId> substituteAll(const std::vector<SymTypeId>& ids, const SymTypeSubst& subst) {
        std::vector<SymTypeId> out;
        out.reserve(ids.size());
        for (SymTypeId i : ids) {
            out.push_back(substitute(i, subst));
        }
        return out;
    }

    // 同一环境中同类声明有多层时，内层附加层级序号，保证同编号形参的键互不相同
    static std::string formatTypeParam(const SymTypeNode& n, bool forFuncSig, const SymDeclScope& scope) {
        uint32_t level = 0u;
        for (const auto& f : scope) {
            if (f.decl == n.paramDecl) {
                const char* prefix = forFuncSig ? (n.isOwnerParam ? "#tp:O" : "#tp:F") : (n.isOwnerParam ? "#param:" : "#fparam:");
                return prefix + std::to_string(n.paramIndex) + (level > 0u ? "@" + std::to_string(level) : std::string{});
            }
            if (f.isOwner == n.isOwnerParam) {
                ++level;
            }
        }
        return "#unknown";
    }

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
            return internFunction(ti.isReceiverFunc, ps, fromTypeIdImpl(types, ti.funcReturnType, varBoxToVal, samToIface, visiting), ti.isSuspend);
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
    std::function<bool(const SymTypeNode&)> m_isNullCheckOpaque;
};

} // namespace yk
