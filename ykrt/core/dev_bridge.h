#ifndef YKRT_CORE_DEV_BRIDGE_H
#define YKRT_CORE_DEV_BRIDGE_H

#include "yaniko/runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 单次热替换事务有效的共享形态已证明函数体指纹迁移五元组（仅限 ykdev 内部桥接使用） */
typedef struct YkProvenBodyTransition {
    const char* importer_module;
    const char* provider_module;
    const char* body_key;
    uint64_t expected_old_hash;
    uint64_t proven_new_hash;
} YkProvenBodyTransition;

/* 每次 VM 热替换成功提交后递增，供 ykdev 核对候选所依据的空间状态（只能在空间所属线程读取） */
uint64_t ykrt_space_hot_swap_generation(const YkSpace* space);
YkStatus ykrt_space_hot_replace_modules_proven(YkSpace* space, const YkBytecodePatch* patches, size_t patch_count, const YkProvenBodyTransition* transitions, size_t transition_count);

#ifdef __cplusplus
}
#endif

#endif
