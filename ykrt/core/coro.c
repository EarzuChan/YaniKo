#include "core/coro_internal.h"
#include "core/module_instance.h"

#include <stdlib.h>
#include <string.h>

/* 描述符本身不借用模块。活动帧链的精确字段和执行版本由 ykrt_coro_scan_roots 访问 */
#define YKRT_FRAME_TYPE(a) {.name = "$continuation", .kind = YK_TYPE_STRUCT, .heap_align = (a)}
static const YkTypeDesc g_frame_types[] = {YKRT_FRAME_TYPE(16),  YKRT_FRAME_TYPE(32),   YKRT_FRAME_TYPE(64),   YKRT_FRAME_TYPE(128), YKRT_FRAME_TYPE(256),
                                           YKRT_FRAME_TYPE(512), YKRT_FRAME_TYPE(1024), YKRT_FRAME_TYPE(2048), YKRT_FRAME_TYPE(4096)};
#undef YKRT_FRAME_TYPE

static size_t align_up(size_t size, size_t align) {
    return (size + align - 1) & ~(align - 1);
}

static int valid_alignment(uint32_t align) {
    return align && !(align & (align - 1)) && align <= YK_CORO_MAX_ALIGN;
}

static int valid_value(YkCoroValue v) {
    return valid_alignment(v.align) && (!v.gc_type || (v.gc_type->size == v.size && v.size));
}

static int fits(const YkCoroFrameDesc* desc, YkCoroValue v, uint32_t offset) {
    return valid_value(v) && v.align <= desc->payload_align && (offset & (v.align - 1)) == 0 && offset <= desc->payload_size && v.size <= desc->payload_size - offset;
}

int ykrt_coro_valid_frame(const YkCoroFrameDesc* desc) {
    if (!desc || !desc->state || !valid_value(desc->return_value) || !valid_alignment(desc->payload_align) || (desc->slot_count && !desc->slots) || (desc->dependency_count && !desc->dependencies))
        return 0;
    uint32_t end = 0;
    for (uint32_t i = 0; i < desc->slot_count; ++i) {
        const YkCoroSlot* slot = desc->slots + i;
        if (slot->offset < end || !fits(desc, slot->value, slot->offset) || (slot->is_witness && slot->value.size != sizeof(YkTypeContext)))
            return 0;
        end = slot->offset + slot->value.size;
    }
    return desc->result_offset >= end && fits(desc, desc->result, desc->result_offset);
}

YkStatus ykrt_coro_gate(YkSpace* space, int require_idle) {
    if (!space)
        return YK_ERR_INVALID_ARG;
    if (!ykrt_space_thread_owns(space))
        return YK_ERR_DENIED;
    YKRT_GATE_OR_RETURN(space);
    if (space->hot_swap_txn_id || space->hot_swap_overlay || (space->scheduler && space->scheduler->closing))
        return YK_ERR_DENIED;
    if (require_idle && (space->enter_depth || space->unwind_top || (space->scheduler && space->scheduler->running)))
        return YK_ERR_DENIED;
    return YK_OK;
}

YkCoroScheduler* ykrt_coro_scheduler(YkSpace* space) {
    if (!space->scheduler)
        space->scheduler = (YkCoroScheduler*)calloc(1, sizeof(YkCoroScheduler));
    return space->scheduler;
}

static YkCoroTask* current_task(YkSpace* space) {
    if (!ykrt_space_thread_owns(space))
        yk_panic(NULL, "suspension on the wrong thread");
    YkCoroTask* task = space->scheduler ? space->scheduler->running : NULL;
    if (!task)
        yk_panic(space, "suspension requires a running task");
    return task;
}

YkCoroSignal ykrt_coro_signal(const YkSpace* space) {
    const YkCoroTask* task = space->scheduler ? space->scheduler->running : NULL;
    return task ? task->signal : YK_CORO_RETURNED;
}

