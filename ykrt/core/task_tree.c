#include "core/coro_internal.h"

#include <stdlib.h>
#include <string.h>

/* 同一任务的嵌套作用域共用执行链，各自只等在该作用域登记的子任务 */
struct YkScope {
    YkObjHeader header;
    uint32_t id_hash;
    uint32_t children;
    YkTask* owner;
    YkScope* outer;
    int leaving;
};

/* 任务结束后脚本句柄只保留终态和成功结果，不能再沿句柄访问调度器 */
struct YkJob {
    YkObjHeader header;
    uint32_t id_hash;
    YkTaskState state;
    YkTask* active;
    void* result;
};

static const uint32_t g_scope_refs[] = {offsetof(YkScope, outer)};
static const uint32_t g_job_refs[] = {offsetof(YkJob, result)};
static const YkTypeDesc g_scope_type = {.name = "$scope",
                                        .kind = YK_TYPE_CLASS,
                                        .size = sizeof(void*),
                                        .align = _Alignof(void*),
                                        .ref_offset_count = 1,
                                        .ref_offsets = g_scope_refs,
                                        .heap_size = sizeof(YkScope),
                                        .heap_align = _Alignof(YkScope),
                                        .base_vtable = g_yk_default_base_vtable};
static const YkTypeDesc g_job_type = {.name = "$job",
                                      .kind = YK_TYPE_CLASS,
                                      .size = sizeof(void*),
                                      .align = _Alignof(void*),
                                      .ref_offset_count = 1,
                                      .ref_offsets = g_job_refs,
                                      .heap_size = sizeof(YkJob),
                                      .heap_align = _Alignof(YkJob),
                                      .base_vtable = g_yk_default_base_vtable};

/* 一棵树只在根保存首个失败。子任务与自身的链表节点一次分配 */
typedef struct YkRootTree {
    YkTaskTree links;
    YkStatus failure;
    char message[sizeof(((YkSpace*)0)->last_error)];
} YkRootTree;

typedef struct YkChildTask {
    YkTask task;
    YkTaskTree links;
} YkChildTask;

static YkTaskTree* try_links(YkTask* task) {
    if (!task->tree) {
        YkRootTree* root = (YkRootTree*)calloc(1, sizeof(*root));
        if (!root)
            return NULL;
        root->links.root = task;
        task->tree = &root->links;
    }
    return task->tree;
}

static YkTaskTree* ensure_links(YkSpace* space, YkTask* task) {
    YkTaskTree* links = try_links(task);
    if (!links)
        yk_panic(space, "out of memory creating task tree");
    return links;
}

/* 默认循环也可能先跑完别的根任务。按句柄报告失败时恢复该树的首个诊断 */
YkStatus ykrt_coro_failure(YkSpace* space, const YkTask* task) {
    const YkRootTree* root = (const YkRootTree*)task->tree;
    if (!root) {
        ykrt_space_set_error(space, "task failed (diagnostic unavailable)");
        return YK_ERR_PANIC;
    }
    memcpy(space->last_error, root->message, sizeof(root->message));
    return root->failure;
}

static void pop_scope(YkTask* task) {
    YkScope* scope = task->scope;
    task->scope = scope->outer;
    scope->outer = NULL;
    scope->owner = NULL;
}

int ykrt_coro_blocked(const YkTask* task) {
    return (task->scope && task->scope->leaving) || (task->tree && task->tree->waiting_on);
}

static void unlink_waiter(YkTaskTree* link) {
    YkTaskTree* target = link->waiting_on->tree;
    if (link->prev_waiter)
        link->prev_waiter->tree->next_waiter = link->next_waiter;
    else
        target->first_waiter = link->next_waiter;
    if (link->next_waiter)
        link->next_waiter->tree->prev_waiter = link->prev_waiter;
    else
        target->last_waiter = link->prev_waiter;
    link->waiting_on = NULL;
    link->prev_waiter = NULL;
    link->next_waiter = NULL;
}

/* 沿父子链迭代标记，取消仅摘除等待、安排清理，不在调用处执行其他任务 */
void ykrt_coro_cancel(YkTask* task) {
    YkTask* current = task;
    for (;;) {
        YkTaskTree* tree = current->tree;
        if (!current->cancel_requested) {
            current->cancel_requested = 1;
            if (tree && tree->waiting_on)
                unlink_waiter(tree);
            if (current->state != YK_TASK_RUNNING) {
                if (tree)
                    tree->entry = NULL;
                ykrt_coro_ready(current);
            }
            if (tree && tree->first_child) {
                current = tree->first_child;
                continue;
            }
        }
        while (current != task && !current->tree->next_sibling)
            current = current->tree->parent->owner;
        if (current == task)
            break;
        current = current->tree->next_sibling;
    }
}

static void notify_waiters(YkTaskTree* tree, YkTaskState state) {
    while (tree->first_waiter) {
        YkTask* waiter = tree->first_waiter;
        unlink_waiter(waiter->tree);
        if (waiter->tree->await_result && state == YK_TASK_CANCELLED)
            ykrt_coro_cancel(waiter);
        else
            ykrt_coro_ready(waiter);
    }
}

