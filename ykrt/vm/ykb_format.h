#ifndef YKRT_VM_YKB_FORMAT_H
#define YKRT_VM_YKB_FORMAT_H

#include "yaniko/aot.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* .ykb 魔数（m1.md：文件开头四字节 0D 00 07 21） */
#define YK_YKB_MAGIC_0 0x0Du
#define YK_YKB_MAGIC_1 0x00u
#define YK_YKB_MAGIC_2 0x07u
#define YK_YKB_MAGIC_3 0x21u

#define YK_YKB_FORMAT_MAJOR YK_BYTECODE_MAJOR_VERSION
/* 16.0 统一可见性、密封层次契约与底类型存储 */
/* 15.0 允许挂起入口，入口与其他函数共用挂起标记和恢复契约 */
#define YK_YKB_FORMAT_MINOR 0u

/* 对象守卫种类：成员核验构造与来源状态，字段只核验构造状态 */
#define YK_OBJ_GUARD_MEMBER 1u
#define YK_OBJ_GUARD_FIELD 2u
#define YK_OBJ_GUARD_NO_LABEL 0xFFFFFFFFu

typedef enum YkYkbTypeMigKind {
    YK_YKB_TMIG_STRUCTURAL = 0,
    YK_YKB_TMIG_NOMINAL = 1,
    YK_YKB_TMIG_VAR_BOX = 2,
    YK_YKB_TMIG_SAM_WRAPPER = 3,
    YK_YKB_TMIG_ANON_OBJECT = 4,
    YK_YKB_TMIG_CLOSURE_ENV = 5,
    YK_YKB_TMIG_LOCAL_NOMINAL = 6
} YkYkbTypeMigKind;

typedef enum YkYkbFuncMigKind {
    YK_YKB_FN_NORMAL = 0,
    YK_YKB_FN_FREF_ADAPTER = 1,
    YK_YKB_FN_LAMBDA = 2,
    YK_YKB_FN_LOCAL = 3
} YkYkbFuncMigKind;

#define YK_YKB_GFLAG_IS_VAL (1u << 0)
#define YK_YKB_GFLAG_IS_LATEINIT (1u << 1)
#define YK_YKB_GFLAG_IS_NATIVE_VAL (1u << 2)
#define YK_YKB_GFLAG_IS_PRIVATE (1u << 3)
#define YK_YKB_GFLAG_UNPROVEN_CONTRACT (1u << 4)

/* 类型表中的可选字段，依次写入两个 64 位相等性字段，基表在字段与接口列表之后 */
#define YK_YKB_TYPE_BASE_VTABLE (1u << 0)
#define YK_YKB_TYPE_EQUALITY_KEY (1u << 1)
#define YK_YKB_TYPE_EQUALITY_MASK (1u << 2)
#define YK_YKB_TYPE_FLAGS (YK_YKB_TYPE_BASE_VTABLE | YK_YKB_TYPE_EQUALITY_KEY | YK_YKB_TYPE_EQUALITY_MASK)

#define YK_YKB_TFLAG_AMBIG_CAPTURE (1u << 0)
#define YK_YKB_TFLAG_UNPROVEN_CONTRACT (1u << 1)

#define YK_YKB_FFLAG_IS_IMPORTED (1u << 0)
#define YK_YKB_FFLAG_IS_PRELUDE (1u << 1)
#define YK_YKB_FFLAG_AMBIG_CAPTURE (1u << 2)
#define YK_YKB_FFLAG_UNPROVEN_CONTRACT (1u << 3)
#define YK_YKB_FFLAG_UNPROVEN_BODY (1u << 4)
#define YK_YKB_FFLAG_IS_SUSPEND (1u << 5)
#define YK_YKB_FFLAG_KEEPS_RECEIVER_LOCAL (1u << 6)
#define YK_YKB_FFLAGS (YK_YKB_FFLAG_IS_IMPORTED | YK_YKB_FFLAG_IS_PRELUDE | YK_YKB_FFLAG_AMBIG_CAPTURE | YK_YKB_FFLAG_UNPROVEN_CONTRACT | YK_YKB_FFLAG_UNPROVEN_BODY | YK_YKB_FFLAG_IS_SUSPEND | YK_YKB_FFLAG_KEEPS_RECEIVER_LOCAL)