void ykrt_coro_yield(YkSpace* space) {
    YkCoroTask* task = current_task(space);
    if (task->signal != YK_CORO_RETURNED)
        yk_panic(space, "invalid suspension during cleanup or transfer");
    task->signal = task->cancel_requested ? YK_CORO_CANCELLING : YK_CORO_SUSPENDED;
}

void ykrt_coro_wait(YkSpace* space, uint64_t token) {
    YkCoroTask* task = current_task(space);
    if (task->signal != YK_CORO_RETURNED || task->wait)
        yk_panic(space, "invalid wait during cleanup or transfer");
    /* 此后即使第一帧分配失败，受保护入口也能找到并归还凭据 */
    task->wait = ykrt_coro_claim(task, token);
    if (!task->wait)
        yk_panic(space, "unknown or already claimed completion token");
    if (task->cancel_requested)
        ykrt_coro_consume(space, task->wait, NULL);
    task->signal = task->cancel_requested ? YK_CORO_CANCELLING : YK_CORO_SUSPENDED;
}

/* 跨模块、跨后端的父子连接只发生在真正挂起时。引用经擦除可有不同的逻辑名称 */
static void check_return_slot(YkSpace* space, const YkCoroFrame* child, YkCoroValue slot) {
    YkCoroValue value = child->desc->return_value;
    if (value.size == slot.size && value.align == slot.align) {
        if (value.gc_type == slot.gc_type)
            return;
        if (value.gc_type && slot.gc_type) {
            if (ykrt_is_ref_kind(value.gc_type->kind) && ykrt_is_ref_kind(slot.gc_type->kind))
                return;
            if (value.gc_type->kind == slot.gc_type->kind && value.gc_type->type_id == slot.gc_type->type_id)
                return;
        }
    }
    yk_panic(space, "incompatible coroutine return slot");
}

static YkCoroSignal checkpoint(YkSpace* space, YkVmVersionHeader* version, uint32_t inst_id, const YkCoroFrameDesc* desc, void** payload) {
    YkCoroTask* task = current_task(space);
    /* 回调已请求取消时，原调用链仍在，直接走清理边，无需再登记等待或续体 */
    if (task->signal == YK_CORO_RETURNED || task->signal == YK_CORO_CANCELLING)
        return task->signal;
    if (task->signal != YK_CORO_SUSPENDED || !ykrt_coro_valid_frame(desc))
        yk_panic(space, "invalid coroutine checkpoint");
    if (task->tail)
        check_return_slot(space, task->tail, desc->result);
    if (!task->pending && task->wait && (desc->result.size != sizeof(int64_t) || desc->result.gc_type))
        yk_panic(space, "invalid completion result layout");

    size_t alignment = desc->payload_align;
    size_t offset = align_up(sizeof(YkCoroFrame), alignment);
    size_t bytes = offset + desc->payload_size;
    size_t index = 0;
    while (alignment > 16u) {
        ++index;
        alignment >>= 1;
    }
    YkCoroScheduler* scheduler = task->scheduler;
    if (scheduler->frame_limit && bytes > scheduler->frame_limit)
        yk_panic(space, "out of memory registering coroutine frame");
    YkCoroFrame* frame = (YkCoroFrame*)yk_alloc(space, &g_frame_types[index], bytes);
    frame->desc = desc;
    frame->vm_version = version;
    frame->inst_id = inst_id;
    frame->payload_offset = (uint32_t)offset;
    frame->parent = NULL;
    ++scheduler->stats.frames_allocated;
    scheduler->stats.frame_bytes += bytes;
    if (task->tail)
        task->tail->parent = frame;
    else
        task->pending = frame;
    task->tail = frame;
    *payload = ykrt_coro_payload(frame);
    return YK_CORO_SUSPENDED;
}

YkCoroSignal ykrt_coro_checkpoint(YkSpace* space, YkVmVersionHeader* owner, const YkCoroFrameDesc* desc, void** payload) {
    return checkpoint(space, owner, 0, desc, payload);
}

static YkCoroSignal aot_checkpoint(YkSpace* space, uint32_t inst_id, const YkCoroFrameDesc* desc, void** payload) {
    return checkpoint(space, NULL, inst_id, desc, payload);
}

