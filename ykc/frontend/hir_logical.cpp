#include "frontend/typechecker.hpp"
#include "frontend/hir_verify.hpp"
#include <algorithm>
#include <chrono>

namespace yk {
namespace {
SymbolicType known(std::string name) {
    SymbolicType type;
    type.resolution = Resolution::Known;
    type.spelling.name = std::move(name);
    return type;
}

} // namespace

// 插件查询与符号改写共用拼写，实例化后仍以绑定的类型和调用目标复核
std::string logicalTypeSpelling(const AstTypeName& type) {
    std::string result = type.name;
    if (type.isFuncType) {
        std::string inner = type.isSuspend ? "suspend " : "";
        inner += type.receiverType ? logicalTypeSpelling(*type.receiverType) + ".(" : "(";
        for (size_t i = 0; i < type.funcParamTypes.size(); ++i)
            inner += (i ? "," : "") + logicalTypeSpelling(type.funcParamTypes[i]);
        inner += ")->" + (type.funcReturnType ? logicalTypeSpelling(*type.funcReturnType) : "Unit");
        return type.isNullable ? "(" + inner + ")?" : inner;
    } else if (!type.typeArgs.empty()) {
        result += "<";
        for (size_t i = 0; i < type.typeArgs.size(); ++i)
            result += (i ? "," : "") + logicalTypeSpelling(type.typeArgs[i]);
        result += ">";
    }
    return result + (type.isNullable ? "?" : "");
}

Resolution declaredResolution(const LogicalFunction& fn, const AstTypeName& name) {
    auto matches = [&](const AstTypeParam& p) { return p.name == name.name; };
    bool parameter = std::ranges::any_of(fn.declaration->typeParams, matches) || (fn.owner && std::ranges::any_of(fn.owner->typeParams, matches));
    if (parameter)
        return Resolution::Parameter;
    auto dependent = [&](const AstTypeName& t) { return declaredResolution(fn, t) != Resolution::Known; };
    if (std::ranges::any_of(name.typeArgs, dependent) || std::ranges::any_of(name.funcParamTypes, dependent) || (name.receiverType && dependent(*name.receiverType)) || (name.funcReturnType && dependent(*name.funcReturnType)))
        return Resolution::Dependent;
    return Resolution::Known;
}

// 插件在实参打包后操作参数，vararg T 与函数体中同名引用均为 List<T>
SymbolicType logicalParameterType(const LogicalFunction& fn, const AstParam& param) {
    auto resolution = declaredResolution(fn, param.type);
    if (!param.isVararg)
        return {resolution, param.type};
    return {resolution == Resolution::Known ? Resolution::Known : Resolution::Dependent, AstTypeName{param.type.loc, "List", {param.type}}};
}

namespace {
SymbolicType declared(const LogicalFunction& fn, const AstTypeName& name) {
    return {declaredResolution(fn, name), name};
}

std::shared_ptr<AstExpr> buildLogicalAstExpr(const SymbolicExpr& body, SourceLoc fallbackLoc) {
    auto identifier = [](SourceLoc loc, const std::string& name) {
        auto expr = std::make_unique<AstExpr>();
        expr->kind = AstExpr::Kind::Ident;
        expr->loc = loc;
        expr->name = name;
        return expr;
    };
    if (body.kind == AstExpr::Kind::Call) {
        auto call = std::make_shared<AstExpr>();
        call->kind = body.kind;
        call->loc = body.loc;
        call->callee = identifier(body.loc, body.name);
        call->callTypeArgs = body.typeArgs;
        for (size_t i = 0; i < body.operands.size(); ++i) {
            auto& operand = body.operands[i];
            call->callArgs.push_back({operand.loc, body.argumentNames.at(i), body.spreads.at(i), identifier(operand.loc, operand.name)});
        }
        return call;
    }
    if (body.kind == AstExpr::Kind::TypeCheck) {
        auto check = std::make_shared<AstExpr>();
        check->kind = AstExpr::Kind::TypeCheck;
        check->loc = fallbackLoc;
        check->targetType = body.typeArgs.at(0);
        check->targetType.loc = fallbackLoc;
        check->lhs = identifier(fallbackLoc, body.operands.at(0).name);
        return check;
    }
    return nullptr;
}
} // namespace

void TypeChecker::prepareLogical(const std::vector<ModuleFileInput>& files, LogicalProgram& program, bool contractsOnly, bool indexOnly) {
    if (program.functions.empty() && program.types.empty())
        for (auto& file : files) {
            if (!file.ast)
                continue;
            auto origin = [&](auto& entry) {
                entry.moduleName = file.moduleName;
                entry.namespaceName = file.ast->namespaceName.empty() ? file.moduleName : file.ast->namespaceName;
            };
            auto add = [&](const AstFuncDecl& decl, const AstTypeDecl* owner) {
                program.index.emplace(&decl, static_cast<uint32_t>(program.functions.size()));
                program.functions.push_back({&decl, owner, file.filePath, file.isDep, {}});
                origin(program.functions.back());
                if (!contractsOnly)
                    program.functions.back().key = file.moduleName + "|" + file.filePath + "|" + std::to_string(decl.loc.offset) + "|" + decl.name;
            };
            for (auto& fn : file.ast->functions)
                add(fn, nullptr);
            auto visit = [&](auto& self, const AstTypeDecl& owner, const AstTypeDecl* parent) -> void {
                auto& type = program.types.emplace_back(LogicalType{&owner, file.filePath, file.isDep, {}});
                origin(type);
                type.owner = parent;
                for (auto& method : owner.methods) {
                    type.methods.push_back(static_cast<uint32_t>(program.functions.size()));
                    add(method, &owner);
                }
                for (auto& nested : owner.nestedTypes)
                    self(self, *nested, &owner);
                if (owner.companion)
                    self(self, *owner.companion, &owner);
            };
            for (auto& type : file.ast->structs)
                visit(visit, type, nullptr);
        }
    if (contractsOnly || indexOnly)
        return;
    for (auto& type : program.types) {
        if (type.dependency || type.declaration->annotations.empty())
            continue;
        auto count = m_diag.items().size();
        type.annotations = checkAnnotations(type.declaration->annotations, type.file);
        if (!type.declaration->typeParams.empty())
            m_diag.truncate(count);
    }
    for (auto& fn : program.functions) {
        const auto& decl = *fn.declaration;
        fn.published = decl.visibility == AstVisibility::Internal && std::ranges::any_of(decl.annotations, [](auto& a) { return a.name == "PublishedApi"; });
        if (auto* scope = fileScopeByPath(fn.file))
            fn.privateDependency = !isModuleApiDep(scope->moduleName);
        if (!fn.dependency) {
            auto count = m_diag.items().size();
            fn.annotations = checkAnnotations(decl.annotations, fn.file);
            for (auto& p : decl.params)
                fn.parameterAnnotations.push_back(checkAnnotations(p.annotations, fn.file));
            // 泛型声明的注解诊断与函数体诊断同样不得因只读查询提前。
            if (!decl.typeParams.empty() || (fn.owner && !fn.owner->typeParams.empty()))
                m_diag.truncate(count);
        }
        if (fn.dependency || !decl.body)
            continue;
        projectExpressionFacts(fn, program);
    }
}

void TypeChecker::projectExpressionFacts(LogicalFunction& fn, const LogicalProgram& program, const AstExpr* root) {
    const auto& decl = *fn.declaration;
    auto bind = [&](auto& self, const AstExpr& expr) -> SymbolicExpr {
        using K = AstExpr::Kind;
        SymbolicExpr node{expr.loc, expr.kind, {}, expr.name};
        node.origin = &expr;
        auto child = [&](const auto& p) {
            if (p)
                node.operands.push_back(self(self, *p));
        };
        child(expr.object);
        child(expr.indexExpr);
        for (auto& arg : expr.indexArgs)
            child(arg);
        child(expr.operand);
        child(expr.lhs);
        child(expr.rhs);
        if (expr.callee) {
            node.name = expr.callee->name;
            node.typeArgs = expr.callTypeArgs;
            // 直接调用以名称和候选表示，复合调用必须保留完整的被调用表达式及其求值顺序。
            if (expr.callee->kind != K::Ident)
                child(expr.callee);
            child(expr.callArrayLenExpr);
        }
        for (auto& arg : expr.callArgs) {
            node.argumentNames.push_back(arg.name);
            node.spreads.push_back(arg.isSpread);
            child(arg.value);
        }
        child(expr.trailingLambda);
        child(expr.lambdaBody);
        child(expr.cond);
        child(expr.thenBranch);
        child(expr.elseBranch);
        child(expr.whenSubject);
        for (auto& entry : expr.whenEntries) {
            for (auto& c : entry.conditions)
                child(c.expr);
            child(entry.body);
        }
        for (auto& stmt : expr.stmts) {
            child(stmt->initExpr);
            child(stmt->delegateExpr);
            child(stmt->target);
            child(stmt->value);
            child(stmt->cond);
            child(stmt->iterable);
            child(stmt->body);
            child(stmt->expr);
            if (stmt->localFunc)
                child(stmt->localFunc->body);
        }
        child(expr.tailExpr);
        child(expr.returnValue);
        for (auto& item : expr.templateExprs)
            child(item);
        node.binaryOp = expr.binaryOp;
        node.unaryOp = expr.unaryOp;
        if (expr.kind == K::TypeCheck)
            node.typeArgs.push_back(expr.targetType);
        node.integer = expr.kind == K::BoolLit ? expr.boolValue : expr.kind == K::CharLit ? expr.charValue : expr.intMagnitude;
        node.floating = expr.floatValue;
        node.stringValue = expr.stringValue;
        if (auto it = m_templateFacts.find(&expr); it != m_templateFacts.end()) {
            auto& fact = it->second;
            node.type = fact.type;
            node.argumentKeys = fact.argumentKeys;
            for (auto* d : fact.candidates)
                if (program.index.contains(d))
                    node.candidates.push_back(program.index.at(d));
            if (fact.target && program.index.contains(fact.target))
                node.target = program.index.at(fact.target);
            if (!fact.arguments.empty())
                node.typeArgs = fact.arguments;
        }
        if (auto g = m_globalFacts.find(&expr); g != m_globalFacts.end())
            node.boundGlobal = g->second;
        if (auto it = m_facts.find(&expr); it != m_facts.end() && decl.typeParams.empty() && (!fn.owner || fn.owner->typeParams.empty())) {
            auto& binding = it->second;
            if (m_types.isValid(binding.type)) {
                node.type = known(m_types.nameOf(binding.type));
                node.type.identity = logicalSignature(binding.type);
            }
            if (auto t = program.index.find(binding.target); t != program.index.end()) {
                node.target = t->second;
                node.candidates = {node.target};
            }
            if (binding.generic)
                node.inferredArguments = binding.generic->arguments;
        }
        return node;
    };
    fn.body = bind(bind, root ? *root : *decl.body);
}

const LogicalProgram& TypeChecker::semanticIndex() {
    if (!m_semantics) {
        m_semantics = std::make_unique<LogicalProgram>();
        prepareLogical(m_contractInputs, *m_semantics, true);
    }
    return *m_semantics;
}
const LogicalFunction* TypeChecker::semanticFunction(const AstFuncDecl& decl) {
    auto& base = semanticIndex();
    auto it = base.index.find(&decl);
    if (it == base.index.end())
        return nullptr;
    auto& fn = m_semantics->functions.at(it->second);
    if (!fn.body && decl.body) {
        auto start = std::chrono::steady_clock::now();
        projectExpressionFacts(fn, base);
        if (m_logical && m_logical->edits.contains(&decl)) {
            auto& changed = m_logical->functions.at(m_logical->edits.at(&decl));
            if (changed.body->kind == AstExpr::Kind::Call)
                fn.body->operands = changed.body->operands;
            else
                fn.body = changed.body;
        }
        if (m_timings)
            m_timings->symbolicMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }
    return &fn;
}
bool LogicalBuilder::replace(uint32_t id, LogicalEdit edit, const std::string& result) {
    if (id >= m_program.functions.size()) {
        m_diag.error({}, "unknown logical function");
        return false;
    }
    auto& fn = m_program.functions[id];
    auto& decl = *fn.declaration;
    auto reject = [&](std::string reason) {
        m_diag.error(fn.file, decl.loc, "invalid replacement in '" + decl.name + "': " + reason);
        return false;
    };
    if (fn.dependency || !fn.body || !decl.isExprBody)
        return reject("expected a local expression body");
    auto expected = decl.hasReturnType ? declared(fn, decl.returnType) : fn.body->type;
    if (expected.resolution != Resolution::Known || expected.spelling.name != result || expected.spelling.isNullable)
        return reject("expected a known " + result + " result");
    SymbolicExpr body{fn.body->loc, AstExpr::Kind::IntLit, known(result)};
    if (edit.kind == LogicalEdit::Kind::TestParameter) {
        if (edit.parameter >= decl.params.size() || edit.typeParameter >= decl.typeParams.size())
            return reject("unknown parameter");
        auto& param = decl.params[edit.parameter];
        auto& target = decl.typeParams[edit.typeParameter];
        auto type = logicalParameterType(fn, param);
        if (type.spelling.name != target.name && !(type.spelling.name == "AnyRef" && target.hasUpperBound && target.upperBound.name == "AnyRef"))
            return reject("incompatible type check");
        body.kind = AstExpr::Kind::TypeCheck;
        body.operands.push_back({param.loc, AstExpr::Kind::Ident, std::move(type), param.name});
        body.typeArgs.push_back(known(target.name).spelling);
    } else {
        body.integer = static_cast<uint32_t>(edit.value);
    }
    fn.body = std::move(body);
    fn.body->synthesizedAst = buildLogicalAstExpr(*fn.body, decl.body ? decl.body->loc : decl.loc);
    fn.layers.clear();
    m_program.replacedBodies.erase(&decl);
    m_program.edits[&decl] = id;
    ++m_program.revision;
    return true;
}

void LogicalBuilder::restore(uint32_t id, const SymbolicExpr& replacement) {
    auto& f = m_program.functions.at(id);
    f.body = replacement;
    f.body->synthesizedAst = buildLogicalAstExpr(*f.body, f.declaration && f.declaration->body ? f.declaration->body->loc : f.body->loc);
    m_program.edits[f.declaration] = id;
    ++m_program.revision;
}

bool LogicalBuilder::returnInteger(uint32_t id, int32_t value) {
    return replace(id, {LogicalEdit::Kind::ReturnInteger, 0, 0, value}, "Int");
}
bool LogicalBuilder::testParameter(uint32_t id, uint32_t parameter, uint32_t typeParameter) {
    return replace(id, {LogicalEdit::Kind::TestParameter, parameter, typeParameter}, "Boolean");
}

bool LogicalBuilder::redirectArgument(uint32_t id, uint32_t argument, uint32_t parameter) {
    if (id >= m_program.functions.size()) {
        m_diag.error({}, "unknown logical function");
        return false;
    }
    auto& fn = m_program.functions[id];
    auto& decl = *fn.declaration;
    if (fn.dependency || !fn.body || !decl.isExprBody || fn.body->kind != AstExpr::Kind::Call || fn.body->candidates.empty() || argument >= fn.body->operands.size() || parameter >= decl.params.size() || !decl.body->callee ||
        decl.body->callee->kind != AstExpr::Kind::Ident || decl.body->trailingLambda || !std::ranges::all_of(fn.body->operands, [](auto& operand) { return operand.kind == AstExpr::Kind::Ident; })) {
        m_diag.error(fn.file, decl.loc, "expected a direct call with parameter operands in '" + decl.name + "'");
        return false;
    }
    auto& param = decl.params[parameter];
    auto& operand = fn.body->operands[argument];
    auto replacement = logicalParameterType(fn, param);
    if (replacement.resolution != operand.type.resolution || logicalTypeSpelling(replacement.spelling) != logicalTypeSpelling(operand.type.spelling) ||
        (replacement.resolution != Resolution::Parameter && replacement.resolution != Resolution::Known)) {
        m_diag.error(fn.file, operand.loc, "incompatible symbolic argument in '" + decl.name + "'");
        return false;
    }
    operand = SymbolicExpr{operand.loc, AstExpr::Kind::Ident, replacement, param.name};
    operand.localBinding = true;
    fn.body->synthesizedAst = buildLogicalAstExpr(*fn.body, decl.body ? decl.body->loc : decl.loc);
    m_program.edits[&decl] = id;
    ++m_program.revision;
    return true;
}

std::unique_ptr<HirExpr> TypeChecker::checkLogicalBody(const AstFuncDecl& decl, TypeId expected) {
    auto it = m_logical->edits.find(&decl);
    if (it == m_logical->edits.end())
        return checkExpr(*decl.body, expected, false);
    auto& body = m_logical->functions.at(it->second).body.value();
    if (body.kind == AstExpr::Kind::IntLit)
        return HirBuilder(m_types).integer(m_types.intType(), body.integer, body.loc);
    if (body.synthesizedAst)
        return checkExpr(*body.synthesizedAst, expected, false);
    auto tmpAst = buildLogicalAstExpr(body, decl.body ? decl.body->loc : decl.loc);
    return checkExpr(*tmpAst, expected, false);
}

HirModule TypeChecker::checkPasses(const std::vector<ModuleFileInput>& files, std::span<const LogicalPass> passes, const LogicalPass& restore, std::unique_ptr<TypeChecker>* outChecker, std::unique_ptr<LogicalProgram>* outProgram) {
    if (passes.empty() && !restore && outChecker == nullptr)
        return checkFiles(files);
    auto programPtr = std::make_unique<LogicalProgram>();
    LogicalProgram& program = *programPtr;
    HirModule mod;

    auto checker = std::make_unique<TypeChecker>(m_moduleName, m_sourceFile, m_diag);
    checker->m_sharedVerifyProbes = m_sharedVerifyProbes;
    LogicalBuilder builder(program, m_diag);
    if (restore) {
        // 先按声明身份恢复定义方的编辑，首次试检和真实实例化均不可读取旧模板。
        checker->prepareLogical(files, program, false, true);
        restore(program, mod, builder);
        if (m_diag.hasErrors())
            return mod;
        checker->m_logical = &program;
    }
    checker->m_observing = true;
    checker->checkLogicalInput(files, mod);
    if (m_diag.hasErrors())
        return mod;
    checker->prepareLogical(files, program);
    if (m_diag.hasErrors())
        return mod;
    auto associate = [&] {
        std::unordered_map<const AstFuncDecl*, LogicalFunction*> declarations;
        for (auto& f : program.functions) {
            f.instances.clear();
            f.slots.clear();
            f.bridges.clear();
            declarations.emplace(f.declaration, &f);
        }
        for (auto& [id, iface] : checker->m_interfaces) {
            for (auto& slot : iface.slots) {
                if (slot.kind != InterfaceSlotSpec::Kind::Method)
                    continue;
                const auto* method = checker->slotMethod(slot);
                auto it = declarations.find(method ? method->astDecl : nullptr);
                if (it != declarations.end())
                    it->second->slots.emplace_back(mod.types.get(id).typeHash, slot.slotIdx);
            }
        }
        for (auto& [id, decl] : checker->m_dispatchBridges)
            if (auto it = declarations.find(decl); it != declarations.end())
                it->second->bridges.push_back(id);
        for (auto& f : mod.functions) {
            auto it = declarations.find(checker->m_funcSigs.at(f.id).astDecl);
            if (it != declarations.end())
                it->second->instances.push_back(f.id);
        }
        auto resolve = [&](auto& self, SymbolicExpr& e) -> void {
            if (auto it = checker->m_facts.find(e.origin); it != checker->m_facts.end()) {
                auto& binding = it->second;
                if (mod.types.isValid(binding.type))
                    e.type = known(mod.types.nameOf(binding.type));
                if (auto target = declarations.find(binding.target); target != declarations.end()) {
                    e.target = static_cast<uint32_t>(target->second - program.functions.data());
                    e.candidates = {e.target};
                }
                if (binding.generic)
                    e.inferredArguments = binding.generic->arguments;
            }
            for (auto& operand : e.operands)
                self(self, operand);
        };
        for (auto& f : program.functions)
            if (f.body && f.declaration->typeParams.empty() && (!f.owner || f.owner->typeParams.empty()))
                resolve(resolve, *f.body);
    };
    associate();
    if (restore && program.revision) {
        materializeLayers(program, mod, m_diag);
        if (m_diag.hasErrors() || !verifyHir(mod, m_diag, {}, false))
            return mod;
    }
    for (auto& pass : passes) {
        auto before = program.revision;
        pass(program, mod, builder);
        if (m_diag.hasErrors())
            return mod;
        if (program.revision != before) {
            // 绑定和运行时类型需求可能沿调用链传递。丢弃整个检查上下文，按需重建，避免复用任何旧实例。
            mod = HirModule{};
            checker = std::make_unique<TypeChecker>(m_moduleName, m_sourceFile, m_diag);
            checker->m_sharedVerifyProbes = m_sharedVerifyProbes;

            checker->m_observing = true;
            checker->m_logical = &program;
            auto inputs = files;
            for (auto& generated : program.generated)
                inputs.push_back({m_moduleName, generated->functions.front().sourceFile, false, true, generated.get()});
            checker->checkLogicalInput(inputs, mod);
            if (m_diag.hasErrors())
                return mod;
            associate();
            materializeLayers(program, mod, m_diag);
            if (m_diag.hasErrors())
                return mod;
            for (auto& t : mod.templates) {
                t.revision = program.revision;
                for (auto id : t.instances)
                    mod.functions.at(id).instanceRevision = t.revision;
            }
        }
        if (!verifyHir(mod, m_diag, {}, false))
            return mod;
    }
    checker->finishHir(mod, nullptr);
    if (outChecker != nullptr) {
        if (outProgram != nullptr) {
            *outProgram = std::move(programPtr);
            checker->m_logical = outProgram->get();
        } else {
            checker->m_logical = nullptr;
        }
        *outChecker = std::move(checker);
    }
    return mod;
}
} // namespace yk
