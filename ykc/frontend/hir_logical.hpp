#pragma once
#include "frontend/hir.hpp"
#include "yaniko/plugin.h"
#include <functional>
#include <span>
#include <optional>
#include <unordered_set>

namespace yk {

// 依赖实参的结果没有可供降级的 TypeId。保留候选声明身份，不能把某个实例的绑定当成模板绑定。
enum class Resolution {
    Known,
    Parameter,
    Dependent,
    PendingDiagnostic
};
struct SymbolicType {
    Resolution resolution = Resolution::Dependent;
    AstTypeName spelling;
    std::string identity;
};
struct SymbolicExpr {
    SourceLoc loc;
    AstExpr::Kind kind;
    SymbolicType type;
    std::string name;
    std::vector<uint32_t> candidates;
    std::vector<SymbolicExpr> operands;
    std::vector<AstTypeName> typeArgs;
    uint64_t integer = 0;
    std::string stringValue;
    double floating = 0;
    BinaryOp binaryOp = BinaryOp::Add;
    UnaryOp unaryOp = UnaryOp::Plus;
    std::vector<std::string> argumentNames;
    std::vector<bool> spreads;
    const AstExpr* origin = nullptr;
    uint32_t target = INVALID_LIR_ID;
    std::vector<TypeId> inferredArguments;
    std::vector<std::string> argumentKeys;
    bool localBinding = false;
    std::string boundGlobal;
    std::shared_ptr<AstExpr> synthesizedAst;
};
struct LogicalType {
    const AstTypeDecl* declaration;
    std::string file;
    bool dependency;
    std::vector<uint32_t> methods;
    std::vector<HirAnnotation> annotations;
    const AstTypeDecl* owner = nullptr;
    std::string moduleName, namespaceName;
};
struct BuiltExpr {
    YkBuildOp op;
    int32_t index;
    uint32_t target;
    std::string type;
    std::vector<BuiltExpr> operands;
};
struct BodyEdit {
    YkBodyOp op;
    BuiltExpr value;
    std::optional<BuiltExpr> condition;
    std::string source;
};
inline bool visibleInPublicInline(AstVisibility visibility, bool published) {
    return visibility == AstVisibility::Public || (visibility == AstVisibility::Internal && published);
}

struct LogicalFunction {
    const AstFuncDecl* declaration;
    const AstTypeDecl* owner;
    std::string file;
    bool dependency;
    std::optional<SymbolicExpr> body;
    std::vector<HirAnnotation> annotations;
    std::vector<std::vector<HirAnnotation>> parameterAnnotations;
    std::vector<uint32_t> instances;
    std::vector<BodyEdit> layers;
    uint32_t provider = INVALID_LIR_ID;
    bool propagate = false;
    std::string moduleName, namespaceName;
    std::string key;
    bool published = false;
    bool privateDependency = false;
    std::vector<std::pair<uint64_t, uint32_t>> slots;
    std::vector<uint32_t> bridges;
};
std::string logicalTypeSpelling(const AstTypeName& type);
Resolution declaredResolution(const LogicalFunction& fn, const AstTypeName& type);
SymbolicType logicalParameterType(const LogicalFunction& fn, const AstParam& param);
struct LogicalEdit {
    enum class Kind {
        ReturnInteger,
        TestParameter
    };
    Kind kind;
    uint32_t parameter = 0;
    uint32_t typeParameter = 0;
    int32_t value = 0;
};
struct LogicalProgram {
    std::unordered_map<const AstFuncDecl*, uint32_t> index;
    std::vector<LogicalFunction> functions;
    std::vector<LogicalType> types;
    bool hasProvider(const AstFuncDecl* decl) const {
        auto it = index.find(decl);
        return it != index.end() && functions.at(it->second).provider != INVALID_LIR_ID;
    }
    std::unordered_map<const AstFuncDecl*, uint32_t> edits;
    std::unordered_set<const AstFuncDecl*> replacedBodies;
    uint32_t revision = 0;
    std::vector<std::unique_ptr<AstModule>> generated;
};

// 在检查普通函数时按表达式身份记录绑定。符号化模板不能套用某次特化的结果。
struct CheckedBinding {
    TypeId type;
    const AstFuncDecl* target;
    std::shared_ptr<const HirGenericCall> generic;
};

class LogicalBuilder {
public:
    LogicalBuilder(LogicalProgram& program, DiagnosticEngine& diag) : m_program(program), m_diag(diag) {}
    uint32_t declareUnit(const std::string& name);
    void restore(uint32_t id, const SymbolicExpr& replacement);
    bool install(uint32_t id, BodyEdit edit);
    void prepend(uint32_t id, uint32_t provider, bool propagate);
    bool returnInteger(uint32_t id, int32_t value);
    bool testParameter(uint32_t id, uint32_t parameter, uint32_t typeParameter);
    bool redirectArgument(uint32_t id, uint32_t argument, uint32_t parameter);

private:
    bool replace(uint32_t id, LogicalEdit edit, const std::string& result);
    LogicalProgram& m_program;
    DiagnosticEngine& m_diag;
};
void materializeLayers(const LogicalProgram& program, HirModule& mod, DiagnosticEngine& diag);
using LogicalPass = std::function<void(const LogicalProgram&, const HirModule&, LogicalBuilder&)>;
} // namespace yk