void ykrt_coro_init_api(YkCoroApi* api) {
    api->yield_now = ykrt_coro_yield;
    api->wait_token = ykrt_coro_wait;
    api->checkpoint = aot_checkpoint;
}

static void* return_slot(YkCoroFrame* frame) {
    return (uint8_t*)ykrt_coro_payload(frame) + frame->desc->result_offset;
}

void ykrt_coro_scan_frame(YkCoroFrame* frame, YkRootVisitFn visit, void* ctx) {
    const YkCoroFrameDesc* desc = frame->desc;
    for (uint32_t i = 0; i < desc->slot_count; ++i) {
        const YkCoroSlot* slot = &desc->slots[i];
        if (slot->value.gc_type)
            ykrt_gc_scan_value((uint8_t*)ykrt_coro_payload(frame) + slot->offset, slot->value.gc_type, visit, ctx);
    }
    if (desc->result.gc_type)
        ykrt_gc_scan_value(return_slot(frame), desc->result.gc_type, visit, ctx);
}

static void scan_chain(YkCoroFrame* frame, YkRootVisitFn visit, YkVersionVisitFn version, void* ctx) {
    for (; frame; frame = frame->parent) {
        visit(ctx, frame);
        version(ctx, frame->vm_version, frame->inst_id);
        ykrt_coro_scan_frame(frame, visit, ctx);
    }
}

void ykrt_coro_scan_roots(YkSpace* space, YkRootVisitFn visit, YkVersionVisitFn version, void* ctx) {
    if (!space->scheduler)
        return;
    for (YkCoroTask* task = space->scheduler->tasks; task; task = task->next) {
        /* 实际执行期间旧链和正在建立的新链都必须可达 */
        scan_chain(task->top, visit, version, ctx);
        scan_chain(task->pending, visit, version, ctx);
        if (task->result_layout.gc_type && (task->state == YK_TASK_RUNNING || task->state == YK_TASK_DONE)) {
            version(ctx, task->result_version, task->result_inst_id);
            ykrt_gc_scan_value(task->result, task->result_layout.gc_type, visit, ctx);
        }
    }
}

static void remove_ready(YkCoroScheduler* scheduler, YkCoroTask* task) {
    if (!task->queued)
        return;
    if (task->ready_prev)
        task->ready_prev->ready_next = task->ready_next;
    else
        scheduler->ready_head = task->ready_next;
    if (task->ready_next)
        task->ready_next->ready_prev = task->ready_prev;
    else
        scheduler->ready_tail = task->ready_prev;
    task->ready_prev = NULL;
    task->ready_next = NULL;
    task->queued = 0;
}

void ykrt_coro_ready(YkCoroScheduler* scheduler, YkCoroTask* task) {
    task->state = task->cancel_requested ? YK_TASK_CANCEL_PENDING : YK_TASK_READY;
    if (task->queued)
        return;
    task->ready_prev = scheduler->ready_tail;
    if (scheduler->ready_tail)
        scheduler->ready_tail->ready_next = task;
    else
        scheduler->ready_head = task;
    scheduler->ready_tail = task;
    task->queued = 1;
}

static int finished(const YkCoroTask* task) {
    return task->state == YK_TASK_DONE || task->state == YK_TASK_CANCELLED || task->state == YK_TASK_PANICKED;
}

static void drop_task(YkCoroScheduler* scheduler, YkCoroTask* task) {
    if (task->prev)
        task->prev->next = task->next;
    else
        scheduler->tasks = task->next;
    if (task->next)
        task->next->prev = task->prev;
    free(task);
}

/* 启动入口与实参只在首次驱动中借用，续体不会持有符号名或宿主地址 */
typedef struct YkCoroTarget {
    YkCoroEntry entry;
    YkVmVersionHeader* owner;
    uint32_t inst_id;
    void* args;
} YkCoroTarget;

typedef struct YkCoroRun {
    YkCoroTask* task;
    const YkCoroTarget* start;
} YkCoroRun;

