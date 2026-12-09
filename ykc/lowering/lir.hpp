#pragma once

#include "common/diagnostic.hpp"
#include "common/types.hpp"

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace yk {

constexpr uint32_t INVALID_LIR_ID = std::numeric_limits<uint32_t>::max();

enum class LirOp : uint8_t {
    ConstInt,
    ConstBool,
    Copy,
    LoadGlobal,
    StoreGlobal,
    NegI32,
    NotBool,
    AddI32,
    SubI32,
    MulI32,
    DivI32,
    RemI32,
    EqI32,
    NeI32,
    LtI32,
    LeI32,
    GtI32,
    GeI32,
    EqBool,
    NeBool,
    Call,
    BuiltinPrintlnInt
};

struct LirInst {
    LirOp op = LirOp::ConstInt;
    SourceLoc loc;
    uint32_t dst = INVALID_LIR_ID;
    uint32_t lhs = INVALID_LIR_ID;
    uint32_t rhs = INVALID_LIR_ID;
    int32_t immInt = 0;
    bool immBool = false;
    uint32_t targetId = INVALID_LIR_ID;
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
};

struct LirGlobal {
    uint32_t id = 0;
    TypeId type = INVALID_TYPE_ID;
    std::string name;
};

struct LirFunction {
    uint32_t id = 0;
    std::string name;
    TypeId returnType = INVALID_TYPE_ID;
    std::vector<TypeId> paramTypes;
    std::vector<LirLocal> locals;
    std::vector<LirBlock> blocks;
    bool isInit = false;
    uint32_t declLine = 1;
};

struct LirModule {
    std::string moduleName;
    std::string sourceFile;
    TypeTable types;
    std::vector<LirGlobal> globals;
    std::vector<LirFunction> functions;
    int32_t initFuncIndex = -1;
    int32_t mainFuncIndex = -1;
};

std::string dumpLir(const LirModule& mod);

} // namespace yk
