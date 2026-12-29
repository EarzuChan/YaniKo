#pragma once

#include "common/diagnostic.hpp"
#include "common/types.hpp"

#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <tuple>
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
    ComposeContext,
    OwnerContext,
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

// 只按实际指令访问区分整写与读改写。用于跨语句求值、寄存器改号和活跃分析
enum class LocalAccess {
    Write,
    Read,
    Update
};

// 先列纯定义，便于逆向数据流计算时先杀死旧值、再登记输入
template <class Inst, class Visitor> void visitLirLocals(Inst& inst, Visitor&& visit) {
    auto field = [&](auto& local, LocalAccess access) {
        if (local != INVALID_LIR_ID)
            visit(local, access);
    };
    bool partial = inst.op == LirOp::HeapOffIndex || (inst.op == LirOp::HeapOffField && inst.immSubKind != 1u) || (inst.op == LirOp::EnumSetTag && !inst.immBool);
    field(inst.dst, partial ? LocalAccess::Update : LocalAccess::Write);
    if (inst.op == LirOp::StrDecodeNext)
        field(inst.targetId, LocalAccess::Write);
    bool updateBase = inst.op == LirOp::FieldSet || inst.op == LirOp::ArraySet || inst.op == LirOp::EnumFieldSet;
    field(inst.lhs, updateBase ? LocalAccess::Update : LocalAccess::Read);
    field(inst.rhs, inst.op == LirOp::StrDecodeNext ? LocalAccess::Update : LocalAccess::Read);
    for (size_t i = 0; i < inst.args.size(); ++i)
        field(inst.args[i], i == 0 && inst.firstArgMutatingRef ? LocalAccess::Update : LocalAccess::Read);
}

struct LirTerm {
    enum class Kind : uint8_t {
        Jump,
        Branch,
        Return,
        Unreachable,
        // 块尾调用的同步返回与恢复共用 targetTrue，取消沿 targetFalse 退出
        Suspend,
        Cancel
    };

    Kind kind = Kind::Unreachable;
    SourceLoc loc;
    uint32_t targetTrue = INVALID_LIR_ID;
    uint32_t targetFalse = INVALID_LIR_ID;
    uint32_t valueLocal = INVALID_LIR_ID;
    bool hasReturnValue = false;
    uint32_t coroState = 0;
};

struct LirBlock {
    uint32_t id = 0;
    std::string label;
    std::vector<LirInst> insts;
    LirTerm term;
    std::vector<std::string> embeddedModules;
};

struct LirLocal {
    uint32_t id = 0;
    TypeId type = INVALID_TYPE_ID;
    std::string name;
    bool isParam = false;
    bool isMutatingThis = false;
    bool mutableBinding = false;
    uint32_t snapshotOf = INVALID_LIR_ID;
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

struct LirCoroSlot {
    uint32_t local;
    uint32_t offset;
};

struct LirCoroRead {
    uint32_t index;
    enum class Kind : uint8_t {
        Global = 0,
        Singleton = 1,
        Import = 2,
        Module = 3, // requiredDepModules 下标
        Dispatch = 4 // 仅通过不可变全局接收者调用指定虚槽
    } kind;
    uint64_t ifaceId = 0;
    uint16_t method = 0;

    bool operator<(const LirCoroRead& rhs) const {
        return std::tie(kind, index, ifaceId, method) < std::tie(rhs.kind, rhs.index, rhs.ifaceId, rhs.method);
    }
};

// 状态号自 1 起，调用位置、结果局部与两条边只记录在所属基本块
struct LirCoroState {
    uint32_t block;
    uint32_t payloadSize = 0;
    uint32_t payloadAlign = 1;
    uint32_t resultOffset = 0;
    std::vector<LirCoroSlot> slots;
    std::vector<std::string> dependencies;
    std::vector<LirCoroRead> reads;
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
    bool isSuspend = false;
    std::vector<LirCoroState> coroStates;
    bool isInit = false;
    bool isPrelude = false;
    bool isNative = false;
    uint32_t nativeIndex = INVALID_LIR_ID; // 本模块 nativeRequirements 的下标，导入项不占本地槽
    bool isExternal = false;
    std::string externalDll;
    std::string externalSymbol;
    std::vector<ExternalParamMode> externalParamModes;
    bool isStructMethod = false;
    bool keepsReceiverLocal = false;
    bool isCtor = false;
    bool isClosureEntry = false;
    bool isTestEntry = false;
    bool isExported = false;
    bool isImported = false;
    std::string ownerNamespace;
    std::string exportSymbolKey;
    std::string closureTypeSig;
    std::string declarationModule;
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
    // 其他模块的恢复或清理路径可能经导入、闭包和动态分派进入本模块的普通函数
    std::map<uint32_t, std::vector<LirCoroRead>> coroReads;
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

void finalizeCoroutineStates(LirModule& mod);
std::string dumpLir(const LirModule& mod);

} // namespace yk