/* 每次恢复从新的宿主保护边界进入。父级只由这个循环接管，永不从子级递归调用 */
static YkStatus run_chain(YkSpace* space, void* data) {
    YkCoroRun* run = (YkCoroRun*)data;
    YkCoroTask* task = run->task;
    const YkVmHooks* hooks = ykrt_vm_hooks();
    do {
        YkCoroFrame* frame = task->top;
        YkCoroFrame* parent = frame ? frame->parent : NULL;
        void* ret = parent ? return_slot(parent) : task->result;
        task->signal = frame && task->cancel_requested ? YK_CORO_CANCELLING : YK_CORO_RETURNED;
        YkStatus status = YK_OK;
        if (!frame) {
            const YkCoroTarget* target = run->start;
            if (target->owner)
                status = hooks->coro_start(space, space->vm_state, target->owner, target->entry.function_id, target->args, ret);
            else
                target->entry.start(space, target->inst_id, target->args, ret);
        } else {
            const YkCoroFrameDesc* desc = frame->desc;
            ++task->scheduler->stats.resumes;
            if (frame->vm_version)
                status = hooks->coro_resume(space, space->vm_state, frame->vm_version, desc, ykrt_coro_payload(frame), task->signal, ret);
            else
                desc->resume(space, frame->inst_id, desc->state, ykrt_coro_payload(frame), task->signal, ret);
        }
        if (status != YK_OK)
            return status;
        if (task->signal == YK_CORO_SUSPENDED) {
            if (!task->tail)
                yk_panic(space, "suspension escaped without a continuation");
            check_return_slot(space, task->tail, parent ? parent->desc->result : task->result_layout);
            task->tail->parent = parent;
            task->top = task->pending;
            task->pending = NULL;
            task->tail = NULL;
            return YK_OK;
        }
        task->top = parent;
        /* 压力模式在子帧已脱链、父帧尚未恢复时收集，覆盖返回值只剩结果槽持有的窗口 */
        if (space->gc_stress && parent && parent->desc->result.gc_type && task->signal == YK_CORO_RETURNED)
            yk_gc_collect(space);
    } while (task->top);
    return YK_OK;
}

static YkStatus drive(YkSpace* space, YkCoroTask* task, const YkCoroTarget* start) {
    YkCoroScheduler* scheduler = task->scheduler;
    remove_ready(scheduler, task);
    scheduler->running = task;
    task->state = YK_TASK_RUNNING;
    if (task->wait)
        ykrt_coro_consume(space, task->wait, task->cancel_requested ? NULL : return_slot(task->top));
    YkCoroRun run = {task, start};
    YkStatus status = ykrt_space_run_protected(space, run_chain, &run);
    if (status == YK_OK && task->signal == YK_CORO_SUSPENDED) {
        if (task->wait && !task->wait->delivered && !task->cancel_requested)
            task->state = YK_TASK_WAITING;
        else
            ykrt_coro_ready(scheduler, task);
        scheduler->running = NULL;
        return YK_OK;
    }
    if (status != YK_OK) {
        task->signal = YK_CORO_PANIC;
        if (task->wait)
            ykrt_coro_consume(space, task->wait, NULL);
        task->state = YK_TASK_PANICKED;
    } else {
        task->state = task->signal == YK_CORO_CANCELLING ? YK_TASK_CANCELLED : YK_TASK_DONE;
    }
    if (task->state != YK_TASK_DONE) {
        task->result_version = NULL;
        task->result_inst_id = 0;
        task->result_layout.gc_type = NULL;
    }
    task->top = NULL;
    task->pending = NULL;
    task->tail = NULL;
    scheduler->running = NULL;
    --scheduler->stats.active;
    return status;
}

/* 释放最后一个隐式持有理由之后，其他线程即可接管，当前入口不再访问空间或任务 */
static YkStatus finish_drive(YkSpace* space, YkStatus status) {
    if (!space->scheduler || !space->scheduler->stats.active)
        ykrt_space_bind_tasks(space, 0);
    return status;
}

