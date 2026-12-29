#ifndef YKRT_CORE_YKLIB_FORMAT_H
#define YKRT_CORE_YKLIB_FORMAT_H

#include "yaniko/runtime.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* .yklib 8 字节魔数 "YKLIB\x01\x07\x21"，与 .ykb (0D 00 07 21) 及 .ykn PE ("MZ") 即时区分 */
#define YK_YKLIB_MAGIC_0 ((uint8_t)'Y')
#define YK_YKLIB_MAGIC_1 ((uint8_t)'K')
#define YK_YKLIB_MAGIC_2 ((uint8_t)'L')
#define YK_YKLIB_MAGIC_3 ((uint8_t)'I')
#define YK_YKLIB_MAGIC_4 ((uint8_t)'B')
#define YK_YKLIB_MAGIC_5 0x01u
#define YK_YKLIB_MAGIC_6 0x07u
#define YK_YKLIB_MAGIC_7 0x21u

#define YK_YKLIB_HEADER_SIZE 64u
#define YK_YKLIB_SECTION_ENTRY_SIZE 24u
#define YK_YKLIB_MAX_SECTIONS 16u
#define YK_YKLIB_MAX_ARCHIVE_BYTES (256u * 1024u * 1024u)

/* 与 compiler.h / plugin.h / ykb_format.h 编译期静态核对一致的期望 ABI 常量 */
#define YK_YKLIB_EXPECTED_COMPILER_ABI 1u
/* 内嵌 .ykb 可接受的最高次版本 */
#define YK_YKLIB_EXPECTED_YKB_MINOR 0u
#define YK_YKLIB_EXPECTED_PLUGIN_ABI 7u

/* 容器仍为 v1，清单与模板各自版本化，避免在当前包头下混入丢失挂起能力的旧节 */
#define YK_YKLIB_MANIFEST_SEC_VERSION 2u
#define YK_YKLIB_TYPED_HIR_SEC_VERSION 2u

/* .yklib 节类型与架构标记 */
#define YK_YKLIB_SEC_MANIFEST_CONTRACT 1u
#define YK_YKLIB_SEC_TYPED_HIR 2u
#define YK_YKLIB_SEC_BYTECODE 3u
#define YK_YKLIB_SEC_AOT_IMAGE 4u

#define YK_YKLIB_ARCH_X64 0u
#define YK_YKLIB_ARCH_ARM64 1u
#define YK_YKLIB_ARCH_ANY 0xFFFFFFFFu

#define YK_YKLIB_FNV1A64_OFFSET 14695981039346656037ULL
#define YK_YKLIB_FNV1A64_PRIME 1099511628211ULL

static inline int ykrt_is_yklib_magic(const uint8_t* data, size_t size) {
    return data != NULL && size >= 8u && data[0] == YK_YKLIB_MAGIC_0 && data[1] == YK_YKLIB_MAGIC_1 && data[2] == YK_YKLIB_MAGIC_2 && data[3] == YK_YKLIB_MAGIC_3 && data[4] == YK_YKLIB_MAGIC_4 && data[5] == YK_YKLIB_MAGIC_5 &&
           data[6] == YK_YKLIB_MAGIC_6 && data[7] == YK_YKLIB_MAGIC_7;
}

static inline uint64_t ykrt_yklib_fnv1a64(const uint8_t* data, size_t size) {
    uint64_t h = YK_YKLIB_FNV1A64_OFFSET;
    for (size_t i = 0u; i < size; ++i) {
        h ^= (uint64_t)data[i];
        h *= YK_YKLIB_FNV1A64_PRIME;
    }
    return h;
}

#ifdef __cplusplus
}
#endif

#endif
