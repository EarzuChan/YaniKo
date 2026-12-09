#ifndef YKRT_VM_YKB_FORMAT_H
#define YKRT_VM_YKB_FORMAT_H

#include "yaniko/runtime.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* .ykb 魔数（m1.md：文件开头四字节 0D 00 07 21） */
#define YK_YKB_MAGIC_0 0x0Du
#define YK_YKB_MAGIC_1 0x00u
#define YK_YKB_MAGIC_2 0x07u
#define YK_YKB_MAGIC_3 0x21u

#define YK_YKB_FORMAT_MAJOR 0u
#define YK_YKB_FORMAT_MINOR 1u

/* 64 位定长指令格式：[56..63]=c高8 | [48..55]=c低8 | [32..47]=b | [16..31]=a | [8..15]=flags | [0..7]=op */
typedef enum YkOpcode {
    YK_OP_NOP = 0,
    YK_OP_CONST_I32,
    YK_OP_CONST_BOOL,
    YK_OP_MOV,
    YK_OP_LOAD_GLOBAL,
    YK_OP_STORE_GLOBAL,
    YK_OP_NEG_I32,
    YK_OP_NOT_BOOL,
    YK_OP_ADD_I32,
    YK_OP_SUB_I32,
    YK_OP_MUL_I32,
    YK_OP_DIV_I32,
    YK_OP_REM_I32,
    YK_OP_EQ_I32,
    YK_OP_NE_I32,
    YK_OP_LT_I32,
    YK_OP_LE_I32,
    YK_OP_GT_I32,
    YK_OP_GE_I32,
    YK_OP_EQ_BOOL,
    YK_OP_NE_BOOL,
    YK_OP_JMP,
    YK_OP_BR_FALSE,
    YK_OP_CALL,
    YK_OP_RET,
    YK_OP_RET_VOID,
    YK_OP_PRINTLN_I32
} YkOpcode;

static inline uint64_t yk_encode_insn_abc(uint8_t op, uint16_t a, uint16_t b, uint16_t c) {
    return (uint64_t)op | ((uint64_t)a << 16u) | ((uint64_t)b << 32u) | ((uint64_t)c << 48u);
}

static inline uint64_t yk_encode_insn_aimm(uint8_t op, uint16_t a, int32_t imm32) {
    return (uint64_t)op | ((uint64_t)a << 16u) | ((uint64_t)(uint32_t)imm32 << 32u);
}

static inline uint8_t yk_insn_op(uint64_t insn) {
    return (uint8_t)(insn & 0xFFu);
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