static YkStatus find_entry(YkSpace* space, const char* module, const char* name, YkCoroTarget* target) {
    const YkAotModuleInstance* inst = ykrt_aot_instance_find_active(space, module);
    if (inst) {
        if (inst->desc->abi_version != YK_CORO_ABI_VERSION)
            return YK_ERR_NOT_FOUND;
        const YkCoroModuleDesc* desc = (const YkCoroModuleDesc*)inst->desc;
        for (uint32_t i = 0; i < desc->entry_count; ++i) {
            if (strcmp(name, desc->entries[i].name))
                continue;
            if (target->inst_id)
                return YK_ERR_INVALID_ARG;
            target->inst_id = inst->inst_id;
            target->entry = desc->entries[i];
        }
        return target->inst_id ? YK_OK : YK_ERR_NOT_FOUND;
    }
    const YkVmHooks* hooks = ykrt_vm_hooks();
    if (!hooks->coro_find_entry || !space->vm_state)
        return YK_ERR_NOT_FOUND;
    return hooks->coro_find_entry(space->vm_state, module, name, &target->entry, &target->owner);
}

static YkStatus launch(YkSpace* space, YkCoroScheduler* scheduler, const YkCoroTarget* target, uint32_t args_size, YkCoroTask** out_task) {
    if (target->entry.args_size != args_size || (args_size && !target->args))
        return YK_ERR_INVALID_ARG;
    YkCoroValue result = target->entry.result;
    if (!valid_value(result))
        return YK_ERR_BAD_MODULE;
    YkCoroTask* task = (YkCoroTask*)calloc(1, sizeof(*task) + result.size + result.align);
    if (!task)
        return YK_ERR_OOM;
    task->scheduler = scheduler;
    task->result_layout = result;
    if (result.gc_type) {
        task->result_version = target->owner;
        task->result_inst_id = target->inst_id;
    }
    task->result = (void*)align_up((uintptr_t)(task + 1), result.align);
    task->next = scheduler->tasks;
    if (scheduler->tasks)
        scheduler->tasks->prev = task;
    scheduler->tasks = task;
    ++scheduler->stats.active;
    *out_task = task;
    return drive(space, task, target);
}

YkStatus ykrt_coro_start(YkSpace* space, const char* module, const char* name, void* args, uint32_t args_size, YkCoroTask** out_task) {
    if (!space || !out_task || !module || !name)
        return YK_ERR_INVALID_ARG;
    if (!ykrt_space_bind_tasks(space, 1))
        return YK_ERR_DENIED;
    YkStatus status = ykrt_coro_gate(space, 1);
    if (status != YK_OK)
        return finish_drive(space, status);
    *out_task = NULL;
    YkCoroScheduler* scheduler = ykrt_coro_scheduler(space);
    YkCoroTarget target = {.args = args};
    status = scheduler ? find_entry(space, module, name, &target) : YK_ERR_OOM;
    if (status == YK_OK)
        status = launch(space, scheduler, &target, args_size, out_task);
    return finish_drive(space, status);
}

static YkStatus check_task(YkSpace* space, const YkCoroTask* task, int require_idle) {
    YkStatus status = ykrt_coro_gate(space, require_idle);
    if (status != YK_OK)
        return status;
    if (!task || !space->scheduler || task->scheduler != space->scheduler)
        return YK_ERR_INVALID_ARG;
    return YK_OK;
}

YkStatus ykrt_coro_step(YkSpace* space, YkCoroTask* task) {
    YkStatus status = check_task(space, task, 1);
    if (status != YK_OK)
        return status;
    if (finished(task))
        return YK_ERR_DENIED;
    ykrt_coro_accept(space->scheduler);
    if (!task->queued)
        return YK_ERR_NOT_FOUND;
    return finish_drive(space, drive(space, task, NULL));
}

