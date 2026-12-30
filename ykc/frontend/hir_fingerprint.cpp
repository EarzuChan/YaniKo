#include "frontend/typechecker.hpp"
#include <algorithm>
#include <bit>
#include <chrono>

namespace yk {
namespace {
// 使用带长度的字段流。声明以所属模块、命名空间及逻辑签名标识，不写入地址、文件顺序或实例编号。
struct Fingerprint {
    const std::unordered_map<const AstTypeName*, std::string>& types;
    explicit Fingerprint(const std::unordered_map<const AstTypeName*, std::string>& facts) : types(facts) {}
    std::function<uint64_t(const AstExpr&)> binding;
    uint64_t hash = 14695981039346656037ULL;
    template <class T> void number(T x) {
        auto n = static_cast<uint64_t>(x);
        for (int i = 0; i < 8; ++i, n >>= 8)
            hash = (hash ^ (n & 255)) * 1099511628211ULL;
    }
    void text(std::string_view s) {
        number(s.size());
        for (unsigned char c : s)
            hash = (hash ^ c) * 1099511628211ULL;
    }
    std::unordered_map<std::string, std::string> parameterNames;
    void typeName(const std::string& name) {
        auto it = parameterNames.find(name);
        text(it == parameterNames.end() ? name : it->second);
    }
    void type(const AstTypeName& t) {
        if (auto it = types.find(&t); it != types.end()) {
            number(Resolution::Known);
            text(it->second);
            return;
        }
        // 缺省标注、未实例化的待诊断引用和插件构造的符号类型没有具体 TypeId。
        // 与已绑定类型分域，后续得到绑定时不能和原有占位摘要等价。
        number(Resolution::PendingDiagnostic);
        typeName(t.name);
        number(t.isNullable);
        number(t.isFuncType);
        if (t.isSuspend)
            text("suspend");
        number(t.isReceiverFuncType);
        number(t.typeArgs.size());
        for (auto& arg : t.typeArgs)
            type(arg);
        if (t.receiverType)
            type(*t.receiverType);
        number(t.funcParamTypes.size());
        for (auto& p : t.funcParamTypes)
            type(p);
        if (t.funcReturnType)
            type(*t.funcReturnType);
        number(t.arrayLenExpr != nullptr);
        if (t.arrayLenExpr)
            syntax(t.arrayLenExpr.get());
    }
    void attributes(const AstExpr& e) {
        number(e.hasExplicitArrow);
        number(e.hasQualifier);
        number(e.hasWhenSubject);
        number(e.hasWhenSubjectVal);
        number(e.trailingLambda != nullptr);
        number(e.tailExpr != nullptr);
        number(e.isFloat32);
        number(e.isNegatedCheck);
        number(e.isSafeCast);
        number(e.hasNegSign);
        number(e.intSuffix);
        text(e.infixName);
        text(e.targetLabel);
        text(e.label);
        text(e.whenSubjectValName);
        type(e.targetType);
        number(e.templateParts.size());
        for (auto& s : e.templateParts)
            text(s);
        number(e.lambdaParams.size());
        for (auto& p : e.lambdaParams) {
            number(p.isDestructure);
            number(p.destructureItems.size());
            for (auto& item : p.destructureItems) {
                text(item.name);
                number(item.isWildcard);
                type(item.typeAnnot);
            }
            text(p.name);
            type(p.typeAnnot);
        }
        number(e.whenEntries.size());
        for (auto& entry : e.whenEntries) {
            number(entry.isElse);
            number(entry.conditions.size());
            for (auto& c : entry.conditions) {
                number(c.kind);
                type(c.typeAnnot);
            }
        }
        number(e.stmts.size());
        for (auto& s : e.stmts) {
            number(s->initExpr != nullptr);
            number(s->delegateExpr != nullptr);
            number(s->forIsDestructure);
            number(s->isPrefixIncDec);
            number(s->destructureItems.size());
            number(s->kind);
            text(s->varName);
            number(s->isVal);
            number(s->isLateinit);
            type(s->typeAnnot);
            number(s->assignOp);
            number(s->isIncrement);
            text(s->label);
            for (auto& item : s->destructureItems) {
                text(item.name);
                type(item.typeAnnot);
            }
            if (s->localFunc)
                signature(*s->localFunc);
            if (s->localType)
                declaration(*s->localType);
        }
        if (e.objectDecl)
            declaration(*e.objectDecl);
        number(e.funcRefTypeArgs.size());
        for (auto& arg : e.funcRefTypeArgs)
            type(arg);
        number(e.callArrayLenExpr != nullptr);
    }
    // 形参默认值、类型初始化式和约束中没有函数体实例的部分。
    void syntax(const AstExpr* e) {
        number(e != nullptr);
        if (!e)
            return;
        number(e->kind);
        if (binding)
            number(binding(*e));
        text(e->name);
        number(e->intMagnitude);
        number(e->boolValue);
        number(e->charValue);
        number(std::bit_cast<uint64_t>(e->floatValue));
        number(e->isFloat32);
        text(e->stringValue);
        number(e->binaryOp);
        number(e->unaryOp);
        attributes(*e);
        syntax(e->callArrayLenExpr.get());
        number(e->callArgs.size());
        number(e->callTypeArgs.size());
        for (auto& arg : e->callTypeArgs)
            type(arg);
        for (auto& a : e->callArgs) {
            text(a.name);
            number(a.isSpread);
            syntax(a.value.get());
        }
        for (auto& a : e->templateExprs)
            syntax(a.get());
        for (auto& a : e->indexArgs)
            syntax(a.get());
        for (auto* a : {e->object.get(), e->indexExpr.get(), e->operand.get(), e->lhs.get(), e->rhs.get(), e->callee.get(), e->trailingLambda.get(), e->lambdaBody.get(), e->cond.get(), e->thenBranch.get(), e->elseBranch.get(),
                        e->whenSubject.get(), e->tailExpr.get(), e->returnValue.get()})
            syntax(a);
        for (auto& w : e->whenEntries) {
            for (auto& c : w.conditions)
                syntax(c.expr.get());
            syntax(w.body.get());
        }
        for (auto& s : e->stmts) {
            for (auto* a : {s->initExpr.get(), s->delegateExpr.get(), s->target.get(), s->value.get(), s->cond.get(), s->iterable.get(), s->body.get(), s->expr.get()})
                syntax(a);
            if (s->localFunc)
                syntax(s->localFunc->body.get());
        }
    }
    void param(const AstParam& p, bool withDefault = true) {
        text(p.name);
        type(p.type);
        number(p.isVararg);
        number(p.isNoinline);
        number(p.isCrossinline);
        number(p.isVal);
        number(p.visibility);
        if (withDefault)
            syntax(p.defaultValue.get());
    }
    template <class T> void constraints(const T& d) {
        number(d.typeParams.size());
        for (auto& p : d.typeParams) {
            typeName(p.name);
            type(p.upperBound);
        }
        number(d.whereConstraints.size());
        for (auto& w : d.whereConstraints) {
            typeName(w.paramName);
            type(w.bound);
        }
    }
    // 形参默认值由调用方求值，按实际省略的参数槽单独形成契约。模板本体只在局部声明中编码默认值
    void signature(const AstFuncDecl& d, bool includeDefinition = true, bool defaults = true) {
        text(d.name);
        constraints(d);
        number(d.isInline);
        number(d.visibility);
        if (d.isSuspend)
            text("suspend");
        number(d.isMutating);
        // 仅编码定义时区分表达式体与块体。调用目标的身份不依赖实现写法。
        if (includeDefinition)
            number(d.isExprBody);
        number(d.isInfix);
        number(d.isOperator);
        type(d.receiverType);
        number(d.params.size());
        for (auto& p : d.params)
            param(p, includeDefinition && defaults);
        type(d.returnType);
    }
    void identity(const LogicalProgram& program, const LogicalFunction& fn) {
        text(fn.moduleName);
        text(fn.namespaceName);
        for (auto owner = fn.owner; owner;) {
            text(owner->name);
            auto it = std::ranges::find(program.types, owner, &LogicalType::declaration);
            owner = it == program.types.end() ? nullptr : it->owner;
        }
        signature(*fn.declaration, false);
    }
    // 构造器、方法与接口方法的默认值按参数槽单独形成契约，局部声明的默认值仍属于外层函数体
    void declaration(const AstTypeDecl& d, bool methods = true, bool defaults = true) {
        text(d.name);
        number(d.kind);
        number(d.visibility);
        number(d.isSealed);
        constraints(d);
        for (auto& p : d.primaryParams)
            param(p, defaults);
        for (auto& s : d.superInterfaces)
            type(s);
        for (auto& s : d.superDelegates)
            syntax(s.get());
        for (auto& i : d.initOrder) {
            number(i.kind);
            number(i.index);
        }
        for (auto& f : d.bodyFields) {
            text(f.name);
            type(f.typeAnnot);
            number(f.isVal);
            number(f.visibility);
            number(f.setter.present ? f.setter.visibility : f.visibility);
            syntax(f.initExpr.get());
            syntax(f.delegateExpr.get());
            syntax(f.getter.body.get());
            syntax(f.setter.body.get());
        }
        for (auto& b : d.initBlocks)
            syntax(b.get());
        for (auto& c : d.secondaryCtors) {
            for (auto& p : c.params)
                param(p, defaults);
            number(c.delegateArgs.size());
            for (auto& a : c.delegateArgs) {
                text(a.name);
                number(a.isSpread);
                syntax(a.value.get());
            }
            syntax(c.body.get());
        }
        for (auto& v : d.enumVariants) {
            text(v.name);
            for (auto& p : v.params)
                param(p);
        }
        if (methods)
            for (auto& f : d.methods) {
                signature(f, true, defaults);
                syntax(f.body.get());
            }
        for (auto& t : d.nestedTypes)
            declaration(*t, true, defaults);
        if (d.companion)
            declaration(*d.companion, true, defaults);
    }
};
} // namespace

uint64_t TypeChecker::overloadFingerprint(const AstFuncDecl& decl, bool normalizeParams) const {
    static const std::unordered_map<const AstTypeName*, std::string> unbound;
    Fingerprint fp(normalizeParams ? unbound : m_typeFacts);
    if (normalizeParams)
        for (size_t i = 0; i < decl.typeParams.size(); ++i)
            fp.parameterNames.emplace(decl.typeParams[i].name, "#tp:" + std::to_string(i));
    fp.text(decl.name);
    fp.constraints(decl);
    fp.type(decl.receiverType);
    fp.number(decl.params.size());
    for (auto& p : decl.params) {
        fp.number(p.isVararg);
        fp.type(p.type);
    }
    return fp.hash;
}

// 源码调用、插件构造调用使用同一种被调摘要。inline 被调的函数体由调用方展开，一并编码
uint64_t TypeChecker::calleeFingerprint(const LogicalProgram& program, const LogicalFunction& fn) {
    Fingerprint key(m_typeFacts);
    key.identity(program, fn);
    if (fn.declaration->isInline && !m_encoding.contains(fn.declaration))
        key.number(bodyFingerprint(*fn.declaration));
    return key.hash;
}

uint64_t TypeChecker::defaultFingerprint(const AstExpr& expr) {
    Fingerprint fp(m_typeFacts);
    fp.binding = [&](auto& e) { return expressionBinding(e); };
    fp.syntax(&expr);
    return fp.hash;
}

void TypeChecker::encodeDefaults(const AstExpr& expr, const std::function<void(uint64_t)>& append) {
    auto it = m_usedDefaults.find(&expr);
    append(it == m_usedDefaults.end() ? 0 : it->second.size());
    if (it != m_usedDefaults.end())
        for (auto& [index, value] : it->second) {
            append(index);
            append(defaultFingerprint(*value));
        }
}

uint64_t TypeChecker::expressionBinding(const AstExpr& expr) {
    Fingerprint fp(m_typeFacts);
    auto& base = semanticIndex();
    encodeDefaults(expr, [&](auto value) { fp.number(value); });
    auto record = [&](const AstFuncDecl* d) -> uint64_t { return d && base.index.contains(d) ? calleeFingerprint(base, base.functions.at(base.index.at(d))) : 0; };
    if (auto it = m_templateFacts.find(&expr); it != m_templateFacts.end()) {
        if (it->second.target)
            fp.number(record(it->second.target));
        else {
            std::vector<uint64_t> keys;
            for (auto candidate : it->second.candidates)
                keys.push_back(record(candidate));
            std::sort(keys.begin(), keys.end());
            keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
            for (auto key : keys)
                fp.number(key);
        }
    } else if (auto it = m_facts.find(&expr); it != m_facts.end() && it->second.target)
        fp.number(record(it->second.target));
    if (auto it = m_globalFacts.find(&expr); it != m_globalFacts.end())
        fp.text(it->second);
    return fp.hash;
}

uint64_t TypeChecker::bodyFingerprint(const AstTypeDecl& decl) {
    if (m_suppressImportRecording)
        return 0;
    if (auto it = m_typeBodyHashes.find(&decl); it != m_typeBodyHashes.end())
        return it->second;
    Fingerprint fp(m_typeFacts);
    auto before = m_timings ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    fp.binding = [&](auto& expr) { return expressionBinding(expr); };
    fp.declaration(decl, false, false);
    if (auto it = m_sealedHashes.find(&decl); it != m_sealedHashes.end())
        fp.number(it->second);
    if (m_timings)
        m_timings->fingerprintMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before).count();
    for (auto& f : decl.methods)
        fp.number(bodyFingerprint(f));
    return m_typeBodyHashes[&decl] = fp.hash;
}
uint64_t TypeChecker::bodyFingerprint(const AstFuncDecl& decl) {
    if (m_suppressImportRecording)
        return 0;
    if (auto it = m_bodyHashes.find(&decl); it != m_bodyHashes.end())
        return it->second;
    using Clock = std::chrono::steady_clock;
    auto start = m_timings ? Clock::now() : Clock::time_point{};
    auto& base = semanticIndex();
    auto find = [&](const LogicalProgram& program) -> const LogicalFunction* {
        for (auto& f : program.functions)
            if (f.declaration == &decl)
                return &f;
        return nullptr;
    };
    auto* original = semanticFunction(decl);
    m_encoding.insert(&decl);
    auto* changed = m_logical ? find(*m_logical) : nullptr;
    Fingerprint fp(m_typeFacts);
    fp.binding = [&](auto& expr) { return expressionBinding(expr); };
    fp.signature(decl, true, false);
    auto identity = [&](const LogicalProgram& program, uint32_t id) {
        auto& f = program.functions.at(id);
        Fingerprint key(m_typeFacts);
        key.identity(program, f);
        return key.hash;
    };
    auto built = [&](auto& self, const BuiltExpr& e) -> void {
        fp.number(e.op);
        fp.text(e.type);
        if (e.op == YK_BUILD_INTEGER || e.op == YK_BUILD_PARAMETER)
            fp.number(e.index);
        if (e.op == YK_BUILD_CALL)
            fp.number(calleeFingerprint(*m_logical, m_logical->functions.at(e.target)));
        fp.number(e.operands.size());
        for (auto& arg : e.operands)
            self(self, arg);
    };
    bool replaced = false;
    if (changed) {
        if (changed->provider != INVALID_LIR_ID) {
            fp.text("hidden");
            fp.number(identity(*m_logical, changed->provider));
            fp.number(changed->propagate);
        }
        for (auto& layer : changed->layers) {
            fp.number(layer.op);
            built(built, layer.value);
            if (layer.condition)
                built(built, *layer.condition);
            replaced |= layer.op == YK_BODY_REPLACE;
        }
    }
    if (!replaced && original && decl.body) {
        auto& f = *original;
        auto expr = [&](auto& self, const SymbolicExpr& e) -> void {
            fp.number(e.kind);
            fp.number(e.type.resolution);
            if (!e.type.identity.empty())
                fp.text(e.type.identity);
            else
                fp.type(e.type.spelling);
            fp.text(e.name);
            fp.text(e.boundGlobal);
            if (e.target != INVALID_LIR_ID)
                fp.number(calleeFingerprint(base, base.functions.at(e.target)));
            fp.number(e.inferredArguments.size() + e.argumentKeys.size());
            for (auto t : e.inferredArguments)
                fp.text(logicalSignature(t));
            for (auto& key : e.argumentKeys)
                fp.text(key);
            fp.number(e.binaryOp);
            fp.number(e.unaryOp);
            fp.number(e.integer);
            fp.number(std::bit_cast<uint64_t>(e.floating));
            fp.text(e.stringValue);
            auto& arguments = e.origin ? e.origin->callTypeArgs : e.typeArgs;
            fp.number(arguments.size());
            fp.number(e.argumentNames.size());
            for (auto& t : arguments)
                fp.type(t);
            for (size_t i = 0; i < e.argumentNames.size(); ++i) {
                fp.text(e.argumentNames[i]);
                fp.number(e.spreads[i]);
            }
            std::vector<uint64_t> keys;
            for (auto id : e.candidates)
                keys.push_back(identity(base, id));
            std::sort(keys.begin(), keys.end());
            fp.number(keys.size());
            for (auto key : keys)
                fp.number(key);
            if (e.origin) {
                encodeDefaults(*e.origin, [&](auto value) { fp.number(value); });
                fp.attributes(*e.origin);
            }
            fp.number(e.operands.size());
            for (auto& child : e.operands)
                self(self, child);
        };
        expr(expr, *f.body);
    } else if (!replaced)
        fp.syntax(decl.body.get());
    if (m_timings) {

        m_timings->fingerprintMs += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    }
    m_encoding.erase(&decl);
    return m_bodyHashes[&decl] = fp.hash;
}
} // namespace yk
