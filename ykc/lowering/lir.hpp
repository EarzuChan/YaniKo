#pragma once

#include "common/diagnostic.hpp"
#include "common/types.hpp"

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace yk {

enum class LirOp : uint8_t {
    ConstInt,
    ConstFloat,
    ConstBool,
    ConstChar,
    ConstString,
    ZeroInit,
    Copy,
    LoadGlobal,
    StoreGlobal,
    Neg,
    Not,
    Inv,
    Add,
    Sub,
    Mul,
    Div,
    Rem,
    BitAnd,
    BitOr,
    BitXor,
    Shl,
    Shr,
    Ushr,
    Eq,
    Ne,
    Lt,
    Le,
    Gt,
    Ge,
    NumCast,
    CharFromInt,
    CharCode,
    CharAddInt,
    CharSubInt,
    CharSubChar,
    FloatToBits,
    FloatFromBits,
    StrLen,
    StrConcat,
    StrEq,
    StrHash,
    StrTrimIndent,
    StrDecodeNext,
    FmtScalar,
    HashScalar,
    FieldGet,
    FieldSet,
    ClassAlloc,
    ClassFieldGet,
    ClassFieldSet,
    GetSingleton,
    RefEq,
    RefNe,
    DefaultToString,
    ObjIdentityHash,
    AnyToString,
    AnyHash,
    AnyEq,
    VCall,
    BoundsCheck,
    ArrayGet,
    ArraySet,
    RangeMake,
    RangeSetStep,
    RangeContains,
    RangeStart,
    RangeEnd,
    RangeStepVal,
    RangeIsDown,
    RangeIsEmpty,
    Panic,
    Call,
    CallImport,
    IsInstance,
    CastRef,
    MakeWitness,
    DeriveWitnessNullable,
    IsInstanceWitness,
    CastRefWitness,
    NullableGetHas,
    NullableGetVal,
    NullableSetVal,
    NullableSetNull,
    EnumGetTag,
    EnumSetTag,
    EnumFieldGet,
    EnumFieldSet,
    PanicNullAssert,
    PanicCastNull,
    PanicLateinit,
    ClosureNew,
    CallClosure,
    RawArrayNew,
    RawArrayLen,
    RawArrayGet,
    RawArraySet,
    RawArrayCopy,
    RawArrayClear,
    HeapOffField,
    HeapOffIndex,
    HeapOffRawElem,
    HeapOffGet,
    HeapOffSet,
    HeapOffZero,
    GlobalBeginInit,
    GlobalFinishInit,
    CallbackAlloc,
    GlobalIsReady,
    // 对象守卫：lhs 为对象，immSubKind 为守卫种类（1 = 成员，2 = 字段），immStr 为成员显示名
    ObjGuard,
    // 构造边界：lhs 为正在构造的对象
    CtorEnter,
    CtorLeave
};

struct LirInst {
    LirOp op = LirOp::ConstInt;
    SourceLoc loc;
    TypeId type = INVALID_TYPE_ID;
    TypeId srcType = INVALID_TYPE_ID;
    uint32_t dst = INVALID_LIR_ID;
    uint32_t lhs = INVALID_LIR_ID;
    uint32_t rhs = INVALID_LIR_ID;
    uint64_t immU64 = 0;
    double immF64 = 0.0;
    bool immBool = false;
    uint32_t immChar = 0;
    uint8_t immSubKind = 0; // RangeMake: 0=.., 1=..<, 2=downTo
    std::string immStr;
    uint32_t targetId = INVALID_LIR_ID;
    bool firstArgMutatingRef = false;
    std::vector<uint32_t> args;
};

struct LirTerm {
    enum class Kind : uint8_t {
        Jump,
        Branch,
        Return,
        Unreachable
    };

    Kind kind = Kind::Unreachable;
    SourceLoc loc;
    uint32_t targetTrue = INVALID_LIR_ID;
    uint32_t targetFalse = INVALID_LIR_ID;
    uint32_t valueLocal = INVALID_LIR_ID;
    bool hasReturnValue = false;
};

struct LirBlock {
    uint32_t id = 0;
    std::string label;
    std::vector<LirInst> insts;
    LirTerm term;
};

struct LirLocal {
    uint32_t id = 0;
    TypeId type = INVALID_TYPE_ID;
    std::string name;
    bool isParam = false;
    bool isMutatingThis = false;
};

struct LirGlobal {
    uint32_t id = 0;
    TypeId type = INVALID_TYPE_ID;
    uint32_t explicitAlign = 0;
    std::string name;
    bool isVal = true;
    bool isLateinit = false;
    bool isNative = false;
    bool isPrivate = false;
    bool migUnproven = false;
    std::string nativeName;
    std::string migPrimaryKey;
    std::string migFallbackKey;
    std::string migTypeKey;
    uint64_t migLayoutHash = 0;
};

struct LirTypeMigrationMeta {
    uint8_t migKind = 0;
    uint8_t migFlags = 0;
    std::string primaryKey;
    std::string fallbackKey;
    uint64_t layoutHash = 0;
    // 声明该类型的模块（下游特化的上游泛型类型记为上游模块）与空间内表示哈希（D11，不参与核对的类型为 0）
    std::string declModule;
    uint64_t repHash = 0;
    // 当拆分泛型实例含依赖具体擦除实参的推断字段时，附加实例级表示键与哈希以避免兄弟实例误冲突
    uint64_t instRepKeyHash = 0;
    uint64_t instRepHash = 0;
    std::string instRepName;
    uint64_t migSelfBodyHash = 0;
    uint64_t migOuterBodyHash = 0;
};

struct LirFunction {
    uint32_t id = 0;
    std::string name;
    std::string sourceFile;
    TypeId returnType = INVALID_TYPE_ID;
    std::vector<TypeId> paramTypes;
    bool firstParamIsMutatingRef = false;
    std::vector<LirLocal> locals;
    std::vector<LirBlock> blocks;
    bool isInit = false;
    bool isPrelude = false;
    bool isNative = false;
    std::string nativeName;
    bool isExternal = false;
    std::string externalDll;
    std::string externalSymbol;
    std::vector<ExternalParamMode> externalParamModes;
    bool isStructMethod = false;
    bool isCtor = false;
    bool isClosureEntry = false;
    bool isTestEntry = false;
    bool isExported = false;
    bool isImported = false;
    std::string ownerNamespace;
    std::string exportSymbolKey;
    std::string closureTypeSig;
    std::string importModule;
    uint64_t sigHash = 0;
    uint32_t importIndex = INVALID_LIR_ID;
    uint32_t declLine = 1;
    uint8_t migClosureKind = 0;
    bool migAmbigCapture = false;
    bool migUnproven = false;
    bool migUnprovenBody = false;
    std::string migPrimaryKey;
    std::string migFallbackKey;
    uint64_t migCallSigHash = 0;
    uint64_t migVSlotSigHash = 0;
    TypeId migClosureEnvType = INVALID_TYPE_ID;
    uint64_t migClosureEnvLayoutHash = 0;
    TypeId migOwnerType = INVALID_TYPE_ID;
    uint64_t migSelfBodyHash = 0;
    uint64_t migOuterBodyHash = 0;
};

struct LirImportFunc {
    uint32_t importIndex = 0;
    uint32_t funcId = 0;
    std::string moduleName;
    std::string symbolKey;
    uint64_t sigHash = 0;
};

struct LirContractEntry {
    std::string moduleName;
    std::string key;
    uint64_t hash = 0;
};

struct LirSingleton {
    uint32_t id = 0;
    TypeId type = INVALID_TYPE_ID;
    std::string name;
    uint32_t initFuncId = INVALID_LIR_ID;
    std::string migPrimaryKey;
    std::string migFallbackKey;
};

struct LirModule {
    std::string moduleName;
    std::string sourceFile;
    TypeTable types;
    std::vector<LirGlobal> globals;
    std::vector<LirFunction> functions;
    std::vector<LirSingleton> singletons;
    std::vector<LirImportFunc> imports;
    std::vector<std::string> requiredDepModules;
    std::vector<LirContractEntry> exportedTypeContracts;
    std::vector<LirContractEntry> importedTypeContracts;
    std::vector<LirContractEntry> exportedBodyContracts;
    std::vector<LirContractEntry> importedBodyContracts;
    std::vector<HostTypeContract> hostTypeContracts;
    std::vector<HostValueArrayDesc> valueArrayDescs;
    std::vector<HostNativeReq> nativeRequirements;
    std::vector<HostExportFuncContract> hostExportFuncs;
    std::vector<LirTypeMigrationMeta> typeMigrationMetas;
    int32_t initFuncIndex = -1;
    int32_t mainFuncIndex = -1;
};

std::string dumpLir(const LirModule& mod);

} // namespace yk