YkStatus ykrt_coro_pump(YkSpace* space, uint32_t budget, uint32_t* out_steps) {
    YkStatus status = ykrt_coro_gate(space, 1);
    if (status != YK_OK)
        return status;
    if (!out_steps)
        return YK_ERR_INVALID_ARG;
    *out_steps = 0;
    YkCoroScheduler* scheduler = space->scheduler;
    if (!scheduler)
        return YK_OK;
    ykrt_coro_accept(scheduler);
    while (*out_steps < budget && scheduler->ready_head) {
        ++*out_steps;
        status = drive(space, scheduler->ready_head, NULL);
        if (status != YK_OK || !scheduler->stats.active)
            break;
    }
    return finish_drive(space, status);
}

YkStatus ykrt_coro_cancel(YkSpace* space, YkCoroTask* task) {
    YkStatus status = check_task(space, task, 0);
    if (status != YK_OK)
        return status;
    if (finished(task))
        return YK_ERR_DENIED;
    task->cancel_requested = 1;
    if (task->state != YK_TASK_RUNNING)
        ykrt_coro_ready(space->scheduler, task);
    return YK_OK;
}

YkStatus ykrt_coro_task_state(YkSpace* space, const YkCoroTask* task, YkTaskState* out) {
    YkStatus status = check_task(space, task, 0);
    if (status != YK_OK)
        return status;
    if (!out)
        return YK_ERR_INVALID_ARG;
    *out = task->state;
    return YK_OK;
}

YkStatus ykrt_coro_result(YkSpace* space, const YkCoroTask* task, void* out, uint32_t size) {
    YkStatus status = check_task(space, task, 0);
    if (status != YK_OK)
        return status;
    if (task->state != YK_TASK_DONE)
        return task->state == YK_TASK_PANICKED ? YK_ERR_PANIC : YK_ERR_DENIED;
    if ((size && !out) || task->result_layout.size != size)
        return YK_ERR_INVALID_ARG;
    if (size)
        memcpy(out, task->result, size);
    return YK_OK;
}

YkStatus ykrt_coro_release(YkSpace* space, YkCoroTask* task) {
    YkStatus status = check_task(space, task, 0);
    if (status != YK_OK)
        return status;
    if (!finished(task))
        return YK_ERR_DENIED;
    drop_task(space->scheduler, task);
    return YK_OK;
}

YkStatus ykrt_coro_stats(YkSpace* space, YkCoroStats* out) {
    YkStatus status = ykrt_coro_gate(space, 0);
    if (status != YK_OK)
        return status;
    if (!out)
        return YK_ERR_INVALID_ARG;
    if (space->scheduler)
        *out = space->scheduler->stats;
    else
        memset(out, 0, sizeof(*out));
    return YK_OK;
}

YkStatus ykrt_coro_set_frame_limit(YkSpace* space, size_t bytes) {
    YkStatus status = ykrt_coro_gate(space, 1);
    if (status != YK_OK)
        return status;
    YkCoroScheduler* scheduler = ykrt_coro_scheduler(space);
    if (!scheduler)
        return YK_ERR_OOM;
    scheduler->frame_limit = bytes;
    return YK_OK;
}

YkStatus ykrt_coro_close_space(YkSpace* space) {
    YkCoroScheduler* scheduler = space->scheduler;
    if (!scheduler)
        return YK_OK;
    if (scheduler->running || scheduler->closing)
        return YK_ERR_DENIED;
    scheduler->closing = 1;
    YkStatus failure = YK_OK;
    for (YkCoroTask* task = scheduler->tasks; task; task = task->next) {
        if (!finished(task)) {
            task->cancel_requested = 1;
            YkStatus status = drive(space, task, NULL);
            if (status != YK_OK)
                failure = status;
        }
    }
    /* 失败时按 yk_space_destroy 约定保留所有权，已完成或已中止的清理不会在重试时重放 */
    if (failure != YK_OK) {
        scheduler->closing = 0;
        return finish_drive(space, failure);
    }
    ykrt_coro_close_hub(space);
    while (scheduler->tasks)
        drop_task(scheduler, scheduler->tasks);
    space->scheduler = NULL;
    free(scheduler);
    return YK_OK;
}