typedef enum YkVmExtParamMode {
    YK_EXT_PARAM_VALUE = 0,
    YK_EXT_PARAM_PTR = 1,
    YK_EXT_PARAM_MUT_PTR = 2,
    YK_EXT_PARAM_WSTR = 3,
    YK_EXT_PARAM_CSTR = 4,
    YK_EXT_PARAM_PTR_ARRAY = 5,
    YK_EXT_PARAM_MUT_PTR_ARRAY = 6,
    YK_EXT_PARAM_PTR_SLICE = 7,
    YK_EXT_PARAM_MUT_PTR_SLICE = 8
} YkVmExtParamMode;

/* 指令子操作数类型（放在 [8..15] 位 subop 槽位） */
typedef enum YkVmSubType {
    YK_STY_NONE = 0,
    YK_STY_BOOL = 1,
    YK_STY_I8 = 2,
    YK_STY_I16 = 3,
    YK_STY_I32 = 4,
    YK_STY_I64 = 5,
    YK_STY_U8 = 6,
    YK_STY_U16 = 7,
    YK_STY_U32 = 8,
    YK_STY_U64 = 9,
    YK_STY_F32 = 10,
    YK_STY_F64 = 11,
    YK_STY_CHAR = 12,
    YK_STY_STR = 13,
    YK_STY_UNIT = 14,
    YK_STY_AGG = 15,
    YK_STY_REF = 16
} YkVmSubType;

/* 64 位定长指令格式：[48..63]=c | [32..47]=b | [16..31]=a | [8..15]=subop | [0..7]=op */
typedef enum YkOpcode {
    YK_OP_NOP = 0,
    YK_OP_CONST_IMM32,
    YK_OP_CONST_POOL,
    YK_OP_ZERO_AGG,
    YK_OP_MOV,
    YK_OP_MOV_PTR,
    YK_OP_LOAD_GLOBAL,
    YK_OP_STORE_GLOBAL,
    YK_OP_NEG,
    YK_OP_NOT,
    YK_OP_INV,
    YK_OP_ADD,
    YK_OP_SUB,
    YK_OP_MUL,
    YK_OP_DIV,
    YK_OP_REM,
    YK_OP_BAND,
    YK_OP_BOR,
    YK_OP_BXOR,
    YK_OP_SHL,
    YK_OP_SHR,
    YK_OP_USHR,
    YK_OP_EQ,
    YK_OP_NE,
    YK_OP_LT,
    YK_OP_LE,
    YK_OP_GT,
    YK_OP_GE,
    YK_OP_NUM_CAST,
    YK_OP_CHAR_FROM_INT,
    YK_OP_CHAR_CODE,
    YK_OP_CHAR_ADD_INT,
    YK_OP_CHAR_SUB_INT,
    YK_OP_CHAR_SUB_CHAR,
    YK_OP_STR_LEN,
    YK_OP_STR_CONCAT,
    YK_OP_STR_EQ,
    YK_OP_STR_HASH,
    YK_OP_STR_TRIM_INDENT,
    YK_OP_STR_DECODE_NEXT,
    YK_OP_FMT_SCALAR,
    YK_OP_HASH_SCALAR,
    YK_OP_FIELD_GET,
    YK_OP_FIELD_SET,
    YK_OP_CLASS_ALLOC,
    YK_OP_CLASS_FIELD_GET,
    YK_OP_CLASS_FIELD_SET,
    YK_OP_GET_SINGLETON,
    YK_OP_REF_EQ,
    YK_OP_REF_NE,
    YK_OP_DEFAULT_TO_STR,
    YK_OP_OBJ_ID_HASH,
    YK_OP_ANY_TO_STR,
    YK_OP_ANY_HASH,
    YK_OP_ANY_EQ,
    YK_OP_VCALL,
    YK_OP_BOUNDS_CHECK,
    YK_OP_ARRAY_GET,
    YK_OP_ARRAY_SET,
    YK_OP_RANGE_MAKE,
    YK_OP_RANGE_STEP,
    YK_OP_RANGE_CONTAINS,
    YK_OP_RANGE_FIELD,
    YK_OP_JMP,
    YK_OP_BR_FALSE,
    YK_OP_CALL,
    YK_OP_RET,
    YK_OP_RET_VOID,
    YK_OP_PANIC_STR,
    YK_OP_IS_INSTANCE,
    YK_OP_CAST_REF,
    YK_OP_NULLABLE_GET_HAS,
    YK_OP_NULLABLE_GET_VAL,
    YK_OP_NULLABLE_SET_VAL,
    YK_OP_NULLABLE_SET_NULL,
    YK_OP_ENUM_GET_TAG,
    YK_OP_ENUM_SET_TAG,
    YK_OP_PANIC_NULL_ASSERT,
    YK_OP_PANIC_CAST_NULL,
    YK_OP_PANIC_LATEINIT,
    YK_OP_CLOSURE_NEW,
    YK_OP_CALL_CLOSURE,
    YK_OP_RAW_ARRAY_NEW,
    YK_OP_RAW_ARRAY_LEN,
    YK_OP_RAW_ARRAY_GET,
    YK_OP_RAW_ARRAY_SET,
    YK_OP_RAW_ARRAY_COPY,
    YK_OP_RAW_ARRAY_CLEAR,
    YK_OP_HEAP_OFF_FIELD,
    YK_OP_HEAP_OFF_INDEX,
    YK_OP_HEAP_OFF_RAW_ELEM,
    YK_OP_HEAP_OFF_GET,
    YK_OP_HEAP_OFF_SET,
    YK_OP_HEAP_OFF_ZERO,
    YK_OP_CALL_IMPORT,
    YK_OP_FLOAT_TO_BITS,
    YK_OP_FLOAT_FROM_BITS,
    YK_OP_MAKE_WITNESS,
    YK_OP_DERIVE_WITNESS_NULLABLE,
    YK_OP_IS_INSTANCE_WITNESS,
    YK_OP_CAST_REF_WITNESS,
    YK_OP_GLOBAL_BEGIN_INIT,
    YK_OP_GLOBAL_FINISH_INIT,
    YK_OP_CALLBACK_ALLOC,
    YK_OP_GLOBAL_IS_READY,
    /* a = 对象寄存器，subop = 守卫种类，imm32 = 成员名常量下标或 YK_OBJ_GUARD_NO_LABEL */
    YK_OP_OBJ_GUARD,
    /* a = 正在构造的对象寄存器 */
    YK_OP_CTOR_ENTER,
    YK_OP_CTOR_LEAVE,
    YK_OP_CLASS_ALLOC_CONTEXT,
    YK_OP_BIND_ARRAY_CONTEXT,
    YK_OP_PROJECT_CONTEXT,
    YK_OP_OWNER_CONTEXT,
    YK_OP_COMPOSE_CONTEXT,

    /* 挂起调用后紧跟检查点，imm32 为非零状态号 */
    YK_OP_CORO_CHECK = 0xE0,
    YK_OP_CORO_CANCEL
} YkOpcode;

