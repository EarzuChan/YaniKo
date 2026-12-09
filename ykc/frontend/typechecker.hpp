#pragma once

#include "common/diagnostic.hpp"
#include "frontend/ast.hpp"
#include "frontend/hir.hpp"

#include <string>
#include <unordered_map>
#include <vector>

namespace yk {

class TypeChecker {
public:
    TypeChecker(std::string moduleName, std::string sourceFile, DiagnosticEngine& diag);

    HirModule check(const AstModule& userAst);

private:
    struct LocalBinding {
        uint32_t id = 0;
        bool isParam = false;
        bool isVal = true;
        TypeId type = INVALID_TYPE_ID;
        bool isLocalFuncCapture = false;
    };

    struct GlobalInfo {
        uint32_t id = 0;
        bool isVal = true;
        bool isConst = false;
        AstVisibility visibility = AstVisibility::Internal;
        TypeId type = INVALID_TYPE_ID;
        bool initialized = false;
        bool checking = false;
        SourceLoc loc;
    };

    struct ConstVal {
        enum class Kind : uint8_t {
            None = 0,
            Int,
            Float,
            Bool,
            Char,
            String
        };
        Kind kind = Kind::None;
        TypeId type = INVALID_TYPE_ID;
        uint64_t intBits = 0;
        double floatVal = 0.0;
        bool boolVal = false;
        uint32_t charVal = 0;
        std::string strVal;
    };

    struct FuncSig {
        uint32_t id = 0;
        std::string name;
        std::string sourceFile;
        AstVisibility visibility = AstVisibility::Internal;
        bool isPrelude = false;
        bool isBuiltin = false;
        bool isNative = false;
        std::string nativeName;
        bool isMutating = false;
        bool isOperator = false;
        bool isInfix = false;
        bool isStructMethod = false;
        bool isCtor = false;
        TypeId ownerStructType = INVALID_TYPE_ID;
        std::vector<std::string> paramNames;
        std::vector<TypeId> paramTypes;
        std::vector<const AstExpr*> paramDefaults;
        TypeId returnType = INVALID_TYPE_ID;
        bool returnTypeKnown = false;
        bool checking = false;
        SourceLoc loc;
        const AstFuncDecl* astDecl = nullptr;
    };

    struct StructMeta {
        TypeId typeId = INVALID_TYPE_ID;
        size_t astIndex = 0;
        AstVisibility visibility = AstVisibility::Internal;
        bool isData = false;
        bool hasPrimaryCtor = false;
        uint32_t primaryCtorFuncId = INVALID_LIR_ID;
        std::vector<uint32_t> secondaryCtorFuncIds;
        std::unordered_map<std::string, uint32_t> fieldIndexByName;
        std::unordered_map<std::string, std::vector<uint32_t>> methodOverloads;
        uint32_t equalsFuncId = INVALID_LIR_ID;
        uint32_t hashCodeFuncId = INVALID_LIR_ID;
        uint32_t toStringFuncId = INVALID_LIR_ID;
        std::vector<uint32_t> componentFuncIds;
        size_t primaryParamCount = 0;
        std::vector<bool> primaryParamIsField;
    };

    struct LocalFuncInfo {
        uint32_t id = 0;
        std::string name;
        std::vector<std::string> paramNames;
        std::vector<TypeId> paramTypes;
        std::vector<const AstExpr*> paramDefaults;
        TypeId returnType = INVALID_TYPE_ID;
        bool returnTypeKnown = false;
        bool isChecking = false;
        size_t barrierScopeDepth = 0;
        uint32_t nextLocalId = 0;
        std::vector<HirCapture> captures;
        std::unordered_map<uint64_t, uint32_t> outerKeyToCaptureId;
        HirFunction* hirFunc = nullptr;
    };

    struct ActiveLocalFuncCtx {
        uint32_t localFuncId = 0;
        size_t barrierScopeDepth = 0;
    };

    struct LoopCtx {
        uint32_t loopId = 0;
        std::string label;
    };

    struct FuncCheckState {
        std::vector<std::unordered_map<std::string, LocalBinding>> scopes;
        std::vector<std::unordered_map<std::string, std::vector<uint32_t>>> localFuncScopes;
        uint32_t nextLocalId = 0;
        TypeId currentReturnType = INVALID_TYPE_ID;
        TypeId currentStructType = INVALID_TYPE_ID;
        bool inStructMutating = false;
        bool inStructCtorOrInit = false;
        uint32_t ctorSelfLocalId = INVALID_LIR_ID;
        bool inGlobalInit = false;
        std::vector<ActiveLocalFuncCtx> activeLocalFuncs;
        std::vector<LoopCtx> loops;
        int deferDepth = 0;
        std::vector<size_t> deferLoopBases;
    };

    void diagError(const std::string& file, const SourceLoc& loc, std::string msg);

    TypeId resolveTypeName(const AstTypeName& tn, const std::string& file);
    uint32_t parseAlignAnnotation(const std::vector<AstAnnotation>& anns, const std::string& file);
    bool evalConstExpr(const AstExpr& expr, TypeId expectedType, ConstVal& out, const std::string& file);
    bool checkNoStructCycles();
    bool dfsStructCycle(TypeId cur, std::unordered_map<TypeId, int>& state, const std::string& file, const SourceLoc& loc);