static void unlink_child(YkTaskTree* tree) {
    YkScope* parent = tree->parent;
    if (tree->prev_sibling)
        tree->prev_sibling->tree->next_sibling = tree->next_sibling;
    else
        parent->owner->tree->first_child = tree->next_sibling;
    if (tree->next_sibling)
        tree->next_sibling->tree->prev_sibling = tree->prev_sibling;
    --parent->children;
}

YkStatus ykrt_coro_complete(YkSpace* space, YkTask* task, YkStatus status) {
    /* 独立任务可能从未建立任务树。记录诊断的分配失败不能覆盖原始错误 */
    if (status != YK_OK && try_links(task)) {
        YkTask* root = task->tree->root;
        YkRootTree* tree = (YkRootTree*)root->tree;
        if (tree->failure == YK_OK) {
            tree->failure = status;
            memcpy(tree->message, space->last_error, sizeof(tree->message));
        }
        ykrt_coro_cancel(root);
        /* panic 已回卷本任务，仍须等取消中的后代结束才能发布终态 */
        if (task->tree->first_child) {
            task->state = YK_TASK_CANCEL_PENDING;
            return YK_OK;
        }
    }

    for (;;) {
        YkTaskTree* tree = task->tree;
        YkTaskState state = task->signal == YK_CORO_PANIC ? YK_TASK_PANICKED : task->cancel_requested ? YK_TASK_CANCELLED : YK_TASK_DONE;
        while (task->scope)
            pop_scope(task);
        if (!tree || !tree->parent) {
            if (tree) {
                YkRootTree* root = (YkRootTree*)tree;
                if (root->failure != YK_OK) {
                    state = YK_TASK_PANICKED;
                    status = ykrt_coro_failure(space, task);
                } else {
                    task->tree = NULL;
                    free(root);
                }
            }
            ykrt_coro_publish(task, state);
            return status;
        }

        YkScope* scope = tree->parent;
        YkTask* parent = scope->owner;
        unlink_child(tree);
        tree->job->active = NULL;
        tree->job->state = state;
        if (state != YK_TASK_DONE)
            tree->job->result = NULL;
        notify_waiters(tree, state);
        task->tree = NULL;
        ykrt_coro_publish(task, state);

        if (parent->cancel_requested) {
            if (parent->tree->first_child)
                return YK_OK;
            if (parent->signal == YK_CORO_PANIC) {
                task = parent;
                continue;
            }
            ykrt_coro_ready(parent);
        } else if (scope->leaving && !scope->children) {
            pop_scope(parent);
            ykrt_coro_ready(parent);
        }
        return YK_OK;
    }
}

/* 等待图既有显式等待，也有作用域退出时必经的父到子边。复用节点串成工作队列，队尾自指作已访问标记 */
static void enqueue_visit(YkTask** tail, YkTask* node) {
    if (node && !node->tree->visit_next) {
        (*tail)->tree->visit_next = node;
        node->tree->visit_next = node;
        *tail = node;
    }
}

static int would_cycle(YkTask* waiter, YkTask* target) {
    YkTask* tail = target;
    target->tree->visit_next = target;
    int cycle = 0;
    for (YkTask* node = target;; node = node->tree->visit_next) {
        if (node == waiter) {
            cycle = 1;
            break;
        }
        YkTaskTree* tree = node->tree;
        enqueue_visit(&tail, tree->waiting_on);
        for (YkTask* child = tree->first_child; child; child = child->tree->next_sibling)
            enqueue_visit(&tail, child);
        if (node == tail)
            break;
    }
    for (YkTask *node = target, *next;; node = next) {
        next = node->tree->visit_next;
        node->tree->visit_next = NULL;
        if (node == tail)
            break;
    }
    return cycle;
}

static void* token_arg(YkSpace* space, const void* args, const YkTypeDesc* expected) {
    YkObjHeader* token;
    memcpy(&token, args, sizeof(token));
    const YkTypeDesc* type = ykrt_obj_type_desc(token);
    if (expected ? type != expected : type != &g_job_type && type != &g_scope_type)
        yk_panic(space, "invalid coroutine handle");
    return token;
}

static void enter_scope(YkSpace* space, void* args, void* ret) {
    (void)args;
    YkTask* task = ykrt_coro_suspend_context(space);
    YkScope* scope = (YkScope*)yk_alloc(space, &g_scope_type, sizeof(*scope));
    scope->owner = task;
    scope->outer = task->scope;
    task->scope = scope;
    memcpy(ret, &scope, sizeof(scope));
}

static void leave_scope(YkSpace* space, void* args, void* ret) {
    (void)ret;
    YkTask* task = ykrt_coro_suspend_context(space);
    YkScope* scope = (YkScope*)token_arg(space, args, &g_scope_type);
    if (task->scope != scope || scope->leaving)
        yk_panic(space, "coroutine scopes must exit in reverse order");
    if (!scope->children && !task->cancel_requested) {
        pop_scope(task);
        return;
    }
    scope->leaving = 1;
    ykrt_coro_suspend(space, task, 0);
}

