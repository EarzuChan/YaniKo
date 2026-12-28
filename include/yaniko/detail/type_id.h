#ifndef YANIKO_DETAIL_TYPE_ID_H
#define YANIKO_DETAIL_TYPE_ID_H

#include <stddef.h>
#include <stdint.h>

/* 统计实参树，根的深度为零。不展开名义声明的字段 */
#define YK_TYPE_MAX_NODES 64u
#define YK_TYPE_MAX_DEPTH 32u
#define YK_TYPE_MAX_BYTES 4096u

/* 规范名的哈希用于查找和分派，具体类型还须核对声明与各层实参 */
#define YK_TYPE_CONTEXT_NAME "$TypeContext"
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
