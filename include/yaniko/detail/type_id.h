#ifndef YANIKO_DETAIL_TYPE_ID_H
#define YANIKO_DETAIL_TYPE_ID_H

#include <stddef.h>
#include <stdint.h>

/* 名义类型与编译器内部值均按规范名的原始字节计算身份，支持前缀与主体分段输入 */
#define YK_TYPE_WITNESS_NAME "$TypeWitness"
#define YK_TYPE_ID_SEED 14695981039346656037ULL

static inline uint64_t yk_type_id_append(uint64_t hash, const char* text, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        hash = (hash ^ (uint8_t)text[i]) * 1099511628211ULL;
    }
    return hash;
}

static inline uint64_t yk_type_id_of(const char* canonical, size_t size) {
    return yk_type_id_append(YK_TYPE_ID_SEED, canonical, size);
}

#endif