static inline uint64_t yk_encode_insn_abc(uint8_t op, uint8_t subop, uint16_t a, uint16_t b, uint16_t c) {
    return (uint64_t)op | ((uint64_t)subop << 8u) | ((uint64_t)a << 16u) | ((uint64_t)b << 32u) | ((uint64_t)c << 48u);
}

static inline uint64_t yk_encode_insn_aimm(uint8_t op, uint8_t subop, uint16_t a, uint32_t imm32) {
    return (uint64_t)op | ((uint64_t)subop << 8u) | ((uint64_t)a << 16u) | ((uint64_t)imm32 << 32u);
}

static inline uint8_t yk_insn_op(uint64_t insn) {
    return (uint8_t)(insn & 0xFFu);
}

static inline uint8_t yk_insn_subop(uint64_t insn) {
    return (uint8_t)((insn >> 8u) & 0xFFu);
}

static inline uint16_t yk_insn_a(uint64_t insn) {
    return (uint16_t)((insn >> 16u) & 0xFFFFu);
}

static inline uint16_t yk_insn_b(uint64_t insn) {
    return (uint16_t)((insn >> 32u) & 0xFFFFu);
}

static inline uint16_t yk_insn_c(uint64_t insn) {
    return (uint16_t)((insn >> 48u) & 0xFFFFu);
}

static inline int32_t yk_insn_imm32(uint64_t insn) {
    return (int32_t)(uint32_t)(insn >> 32u);
}

static inline uint32_t yk_insn_u32(uint64_t insn) {
    return (uint32_t)(insn >> 32u);
}

#ifdef __cplusplus
}
#endif

#endif
