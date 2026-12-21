#include "core/hot_swap_txn.h"
#include "core/host_call.h"

void ykrt_hot_swap_txn_begin(YkSpace* space) {
    if (++space->hot_swap_txn_serial == 0u) {
        space->hot_swap_txn_serial = 1u;
    }
    space->hot_swap_txn_id = space->hot_swap_txn_serial;
    /* 事务期间分配的类对象带出生标记，回滚时据此判定候选期间新建的本批类实例（LANG §10） */
    ykrt_txn_born_clear_all(space);
}

void ykrt_hot_swap_txn_end(YkSpace* space, int commit) {
    uint64_t txn = space->hot_swap_txn_id;
    if (txn == 0u) {
        return;
    }
    /* 本批宿主绑定：提交后转为正式绑定，回滚后永久失效（显式句柄仍可释放） */
    ykrt_host_bindings_end_txn(space, txn, commit);
    space->hot_swap_txn_id = 0u;
    /* 回滚记录已不再引用：释放事务期间销毁的复合值根 */
    YkValueRoot* root = space->txn_deferred_roots;
    space->txn_deferred_roots = NULL;
    while (root != NULL) {
        YkValueRoot* next = root->next;
        root->next = NULL;
        ykrt_value_root_free_node(root);
        root = next;
    }
}

int ykrt_hot_swap_txn_defer_value_root(YkSpace* space, YkValueRoot* root) {
    if (space == NULL || space->hot_swap_txn_id == 0u) {
        return 0;
    }
    root->prev = NULL;
    root->next = space->txn_deferred_roots;
    space->txn_deferred_roots = root;
    return 1;
}