/* 已关闭作用域的启动和重复取消没有副作用，只有即将改变任务树时才检查 */
static void require_task_change(YkSpace* space) {
    if (ykrt_coro_in_update(space))
        yk_panic(space, "cannot change active tasks during hot replacement");
}

static void start_job(YkSpace* space, void* args, void* ret) {
    YkScope* scope = (YkScope*)token_arg(space, args, &g_scope_type);
    YkClosure* action;
    memcpy(&action, (uint8_t*)args + sizeof(scope), sizeof(action));
    if (!action || !action->entry || action->param_count || !action->type_sig || strcmp(action->type_sig, "SuspendFn()->AnyRef") != 0)
        yk_panic(space, "invalid coroutine action");
    YkJob* job = (YkJob*)yk_alloc(space, &g_job_type, sizeof(*job));
    memcpy(ret, &job, sizeof(job));
    YkTask* owner = scope->owner;
    if (!owner || owner->cancel_requested || scope->leaving) {
        job->state = YK_TASK_CANCELLED;
        return;
    }

    require_task_change(space);
    YkTaskTree* parent = ensure_links(space, owner);
    YkChildTask* child = (YkChildTask*)calloc(1, sizeof(*child));
    if (!child)
        yk_panic(space, "out of memory starting child task");
    YkTask* task = &child->task;
    task->tree = &child->links;
    task->tree->root = parent->root;
    task->tree->parent = scope;
    task->tree->entry = action;
    task->tree->job = job;
    task->tree->next_sibling = parent->first_child;
    if (parent->first_child)
        parent->first_child->tree->prev_sibling = task;
    parent->first_child = task;
    ++scope->children;
    job->active = task;
    task->result = &job->result;
    task->result_size = sizeof(void*);
    task->result_align = _Alignof(void*);
    task->detached = 1;
    ykrt_coro_link(owner->scheduler, task);
    ykrt_coro_ready(task);
}

static void cancel(YkSpace* space, void* args, void* ret) {
    (void)ret;
    YkObjHeader* token = (YkObjHeader*)token_arg(space, args, NULL);
    YkTask* task = ykrt_obj_type_desc(token) == &g_scope_type ? ((YkScope*)token)->owner : ((YkJob*)token)->active;
    if (task && !task->cancel_requested) {
        require_task_change(space);
        ykrt_coro_cancel(task);
    }
}

static void wait_job(YkSpace* space, void* args, void* ret) {
    (void)ret;
    YkTask* waiter = ykrt_coro_suspend_context(space);
    YkJob* job = (YkJob*)token_arg(space, args, &g_job_type);
    int await_result = *((const uint8_t*)args + sizeof(job));
    if (!waiter->cancel_requested && !job->active) {
        if (!await_result || job->state != YK_TASK_CANCELLED)
            return;
        ykrt_coro_cancel(waiter);
    }
    if (!waiter->cancel_requested) {
        YkTask* target = job->active;
        if (would_cycle(waiter, target))
            yk_panic(space, "cyclic task wait");
        YkTaskTree* link = ensure_links(space, waiter);
        link->waiting_on = target;
        link->await_result = await_result;
        link->prev_waiter = target->tree->last_waiter;
        if (link->prev_waiter)
            link->prev_waiter->tree->next_waiter = waiter;
        else
            target->tree->first_waiter = waiter;
        target->tree->last_waiter = waiter;
    }
    ykrt_coro_suspend(space, waiter, 0);
}

static void job_result(YkSpace* space, void* args, void* ret) {
    YkJob* job = (YkJob*)token_arg(space, args, &g_job_type);
    if (job->state == YK_TASK_PANICKED)
        yk_panic(space, "awaited task failed");
    if (job->state != YK_TASK_DONE || !job->result)
        yk_panic(space, "task result is unavailable");
    memcpy(ret, &job->result, sizeof(job->result));
}

static void pause_task(YkSpace* space, void* args, void* ret) {
    (void)ret;
    int64_t milliseconds;
    memcpy(&milliseconds, args, sizeof(milliseconds));
    ykrt_coro_suspend(space, ykrt_coro_suspend_context(space), (uint64_t)milliseconds);
}

static const YkStdPrimitive g_coroutines[] = {
    {"yk.coro.enter", enter_scope, 0, "AnyRef", 0, NULL},
    {"yk.coro.leave", leave_scope, 1, "Unit", 1, (const char* const[]){"AnyRef"}},
    {"yk.coro.start", start_job, 0, "AnyRef", 2, (const char* const[]){"AnyRef", "SuspendFn()->AnyRef"}},
    {"yk.coro.cancel", cancel, 0, "Unit", 1, (const char* const[]){"AnyRef"}},
    {"yk.coro.wait", wait_job, 1, "Unit", 2, (const char* const[]){"AnyRef", "Boolean"}},
    {"yk.coro.result", job_result, 0, "AnyRef", 1, (const char* const[]){"AnyRef"}},
    {"yk.coro.pause", pause_task, 1, "Unit", 1, (const char* const[]){"Long"}},
};

YkStatus ykrt_coro_register_primitives(YkSpace* space) {
    return ykrt_register_primitives(space, g_coroutines, sizeof(g_coroutines) / sizeof(*g_coroutines));
}
