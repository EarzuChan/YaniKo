#ifndef YKRT_CORE_HOT_SWAP_TXN_H
#define YKRT_CORE_HOT_SWAP_TXN_H

#include "core/space_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 热替换事务的核心侧记录（B8-8）：VM 进入候选执行视图前开启，提交或回滚时结束；
 * 期间取得的宿主函数绑定归属本事务，期间销毁的复合值根与不可达的退役版本延后到事务结束才物理释放，
 * 使回滚记录引用的状态在事务内始终有效
 */
void ykrt_hot_swap_txn_begin(YkSpace* space);
void ykrt_hot_swap_txn_end(YkSpace* space, int commit);
static inline uint64_t ykrt_hot_swap_txn_id(const YkSpace* space) {
    return (space != NULL) ? space->hot_swap_txn_id : 0u;
}
/* 事务进行中时摘下并暂存复合值根，返回 1；无事务返回 0 由调用方立即释放 */
int ykrt_hot_swap_txn_defer_value_root(YkSpace* space, YkValueRoot* root);

#ifdef __cplusplus
}
#endif

#endif