    void collectAndCheckStructs(HirModule& mod);
    void synthesizeStructSpecialMembers(StructMeta& meta, HirModule& mod);
    void checkGlobal(const AstGlobalVarDecl& astGlobal, uint32_t globalId, const std::string& file, HirModule& mod);
    void checkFunction(uint32_t funcId, HirModule& mod);
    void checkStructPrimaryCtor(StructMeta& meta, HirModule& mod);
    void checkStructSecondaryCtor(StructMeta& meta, size_t secIdx, uint32_t funcId, HirModule& mod);

    std::unique_ptr<HirExpr> checkExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition);
    std::unique_ptr<HirExpr> checkBlock(const AstExpr& blockExpr, TypeId expectedType, bool isStmtPosition);
    std::unique_ptr<HirExpr> checkWhenExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition);
    std::unique_ptr<HirExpr> checkCallExpr(const AstExpr& expr, TypeId expectedType);
    std::unique_ptr<HirExpr> checkBuiltinPrint(const AstExpr& expr, bool isPrintln);
    std::unique_ptr<HirExpr> checkInlineArrayCtor(const AstExpr& expr, TypeId expectedType);
    std::unique_ptr<HirExpr> checkInlineArrayOf(const AstExpr& expr, TypeId expectedType);
    std::unique_ptr<HirStmt> checkStmt(const AstStmt& stmt);
    std::unique_ptr<HirStmt> checkLocalFuncStmt(const AstFuncDecl& decl);
    bool checkLValue(const AstExpr& expr, HirLValue& out, bool requireWritable, std::string& outErrReason);
    bool isWritableLValue(const AstExpr& expr, std::string& outErrReason);

    int matchOverload(const std::vector<uint32_t>& candidates, const std::vector<AstCallArg>& callArgs, const std::vector<TypeId>* precheckedArgTypes, uint32_t& outMatchedId, std::vector<uint32_t>& outEvalOrderParamIdx,
                      const SourceLoc& callLoc, const std::string& funcDisplayName);
    bool checkLiteralFitsType(const AstExpr& litExpr, TypeId targetType, uint64_t& outBits, std::string& outErr);
    int scoreLiteralSpecificity(const AstExpr& expr, TypeId candidateParamType) const;
    std::vector<HirCallArgInit> checkAndOrderCallArgs(const std::vector<AstCallArg>& callArgs, const std::vector<TypeId>& paramTypes, const std::vector<std::string>& paramNames, const std::vector<const AstExpr*>& paramDefaults,
                                                      bool isCallSiteExprs);
    std::unique_ptr<HirExpr> cloneWithParamSubstitution(const AstExpr& defaultAst, TypeId expectedType, const std::vector<TypeId>& paramTypes, const std::vector<std::string>& paramNames);
    std::unique_ptr<HirExpr> checkDefaultExprImpl(const AstExpr& expr, TypeId expectedType, const std::vector<TypeId>& paramTypes, const std::vector<std::string>& paramNames, size_t maxParamIdx);

    uint32_t allocLocalId();
    void pushScope();
    void popScope();
    bool declareLocal(const std::string& name, LocalBinding binding, const SourceLoc& loc);
    const LocalBinding* lookupLocal(const std::string& name, bool* outCrossedLocalFunc = nullptr, uint32_t* outCapturedId = nullptr);
    const LocalFuncInfo* lookupLocalFunc(const std::string& name) const;
    const std::vector<uint32_t>* lookupLocalFuncOverloads(const std::string& name) const;
    const GlobalInfo* lookupGlobal(const std::string& name) const;
    bool lookupBoundaryConstant(const std::string& typeName, const std::string& memberName, ConstVal& outVal) const;
    uint32_t nextLoopId();

    bool exprAlwaysDiverges(const HirExpr& expr) const;
    bool stmtAlwaysDiverges(const HirStmt& stmt) const;

    std::string m_moduleName;
    std::string m_sourceFile;
    std::string m_currentFile;
    DiagnosticEngine& m_diag;
    TypeTable m_types;

    AstModule m_preludeAst;
    std::vector<const AstGlobalVarDecl*> m_allGlobals;
    std::vector<const AstStructDecl*> m_allStructs;
    std::vector<const AstFuncDecl*> m_allFuncs;
    std::vector<std::string> m_globalFiles;
    std::vector<std::string> m_structFiles;
    std::vector<std::string> m_funcFiles;

    std::unordered_map<std::string, GlobalInfo> m_globals;
    std::unordered_map<std::string, ConstVal> m_constVals;
    std::unordered_map<std::string, std::vector<uint32_t>> m_funcOverloads;
    std::vector<FuncSig> m_funcSigs;
    std::vector<bool> m_funcChecked;

    std::unordered_map<std::string, TypeId> m_structByName;
    std::unordered_map<TypeId, StructMeta> m_structs;
    std::vector<TypeId> m_structOrder;

    std::vector<std::unique_ptr<LocalFuncInfo>> m_localFuncs;
    uint32_t m_nextLocalFuncId = 0;
    uint32_t m_nextLoopId = 1;

    HirModule* m_hirMod = nullptr;
    FuncCheckState m_state;
};

} // namespace yk
